# SPDX-License-Identifier: Apache-2.0
"""Local file probing, PCM cursors, mixing and rendering through libooa_io."""
from __future__ import annotations

from array import array
from contextlib import contextmanager
import ctypes as C
from dataclasses import dataclass, field, replace
import math
import os
from pathlib import Path
import sys
from threading import Lock
from typing import Callable, Sequence

from . import (END, F64, I32, OK, OUT_HEADER, P, STATUS_NAMES, TRUEHD_BINAURAL_96K, U32, U64, Array,
               ClosedError, Error, Speaker, SpeakerStruct, sized, speaker, unsigned)
from ._pcm import copy_pcm
from .render import AudioBuffer, LAYOUT_CUSTOM, LAYOUTS, NATIVE_PROFILES, _set_custom_layout, _set_external_filters
from .truehd import _render_flags


@dataclass(frozen=True)
class StreamInfo:
    index: int
    codec: str | None
    language: str | None
    title: str | None
    sample_rate: int | None
    channels: int | None
    is_default: bool


@dataclass(frozen=True)
class ProgrammeInfo:
    stream: int
    programme: int
    sample_rate: int | None
    dependents: int


@dataclass(frozen=True)
class FileInfo:
    """Audio streams and, for a selection, programmes from its first complete access unit."""
    streams: tuple[StreamInfo, ...]
    programmes: tuple[ProgrammeInfo, ...]


@dataclass(frozen=True)
class IoStats:
    """TrueHD index use, elementary stream bytes and skipped PCM frames."""
    index_reused: bool
    scan_bytes: int
    read_bytes: int
    preroll_frames: int
    checkpoints: int


@dataclass(frozen=True)
class PcmBlock:
    """Audible PCM on the zero-based output timeline, in cursor speaker order."""
    start_sample: int
    planes: tuple[array, ...] = field(repr=False)

    @property
    def sample_count(self) -> int:
        return len(self.planes[0])


@dataclass(frozen=True)
class FilePcm:
    """One block or a whole render. pcm owns interleaved floats in speaker role order."""
    start_sample: int
    sample_rate: int
    roles: tuple[int, ...]
    pcm: array = field(repr=False)

    @property
    def channels(self) -> int:
        return len(self.roles)

    @property
    def frames(self) -> int:
        return len(self.pcm) // self.channels


@dataclass(frozen=True)
class RenderedFile:
    path: Path
    sample_rate: int
    speakers: tuple[Speaker, ...]
    frame_count: int


class _Error(C.Structure):
    _fields_ = OUT_HEADER + [("offset_known", U32), ("source_byte_offset", U64),
                             ("operation", C.c_char * 64), ("message", C.c_char * 384),
                             ("core_known", U32), ("core_stage", U32), ("detail", I32),
                             ("bit_known", U32), ("source_bit_offset", U64)]


class _Stream(C.Structure):
    _fields_ = [("struct_size", U32), ("index", U32), ("sample_rate", U32), ("channels", U32),
                ("is_default", U32), ("codec", C.c_char_p), ("language", C.c_char_p), ("title", C.c_char_p)]


class _Programme(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("programme", U32), ("sample_rate", U32),
                ("dependents", U32)]


_OnStream = C.CFUNCTYPE(I32, P, C.POINTER(_Stream))
_OnProgramme = C.CFUNCTYPE(I32, P, C.POINTER(_Programme))


class _ProbeConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("programme_known", U32), ("programme", U32),
                ("user", P), ("on_stream", _OnStream), ("on_programme", _OnProgramme)]


class _Config(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("programme", U32), ("layout", U32),
                ("index_path", C.c_char_p), ("speakers", Array),
                ("truehd_render_flags", U32), ("truehd_assume_au_offset", U32),
                ("truehd_segment_mode", U32), ("truehd_segment", U32),
                ("binaural_left_acn", C.POINTER(C.c_float)), ("binaural_right_acn", C.POINTER(C.c_float)),
                ("binaural_values_per_ear", U32), ("binaural_sample_rate", U32),
                ("native_profile_known", U32), ("native_profile", U32)]


class _Info(C.Structure):
    _fields_ = OUT_HEADER + [("stream", U32), ("programme", U32), ("layout", U32), ("sample_rate", U32),
                             ("channels", U32), ("frame_count_known", U32), ("frame_count", U64),
                             ("speakers", SpeakerStruct * 64)]

    def speaker_order(self):
        speakers = tuple(speaker(item) for item in self.speakers[:self.channels])
        if self.layout == LAYOUTS["binaural"][0]:
            return tuple(replace(s, name=name) for s, name in zip(speakers, ("left_ear", "right_ear")))
        return speakers


class _Block(C.Structure):
    _fields_ = OUT_HEADER + [("frames", U32), ("start_sample", U64)]


class _Stats(C.Structure):
    _fields_ = OUT_HEADER + [("index_reused", U32), ("scan_bytes", U64), ("read_bytes", U64),
                             ("preroll_frames", U64), ("checkpoints", U64)]


class _Pcm(C.Structure):
    _fields_ = [("struct_size", U32), ("sample_rate", U32), ("channels", U32), ("frames", U32),
                ("start_sample", U64), ("roles", C.POINTER(U32)), ("pcm", C.POINTER(C.c_float))]


class _MixSwitch(C.Structure):
    _fields_ = [("au", U64), ("mode", U32), ("reserved", U32)]


class _Ac4MixConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("selector", U32), ("presentation", U32),
                ("mode", U32), ("movie_time", U32), ("associated_gain_db", F64), ("preroll", U64),
                ("switches", C.POINTER(_MixSwitch)), ("switch_count", U32)]


class _DtsMixConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("presentation", U32), ("external_presentation", U32),
                ("drc_percent", U32), ("preroll", U64), ("external_path", C.c_char_p)]


class _Branch(C.Structure):
    _fields_ = [("from_entry", U32), ("to_entry", U32)]


class _DtsBranchConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("presentation", U32), ("profile", U32), ("layout", U32),
                ("adapt_bed", U32), ("start_at_xll", U32), ("branches", C.POINTER(_Branch)), ("branch_count", U32)]


_Cancel = C.CFUNCTYPE(U32, P)
_OnPcm = C.CFUNCTYPE(I32, P, C.POINTER(_Pcm))
_CANCELLED = -1000


class _Api(C.Structure):
    _fields_ = [("abi_major", U32), ("abi_minor", U32), ("written_size", U32),
                ("probe", C.CFUNCTYPE(I32, P, C.c_char_p, P, P)),
                ("open", C.CFUNCTYPE(I32, P, C.c_char_p, P, P, P, P)),
                ("read", C.CFUNCTYPE(I32, P, P, P, P)),
                ("seek", C.CFUNCTYPE(I32, P, U64, P, P, P)),
                ("close", C.CFUNCTYPE(None, P)),
                ("render_file", C.CFUNCTYPE(I32, P, C.c_char_p, C.c_char_p, P, U64, U64, P, P)),
                ("stats", C.CFUNCTYPE(I32, P, C.POINTER(_Stats))),
                ("ac4_mix", C.CFUNCTYPE(I32, C.c_char_p, C.POINTER(_Ac4MixConfig), _OnPcm, P, P)),
                ("dts_mix", C.CFUNCTYPE(I32, C.c_char_p, C.POINTER(_DtsMixConfig), _OnPcm, P, P)),
                ("dts_branch", C.CFUNCTYPE(I32, P, C.c_char_p, C.POINTER(_DtsBranchConfig), _OnPcm, P, P))]


def _text(value: bytes | None) -> str | None:
    return value.decode(errors="replace") if value else None


def _check(name: str, status: int, error: _Error):
    if status != OK:
        raise Error(name, status, {"status": status, "status_name": STATUS_NAMES.get(status, str(status)),
                                   "stage": _text(error.operation) or name, "message": _text(error.message),
                                   "byte": error.source_byte_offset if error.offset_known else None,
                                   "bit": error.source_bit_offset if error.bit_known else None,
                                   "core_stage": error.core_stage if error.core_known else None,
                                   "detail": error.detail if error.core_known else None})


def _path(value) -> bytes:
    path = os.fspath(value)
    if not isinstance(path, str):
        raise TypeError("expected a text path")
    if "\0" in path:
        raise ValueError("path contains a null character")
    return path.encode("utf-8")


def _optional(name: str, value: int | None, bits: int) -> int:
    sentinel = (1 << bits) - 1
    if value is None:
        return sentinel
    if unsigned(name, value, bits) == sentinel:
        raise ValueError(f"{name} must be less than {sentinel}")
    return value


def _layout(layout: str) -> int:
    if not isinstance(layout, str):
        raise TypeError("layout must be a string")
    if layout not in LAYOUTS:
        raise ValueError(f"unknown layout {layout!r}")
    return LAYOUTS[layout][0]


def _flag(name: str, value: bool) -> bool:
    if not isinstance(value, bool):
        raise TypeError(f"{name} must be a boolean")
    return value


def _mix_mode(mode: str) -> int:
    modes = ("combined", "main", "associated")
    if not isinstance(mode, str):
        raise TypeError("mix mode must be a string")
    if mode not in modes:
        raise ValueError(f"mix mode must be one of {', '.join(modes)}")
    return modes.index(mode)


def _branch_entry(entry: int | str) -> int:
    start, end = 0xffffffff, 0xfffffffe
    if isinstance(entry, str):
        if entry == "start":
            return start
        if entry == "end":
            return end
        raise ValueError("expected a BRANCHPT index, 'start' or 'end'")
    if unsigned("branch entry", entry, 32) >= end:
        raise ValueError("reserved BRANCHPT index")
    return entry


class _FileIO:
    """Each cursor retains both shared libraries through this binding."""

    def __init__(self, directory: Path, core: C.CDLL, core_abi: tuple[int, int]):
        names = {"darwin": ("libooa_io.dylib",), "win32": ("ooa_io.dll", "libooa_io.dll")}.get(
            sys.platform, ("libooa_io.so", "libooa_io.so.0"))
        for name in names:
            if (directory / name).is_file():
                self._dll = C.CDLL(str(directory / name))
                break
        else:
            raise FileNotFoundError(f"no libooa_io under {directory}")
        self.core, self.core_abi = core, core_abi
        try:
            entry = self._dll.ooa_io_get_api
        except AttributeError as exc:
            raise Error("ooa_io_get_api", -10) from exc
        entry.argtypes, entry.restype = [U32, U32, U32, P], I32
        self.api = api = _Api()
        status = entry(1, 0, C.sizeof(api), C.byref(api))
        if status != OK:
            raise Error("ooa_io_get_api", status)
        last = (_Api.render_file, _Api.stats, _Api.dts_branch)[min(api.abi_minor, 2)]
        if (api.abi_major != 1 or api.written_size < last.offset + last.size or
                not all(getattr(api, name) for name, _ in _Api._fields_[3:]
                        if getattr(_Api, name).offset <= last.offset)):
            raise Error("ooa_io_get_api", -10)
        self.abi = (api.abi_major, api.abi_minor)

    def _require_minor(self, feature: str, minor: int, *, core_minor: int | None = None) -> None:
        if self.abi < (1, minor):
            raise Error(feature, -10, {"stage": "ooa_io_get_api",
                                       "message": f"{feature} requires libooa_io ABI 1.{minor}"})
        if core_minor is not None and self.core_abi < (1, core_minor):
            raise Error(feature, -10, {"stage": "ooa_get_api",
                                       "message": f"{feature} requires libooa ABI 1.{core_minor}"})

    def _config(self, layout, stream, programme, index_path, native_rates, evolution_clock, assume_au_offset, segment,
                external_filters=None, binaural_sample_rate=None, native_profile=None):
        config = sized(_Config)
        if native_profile is not None:
            if native_profile not in NATIVE_PROFILES:
                raise ValueError(f"unknown native profile {native_profile!r}")
            self._require_minor("native_profile", 8)
            config.native_profile_known, config.native_profile = 1, NATIVE_PROFILES[native_profile]
        elif self.abi < (1, 8):
            config.struct_size = _Config.native_profile_known.offset
        if self.abi < (1, 7):
            config.struct_size = _Config.binaural_left_acn.offset
        if segment is not None:
            self._require_minor("TrueHD Matroska segments", 6)
            if isinstance(segment, str):
                if segment != "all":
                    raise ValueError("expected a segment number or 'all'")
                config.truehd_segment_mode = 2
            else:
                config.truehd_segment_mode = 1
                config.truehd_segment = unsigned("segment", segment, 32)
        elif self.abi < (1, 6):
            config.struct_size = _Config.truehd_segment_mode.offset
        config.truehd_render_flags = _render_flags(layout, _flag("native_rates", native_rates), evolution_clock,
                                                   external_filters, binaural_sample_rate)
        config.truehd_assume_au_offset = _flag("assume_au_offset", assume_au_offset)
        if external_filters is not None:
            self._require_minor("TrueHD external binaural filters", 7, core_minor=134)
            _set_external_filters(config, external_filters)
            config.binaural_sample_rate = binaural_sample_rate
        elif config.truehd_render_flags & TRUEHD_BINAURAL_96K:
            self._require_minor("96 kHz TrueHD binaural input", 5, core_minor=114)
        elif config.truehd_render_flags or config.truehd_assume_au_offset:
            self._require_minor("TrueHD file options", 4)
        elif self.abi < (1, 4):
            config.struct_size = _Config.truehd_render_flags.offset
        if isinstance(layout, str):
            config.layout = _layout(layout)
            if self.abi < (1, 3):
                config.struct_size = _Config.speakers.offset
        else:
            self._require_minor("custom_layout", 3)
            _set_custom_layout(config, layout, native_profile)
            config.layout = LAYOUT_CUSTOM
        config.stream = _optional("stream", stream, 32)
        if programme is not None:
            config.programme = unsigned("programme", programme, 32)
        if index_path is not None:
            self._require_minor("index_path", 1)
            config.index_path = _path(index_path)
        elif self.abi == (1, 0):
            config.struct_size = _Config.index_path.offset
        return config

    def probe(self, path, stream, programme) -> FileInfo:
        config, error = sized(_ProbeConfig), sized(_Error)
        config.stream = _optional("stream", stream, 32)
        if programme is not None:
            config.programme_known = 1
            config.programme = unsigned("programme", programme, 32)
        streams, programmes = [], []
        callback_error = None

        def collect(items, convert):
            def append(_user, record):
                nonlocal callback_error
                try:
                    items.append(convert(record.contents))
                    return OK
                except BaseException as exc:
                    callback_error = exc
                    return -3  # Return through C before raising the Python exception.
            return append

        config.on_stream = _OnStream(collect(streams, lambda s: StreamInfo(
            s.index, _text(s.codec), _text(s.language), _text(s.title), s.sample_rate or None,
            s.channels or None, bool(s.is_default))))
        if stream is not None or programme is not None:
            config.on_programme = _OnProgramme(collect(programmes, lambda p: ProgrammeInfo(
                p.stream, p.programme, p.sample_rate or None, p.dependents)))
        status = self.api.probe(self.core.ooa_get_api, _path(path), C.byref(config), C.byref(error))
        if callback_error is not None:
            raise callback_error
        _check("probe", status, error)
        return FileInfo(tuple(streams), tuple(programmes))

    def render_file(self, src, dst, layout, stream, programme, start_sample, frame_count, index_path,
                    native_rates, evolution_clock, assume_au_offset, segment=None,
                    external_filters=None, binaural_sample_rate=None, native_profile=None) -> RenderedFile:
        config = self._config(layout, stream, programme, index_path, native_rates, evolution_clock, assume_au_offset,
                              segment, external_filters, binaural_sample_rate, native_profile)
        info, error = sized(_Info), sized(_Error)
        output = _path(dst)
        first = unsigned("start_sample", start_sample, 64)
        count = _optional("frame_count", frame_count, 64)
        status = self.api.render_file(self.core.ooa_get_api, _path(src), output, C.byref(config),
                                      first, count, C.byref(info), C.byref(error))
        _check("render_file", status, error)
        return RenderedFile(Path(output.decode()), info.sample_rate, info.speaker_order(), info.frame_count)

    def _render_pcm(self, name, on_block, *args) -> FilePcm | None:
        if on_block is not None and not callable(on_block):
            raise TypeError("on_block must be callable")
        result = callback_error = None

        def receive(_user, record):
            nonlocal result, callback_error
            try:
                block = record.contents
                if result is not None:
                    copy_pcm(block, into=result.pcm)
                    return OK
                pcm = FilePcm(block.start_sample, block.sample_rate,
                              tuple(block.roles[:block.channels]), copy_pcm(block))
                if on_block is None:
                    result = pcm
                elif on_block(pcm) is False:
                    return _CANCELLED
                return OK
            except BaseException as exc:
                callback_error = exc
                return _CANCELLED

        error = sized(_Error)
        status = getattr(self.api, name)(*args, _OnPcm(receive), None, C.byref(error))
        if callback_error is not None:
            raise callback_error
        _check(name, status, error)
        return result

    def ac4_mix(self, path, stream, presentation_index, presentation_id, mode, associated_gain_db,
                switches, preroll, movie_time, on_block):
        self._require_minor("ac4_mix", 2)
        config = sized(_Ac4MixConfig)
        config.stream = _optional("stream", stream, 32)
        if presentation_index is not None and presentation_id is not None:
            raise ValueError("presentation_index and presentation_id are mutually exclusive")
        if presentation_index is not None:
            config.selector, config.presentation = 1, unsigned("presentation_index", presentation_index, 32)
        elif presentation_id is not None:
            config.selector, config.presentation = 2, unsigned("presentation_id", presentation_id, 32)
        config.mode = _mix_mode(mode)
        config.movie_time = _flag("movie_time", movie_time)
        config.preroll = unsigned("preroll", preroll, 64)
        if movie_time and (stream is None or preroll):
            raise ValueError("movie_time requires an MP4 stream and zero preroll")
        if isinstance(associated_gain_db, bool) or not isinstance(associated_gain_db, (int, float)):
            raise TypeError("associated_gain_db must be a number")
        if not associated_gain_db <= 0:
            raise ValueError("associated_gain_db must be in -inf..0")
        config.associated_gain_db = associated_gain_db
        changes = []
        for au, switch_mode in switches:
            au = unsigned("switch AU", au, 64)
            if changes and au <= changes[-1].au:
                raise ValueError("switch AUs must be strictly increasing")
            changes.append(_MixSwitch(au, _mix_mode(switch_mode)))
        if changes:
            config.switch_count = unsigned("switch_count", len(changes), 32)
            config.switches = (_MixSwitch * len(changes))(*changes)
        return self._render_pcm("ac4_mix", on_block, _path(path), C.byref(config))

    def dts_mix(self, path, stream, presentation, external_path, external_presentation, drc_percent,
                preroll, on_block):
        self._require_minor("dts_mix", 2)
        config = sized(_DtsMixConfig)
        config.stream = _optional("stream", stream, 32)
        config.presentation = unsigned("presentation", presentation, 3)
        config.external_presentation = unsigned("external_presentation", external_presentation, 3)
        if external_path is not None:
            config.external_path = _path(external_path)
        elif external_presentation:
            raise ValueError("external_presentation requires external_path")
        config.drc_percent = unsigned("drc_percent", drc_percent, 32)
        if drc_percent > 100:
            raise ValueError("drc_percent must be in 0..100")
        config.preroll = unsigned("preroll", preroll, 64)
        return self._render_pcm("dts_mix", on_block, _path(path), C.byref(config))

    def dts_branch(self, path, branches, layout, presentation, profile, adapt_bed, start_at_xll, on_block):
        from .dts import NATIVE_PRESENTATIONS
        self._require_minor("dts_branch", 2)
        config = sized(_DtsBranchConfig)
        config.presentation = unsigned("presentation", presentation, 3)
        if not isinstance(profile, str):
            raise TypeError("profile must be a string")
        if profile not in NATIVE_PRESENTATIONS or profile == "native_ace_v1":
            raise ValueError("profile must be a native Core, HD, XLL or Express presentation")
        config.profile = NATIVE_PRESENTATIONS[profile]
        config.layout = _layout(layout)
        config.adapt_bed = _flag("adapt_bed", adapt_bed)
        config.start_at_xll = _flag("start_at_xll", start_at_xll)
        if adapt_bed and layout == "binaural":
            raise ValueError("adapt_bed requires a speaker layout")
        if start_at_xll and profile not in ("native_xll_core_v1", "native_hd_objects_v1", "native_fixed_heights_v1",
                                            "native_exss_mix_v1", "native_auto_v1"):
            raise ValueError("start_at_xll requires a presentation with a Core and XLL")
        entries = [_Branch(_branch_entry(first), _branch_entry(last)) for first, last in branches]
        if not entries:
            raise ValueError("branches must contain at least one interval")
        config.branch_count = unsigned("branch_count", len(entries), 32)
        config.branches = (_Branch * len(entries))(*entries)
        return self._render_pcm("dts_branch", on_block, self.core.ooa_get_api, _path(path), C.byref(config))


class PcmCursor:
    """One fixed file selection. Use serially on a worker and close after use."""

    def __init__(self, io: _FileIO, path, layout: str | Sequence[Speaker], stream: int | None, programme: int | None,
                 index_path: str | os.PathLike | None = None, native_rates: bool = False,
                 evolution_clock: str | None = None, assume_au_offset: bool = False,
                 segment: int | str | None = None,
                 external_filters: tuple[Sequence[float], Sequence[float]] | None = None,
                 binaural_sample_rate: int | None = None, native_profile: str | None = None):
        self._io, self._handle, self._lock = io, P(), Lock()
        config = io._config(layout, stream, programme, index_path, native_rates, evolution_clock, assume_au_offset,
                            segment, external_filters, binaural_sample_rate, native_profile)
        info, error = sized(_Info), sized(_Error)
        status = io.api.open(io.core.ooa_get_api, _path(path), C.byref(config), C.byref(self._handle),
                             C.byref(info), C.byref(error))
        _check("open", status, error)
        self._info, self._speakers = info, info.speaker_order()
        self._layout = self._speakers if config.layout == LAYOUT_CUSTOM else layout

    @property
    def stream(self) -> int:
        return self._info.stream

    @property
    def programme(self) -> int:
        return self._info.programme

    @property
    def layout(self) -> str | tuple[Speaker, ...]:
        return self._layout

    @property
    def sample_rate(self) -> int:
        return self._info.sample_rate

    @property
    def frame_count(self) -> int | None:
        return self._info.frame_count if self._info.frame_count_known else None

    @property
    def speakers(self) -> tuple[Speaker, ...]:
        return self._speakers

    @property
    def stats(self) -> IoStats:
        """Read a snapshot of the open TrueHD cursor's counters (libooa_io ABI 1.1)."""
        with self._exclusive():
            handle = self._live()
            self._io._require_minor("stats", 1)
            stats = sized(_Stats)
            status = self._io.api.stats(handle, C.byref(stats))
            if status != OK:
                raise Error("stats", status)
            return IoStats(bool(stats.index_reused), stats.scan_bytes, stats.read_bytes,
                           stats.preroll_frames, stats.checkpoints)

    @property
    def closed(self) -> bool:
        return not self._handle

    @contextmanager
    def _exclusive(self):
        # ctypes releases the GIL, and seek may call back into Python.
        if not self._lock.acquire(blocking=False):
            raise RuntimeError("PCM cursor is already in use")
        try:
            yield
        finally:
            self._lock.release()

    def _live(self):
        if self.closed:
            raise ClosedError("PCM cursor is closed")
        return self._handle

    def __enter__(self):
        self._live()
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def close(self) -> None:
        """Release the cursor once. Delivered PCM and speaker metadata remain valid."""
        with self._exclusive():
            if self._handle:
                handle = self._handle.value
                self._handle.value = None
                self._io.api.close(handle)

    def read(self, n: int) -> PcmBlock | None:
        """Read up to n frames per channel. Only clean, drained EOF returns None."""
        with self._exclusive():
            handle = self._live()
            if not unsigned("n", n, 32):
                raise ValueError("n must be positive")
            # At most 1 MiB of float PCM for 64 outputs.
            capacity = min(n, 4096)
            planes = tuple(array("f", [0]) * capacity for _ in self.speakers)
            buffer = sized(AudioBuffer)
            buffer.channel_count, buffer.frame_capacity = len(planes), capacity
            buffer.planes = (C.POINTER(C.c_float) * len(planes))(
                *((C.c_float * capacity).from_buffer(p) for p in planes))
            block, error = sized(_Block), sized(_Error)
            status = self._io.api.read(handle, C.byref(buffer), C.byref(block), C.byref(error))
            if status == END:
                self._info.frame_count = block.start_sample
                self._info.frame_count_known = 1
                return None
            _check("read", status, error)
            del buffer  # Release the exported views before shortening the arrays.
            if block.frames < capacity:
                for plane in planes:
                    del plane[block.frames:]
            return PcmBlock(block.start_sample, planes)

    def seek(self, *, sample: int | None = None, seconds: float | None = None,
             cancel: Callable[[], bool] | None = None) -> int:
        """Position the next read by sample or seconds (rounded down). A true cancel()
        requests cancellation and preserves the original position and pending PCM."""
        with self._exclusive():
            handle = self._live()
            if (sample is None) == (seconds is None):
                raise ValueError("provide exactly one of sample or seconds")
            if seconds is not None:
                if isinstance(seconds, bool) or not isinstance(seconds, (int, float)):
                    raise TypeError("seconds must be a number")
                frames = seconds * self.sample_rate
                if isinstance(frames, float) and not math.isfinite(frames):
                    raise ValueError("seconds must specify a finite sample position")
                sample = math.floor(frames)
            target = unsigned("sample", sample, 64)
            if cancel is not None and not callable(cancel):
                raise TypeError("cancel must be callable")
            callback_error = None

            def cancelled(_user):
                nonlocal callback_error
                try:
                    return int(bool(cancel()))
                except BaseException as exc:
                    callback_error = exc
                    return 1

            callback = _Cancel(cancelled) if cancel is not None else None
            error = sized(_Error)
            status = self._io.api.seek(handle, target, callback, None, C.byref(error))
            if callback_error is not None:
                raise callback_error
            _check("seek", status, error)
            return target
