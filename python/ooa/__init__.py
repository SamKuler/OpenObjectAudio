# SPDX-License-Identifier: Apache-2.0
"""Offline base-audio decoding through the versioned libooa C function table.

Load an explicit shared library, then decode AC-3/E-AC-3 bytes into PCM that
Python owns. Every delivered frame is copied out of libooa and released before it
reaches the caller, so results stay valid after the decoder or library closes.
"""
from __future__ import annotations

import array
import ctypes as C
import dataclasses
from dataclasses import dataclass, field
import os
from pathlib import Path
import sys
from typing import Iterable, Iterator

__all__ = ["Library", "Decoder", "StreamConfig", "Frame", "Speaker", "Error", "CapabilityError",
           "ClosedError", "END", "read_chunks", "ABI_MAJOR", "ABI_MINOR"]

ABI_MAJOR, ABI_MINOR = 1, 1

OK, NEED_INPUT, NEED_OUTPUT, END, CONFIG_CHANGED = 0, 1, 2, 3, 4
STATUS_NAMES = {0: "ok", 1: "need_input", 2: "need_output", 3: "end", 4: "config_changed",
                -1: "buffer_too_small", -2: "invalid_argument", -3: "invalid_state", -4: "unsupported",
                -5: "binding_unresolved", -6: "corrupt", -7: "truncated", -8: "limit_exceeded",
                -9: "dependency_error", -10: "abi_mismatch", -11: "out_of_memory", -12: "not_found",
                -13: "io_error"}
STAGES = ["input", "framing", "base", "carrier", "joc", "oamd", "reconstruction", "binding", "timeline",
          "scene_render", "oamd_render", "host_delivery", "iamf_obu", "iamf_codec", "iamf_element",
          "iamf_binding", "oar_render"]
# ooa_capability_query features in enum order, with the ABI minor that added each.
FEATURES = ["decode", "joc", "scene_render", "oamd_render", "isf", "realtime", "iamf_decode", "oar_render",
            "adm_read"]
FEATURE_MINOR = {"iamf_decode": 3, "oar_render": 3, "adm_read": 4}
OAMD_RENDER = FEATURES.index("oamd_render")
# Selectable native OAMD rendering algorithms (ID 0 is historical and never supported).
NATIVE_RENDER_PROFILES = {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3}
ROLES = ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right", "side_left",
         "side_right", "rear_left", "rear_right", "top_front_left", "top_front_right", "top_side_left",
         "top_side_right", "top_middle_left", "top_middle_right", "top_rear_left", "top_rear_right",
         "top_centre", "custom", "back_centre", "front_left_of_centre", "front_right_of_centre",
         "surround_direct_left", "surround_direct_right", "wide_left", "wide_right", "top_front_centre",
         "top_surround_left", "top_surround_right", "lfe2"]
ACCESS_UNIT, BYTE_STREAM = 0, 1
BASE_AUDIO = 1
CLIP_ENCODED_DOWNMIX = 0

U32, U64, I32, I64, F64 = C.c_uint32, C.c_uint64, C.c_int32, C.c_int64, C.c_double
OUT_HEADER = [("struct_size", U32), ("written_size", U32), ("required_size", U32)]


class Rational(C.Structure):
    _fields_ = [("num", I64), ("den", I64)]


class Time(C.Structure):
    _fields_ = [("ticks", I64), ("time_base", Rational), ("valid", U32), ("reserved", U32)]


class Array(C.Structure):
    _fields_ = [("data", C.c_void_p), ("count", U32), ("stride", U32)]


class Range(C.Structure):
    _fields_ = [("begin_known", U32), ("end_known", U32), ("begin", U32), ("end", U32)]


class CapabilityQuery(C.Structure):
    _fields_ = [("struct_size", U32), ("feature", U32), ("required_flags", U32),
                ("native_profile_known", U32), ("native_profile", U32)]


class CapabilityInfo(C.Structure):
    _fields_ = OUT_HEADER + [("supported", U32), ("library_version", C.c_char_p),
                             ("native_render_profile_known", U32), ("native_render_profile", U32)]


class DecoderConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("input_mode", U32), ("intent", U32),
                ("presentation_source_id", U32), ("clip_policy", U32), ("epoch", U64)]


class Input(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("bytes", C.c_void_p), ("byte_count", U64),
                ("epoch", U64), ("offset_known", U32), ("source_byte_offset", U64), ("pts", Time),
                ("dts", Time)]


class SpeakerStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("role", U32), ("custom_id", U32), ("position_known", U32),
                ("azimuth", F64), ("elevation", F64), ("distance", F64)]


class StreamConfigStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("config_id", U64), ("epoch", U64), ("access_unit", U64), ("source_byte_offset", U64),
        ("start_sample", I64), ("sample_rate", U32), ("presentation_source_id", U32), ("profile", U32),
        ("max_block_samples", U32), ("signal_count", U32), ("element_count", U32), ("speakers", Array),
        ("pts", Time), ("delay_samples", U32), ("tail_samples", U32), ("presentation_id", U64),
        ("downmix_known", U32), ("downmix_config", U32), ("signal_profile_known", U32), ("signal_profile", U32),
        ("slots", C.c_void_p), ("slot_count", U32)]


class DiagnosticStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("status", I32), ("stage", U32), ("detail", I32), ("epoch", U64), ("byte_known", U32),
        ("bit_known", U32), ("au_known", U32), ("sample_known", U32), ("source_byte_offset", U64),
        ("source_bit_offset", U64), ("access_unit", U64), ("sample", I64), ("message", C.c_char_p),
        ("element_known", U32), ("slot_known", U32), ("issue_known", U32), ("origin_known", U32),
        ("element_index", U64), ("slot_index", U64), ("issue_bit", U64), ("native_issue", U32),
        ("property_origin", U32), ("backend_known", U32), ("backend_stage", U32), ("backend_status", U32),
        ("backend_detail", I32)]


class PayloadLocation(C.Structure):
    _fields_ = [("known", U32), ("blob_index", U32), ("word_swapped", U32), ("error_bit_known", U32),
                ("source_byte_offset", U64), ("source_bit_offset", U64), ("bit_count", U64), ("error_bit", U64)]


class FrameInfoStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("epoch", U64), ("sample_rate", U32), ("sample_count", U32), ("start_sample", I64),
        ("codec_valid", Range), ("profile", U32), ("signal_count", U32), ("element_count", U32),
        ("update_count", U32), ("blob_count", U32), ("access_unit", U64), ("source_byte_offset", U64),
        ("pts", Time), ("dts", Time), ("source_known", U32), ("intent", U32), ("presentation_source_id", U32),
        ("filter_tail", U32), ("delay_samples", U32), ("tail_samples", U32), ("source_count", U32),
        ("control_count", U32), ("gain_count", U32), ("base_decoded", U32), ("joc_decoded", U32),
        ("oamd_decoded", U32), ("signals_reconstructed", U32), ("scene_bound", U32), ("sequence", U64),
        ("config_id", U64), ("presentation_id", U64), ("carrier_status", U32), ("strict_wrapper", U32),
        ("carrier_timing_known", U32), ("carrier_timing", U32), ("downmix_known", U32),
        ("downmix_config", U32), ("signal_profile", U32), ("source_pts", Time), ("joc_error_known", U32),
        ("joc_error", U32), ("oamd_error_known", U32), ("oamd_error", U32),
        ("inspect_joc_source", PayloadLocation), ("inspect_oamd_source", PayloadLocation),
        ("eac3_extension_type_a", U32)]


class SignalView(C.Structure):
    _fields_ = OUT_HEADER + [("signal_id", U64), ("samples", C.POINTER(C.c_float)), ("sample_count", U32),
                             ("sample_stride", U32)]


P = C.c_void_p
# Function table entries in ooa_api_v1 order. Only the signatures used here are typed.
TABLE = [
    ("query_capability", (I32, P, P)), ("decoder_create", (I32, P, P)), ("decoder_destroy", (None, P)),
    ("decoder_push", (I32, P, P, P)), ("decoder_receive", (I32, P, P)), ("decoder_finish", (I32, P)),
    ("decoder_reset", (I32, P, U64)), ("decoder_pending_config", (I32, P, P)),
    ("decoder_accept_config", (I32, P, U64, U64)), ("decoder_diagnostic", (I32, P, P)),
    ("frame_create", None), ("frame_retain", None), ("frame_release", (None, P)), ("frame_info", (I32, P, P)),
    ("frame_signal", (I32, P, U32, P)), ("frame_element", None), ("frame_update", None), ("frame_blob", None),
    ("renderer_create", None), ("renderer_destroy", None), ("renderer_process", None), ("renderer_drain", None),
    ("renderer_reset", None), ("renderer_diagnostic", None), ("frame_source", None), ("frame_issue", None),
    ("frame_control", None), ("frame_gain", None), ("renderer_speaker", None)]


class Table(C.Structure):
    _fields_ = OUT_HEADER + [("abi_major", U32), ("abi_minor", U32), ("reserved", U32)] + [
        (name, P) for name, _ in TABLE]


REQUIRED = [name for name, signature in TABLE if signature]


def unsigned(name: str, value, bits: int) -> int:
    """Checks an integer against its C type so ctypes never truncates it."""
    if not isinstance(value, int) or isinstance(value, bool):
        raise TypeError(f"{name} must be an integer")
    if not 0 <= value < (1 << bits):
        raise ValueError(f"{name} must be in 0..{(1 << bits) - 1}")
    return value


def sized(kind):
    value = kind()
    value.struct_size = C.sizeof(kind)
    return value


class Error(RuntimeError):
    """A libooa call failed. diagnostic holds the decoder's report when one exists."""

    def __init__(self, operation: str, status: int, diagnostic: dict | None = None):
        self.operation, self.status, self.diagnostic = operation, status, diagnostic
        name = STATUS_NAMES.get(status, str(status))
        detail = ""
        if diagnostic:
            detail = f" at {diagnostic['stage']} stage"
            if diagnostic.get("message"):
                detail += f": {diagnostic['message']}"
        super().__init__(f"{operation} returned {name} ({status}){detail}")

    @property
    def status_name(self) -> str:
        return STATUS_NAMES.get(self.status, str(self.status))


class CapabilityError(Error):
    """The loaded library lacks a module that the operation requires."""

    def __init__(self, feature: str):
        RuntimeError.__init__(self, f"libooa was built without the {feature} module")
        self.operation, self.status, self.diagnostic, self.feature = "query_capability", -4, None, feature


class ClosedError(RuntimeError):
    pass


@dataclass(frozen=True)
class Speaker:
    role: int
    name: str
    custom_id: int
    position: tuple[float, float, float] | None  # azimuth, elevation, distance when known.


@dataclass(frozen=True)
class StreamConfig:
    config_id: int
    epoch: int  # The epoch accepted for this configuration.
    sample_rate: int
    programme: int  # Native independent programme ID (presentation_source_id).
    presentation_id: int
    speakers: tuple[Speaker, ...]
    signal_count: int
    access_unit: int
    source_byte_offset: int
    start_sample: int
    delay_samples: int
    tail_samples: int


@dataclass(frozen=True)
class Frame:
    """PCM owned by Python: one array('f') per signal, in the configuration's speaker order."""
    config: StreamConfig
    epoch: int
    sample_rate: int
    start_sample: int  # Source sample clock of the first sample.
    signal_ids: tuple[int, ...]
    planes: tuple[array.array, ...] = field(repr=False)
    codec_valid: tuple[int | None, int | None]  # Frame-relative valid range; None = open edge.
    access_unit: int | None
    source_byte_offset: int | None
    filter_tail: bool

    @property
    def sample_count(self) -> int:
        return len(self.planes[0]) if self.planes else 0

    @property
    def speakers(self) -> tuple[Speaker, ...]:
        return self.config.speakers


def speaker(entry: SpeakerStruct) -> Speaker:
    name = ROLES[entry.role] if entry.role < len(ROLES) else "unknown"
    position = (entry.azimuth, entry.elevation, entry.distance) if entry.position_known else None
    return Speaker(entry.role, name, entry.custom_id, position)


class Library:
    """An explicitly loaded libooa. The wrapper needs the ABI 1.1 function table;
    abi holds the (major, minor) ABI that the loaded library implements."""

    def __init__(self, path: str | os.PathLike):
        self.path = Path(path)
        if not self.path.is_file():
            raise FileNotFoundError(f"libooa not found: {self.path}")
        self._dll = C.CDLL(str(self.path))
        entry = self._dll.ooa_get_api
        entry.argtypes = [U32, U32, U32, P]
        entry.restype = I32
        table = sized(Table)
        status = entry(ABI_MAJOR, ABI_MINOR, C.sizeof(table), C.byref(table))
        if status != OK:
            raise Error("ooa_get_api", status)
        last = getattr(Table, REQUIRED[-1])
        if table.abi_major != ABI_MAJOR or table.abi_minor < ABI_MINOR or table.written_size < last.offset + last.size:
            raise Error("ooa_get_api", -10)
        self.abi = (table.abi_major, table.abi_minor)
        self._table = table
        self._calls = {}
        for name, signature in TABLE:
            if signature is None:
                continue
            pointer = getattr(table, name)
            if not pointer:
                raise Error("ooa_get_api", -10)
            restype, *argtypes = signature
            self._calls[name] = C.CFUNCTYPE(restype, *argtypes)(pointer)
        self.version = (self._query(0).library_version or b"").decode()

    @classmethod
    def from_prefix(cls, prefix: str | os.PathLike) -> "Library":
        """Loads the shared library of an installed SDK prefix."""
        prefix = Path(prefix)
        patterns = {"darwin": ["lib/libooa.dylib"], "win32": ["bin/ooa.dll", "bin/libooa.dll"]}.get(
            sys.platform, ["lib/libooa.so", "lib64/libooa.so"])
        for pattern in patterns:
            if (prefix / pattern).is_file():
                return cls(prefix / pattern)
        raise FileNotFoundError(f"no libooa under {prefix}")

    def call(self, name: str, *args):
        return self._calls[name](*args)

    def _query(self, feature: int, profile: int | None = None) -> CapabilityInfo:
        query, info = sized(CapabilityQuery), sized(CapabilityInfo)
        query.feature = feature
        if profile is not None:
            query.native_profile_known, query.native_profile = 1, profile
        status = self.call("query_capability", C.addressof(query), C.addressof(info))
        if status != OK:
            raise Error("query_capability", status)
        return info

    def _capability(self, feature: int) -> tuple[bool, str]:
        minor = FEATURE_MINOR.get(FEATURES[feature], 0)
        if self.abi[1] < minor:
            return False, self.version  # A library older than the feature cannot have it.
        info = self._query(feature)
        return bool(info.supported), (info.library_version or b"").decode()

    def capabilities(self) -> dict[str, bool]:
        """Modules compiled into this binary, one entry per feature of its query."""
        return {name: self._capability(index)[0] for index, name in enumerate(FEATURES)}

    def capability_report(self) -> dict:
        """The library's ABI, version, modules and native rendering algorithms:
        the same fields as `ooa capabilities` prints for this library."""
        default = self._query(OAMD_RENDER)
        profiles = {}
        for name, profile in NATIVE_RENDER_PROFILES.items():
            info = self._query(OAMD_RENDER, profile)
            if info.supported:
                profiles[name] = info.native_render_profile
        return {"abi_major": self.abi[0], "abi_minor": self.abi[1], "library_version": self.version,
                "native_render_profile": default.native_render_profile if default.native_render_profile_known
                else None, "native_render_profiles": profiles, "features": self.capabilities()}

    def require(self, feature: str) -> None:
        if not self._capability(FEATURES.index(feature))[0]:
            raise CapabilityError(feature)

    def decoder(self, *, programme: int = 0, input_mode: str = "byte_stream", epoch: int = 1) -> "Decoder":
        return Decoder(self, programme=programme, input_mode=input_mode, epoch=epoch)


class Decoder:
    """A base-audio decoding session. Use as a context manager or call close().

    Low-level steps mirror the C API: push() returns the accepted byte count and
    stops early under backpressure; receive() yields frames, configuration events,
    None for more input, or END. decode() drives that loop for whole inputs.
    """

    def __init__(self, library: Library, *, programme: int = 0, input_mode: str = "byte_stream", epoch: int = 1):
        if input_mode not in ("byte_stream", "access_unit"):
            raise ValueError("input_mode must be byte_stream or access_unit")
        programme, epoch = unsigned("programme", programme, 32), unsigned("epoch", epoch, 64)
        library.require("decode")
        self.library = library
        self.programme = programme
        self.epoch = epoch
        self._accepted = 0
        self._ended = False
        self._configs: dict[int, StreamConfig] = {}
        self._handle = P()
        config = sized(DecoderConfig)
        config.input_mode = BYTE_STREAM if input_mode == "byte_stream" else ACCESS_UNIT
        config.intent = BASE_AUDIO
        config.presentation_source_id = programme
        config.clip_policy = CLIP_ENCODED_DOWNMIX
        config.epoch = epoch
        status = library.call("decoder_create", C.addressof(config), C.byref(self._handle))
        if status != OK:
            raise Error("decoder_create", status)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    @property
    def closed(self) -> bool:
        return not self._handle

    def close(self) -> None:
        """Destroys the session. Repeated calls do nothing; delivered frames stay valid."""
        if self._handle:
            handle, self._handle = self._handle, P()
            self.library.call("decoder_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("decoder is closed")
        return self._handle

    def diagnostic(self) -> dict:
        d = sized(DiagnosticStruct)
        status = self.library.call("decoder_diagnostic", self._live(), C.addressof(d))
        if status != OK:
            raise Error("decoder_diagnostic", status)
        known = lambda flag, value: value if flag else None  # noqa: E731
        result = {"status": d.status, "status_name": STATUS_NAMES.get(d.status, str(d.status)),
                  "stage": STAGES[d.stage] if d.stage < len(STAGES) else str(d.stage), "detail": d.detail,
                  "epoch": d.epoch, "byte": known(d.byte_known, d.source_byte_offset),
                  "bit": known(d.bit_known, d.source_bit_offset), "access_unit": known(d.au_known, d.access_unit),
                  "sample": known(d.sample_known, d.sample),
                  "message": d.message.decode(errors="replace") if d.message else None}
        if d.backend_known:
            result["backend"] = {"stage": d.backend_stage, "status": d.backend_status, "detail": d.backend_detail}
        return result

    def _fail(self, operation: str, status: int):
        try:
            diagnostic = self.diagnostic()
        except Error:
            diagnostic = None
        raise Error(operation, status, diagnostic)

    def push(self, data: bytes | bytearray | memoryview, *, source_byte_offset: int | None = None) -> int:
        """Offers bytes and returns how many were accepted. Fewer than len(data)
        means backpressure: receive() until it asks for input, then push the rest."""
        self._live()
        view = memoryview(data).cast("B")
        buffer = (C.c_char * len(view)).from_buffer_copy(view) if len(view) else None
        return self._push_at(buffer, 0, len(view), source_byte_offset)

    def _push_at(self, buffer, offset: int, length: int, source_byte_offset: int | None = None) -> int:
        """Pushes buffer[offset:offset+length] without copying it again."""
        handle = self._live()
        item = sized(Input)
        item.bytes = C.addressof(buffer) + offset if length else None
        item.byte_count = length
        item.epoch = self.epoch
        if source_byte_offset is not None:
            item.offset_known = 1
            item.source_byte_offset = unsigned("source_byte_offset", source_byte_offset, 64)
        consumed = U64()
        status = self.library.call("decoder_push", handle, C.addressof(item), C.byref(consumed))
        if status not in (OK, NEED_INPUT, NEED_OUTPUT):
            self._fail("decoder_push", status)
        if consumed.value > length:
            raise Error("decoder_push", -2)
        return consumed.value

    def finish(self) -> None:
        """Marks end of input. Keep calling receive() until it returns END."""
        status = self.library.call("decoder_finish", self._live())
        if status != OK:
            self._fail("decoder_finish", status)

    def reset(self, epoch: int) -> None:
        """Clears decoding history, keeps the programme selection and starts a new epoch.
        Frames delivered before the reset keep their own configuration objects."""
        epoch = unsigned("epoch", epoch, 64)
        status = self.library.call("decoder_reset", self._live(), epoch)
        if status != OK:
            self._fail("decoder_reset", status)
        self.epoch = epoch
        self._accepted = 0
        self._configs.clear()

    def pending_config(self) -> StreamConfig:
        raw = sized(StreamConfigStruct)
        status = self.library.call("decoder_pending_config", self._live(), C.addressof(raw))
        if status != OK:
            self._fail("decoder_pending_config", status)
        speakers = []
        for index in range(raw.speakers.count):
            entry = SpeakerStruct.from_address(raw.speakers.data + index * raw.speakers.stride)
            speakers.append(speaker(entry))
        return StreamConfig(raw.config_id, self.epoch, raw.sample_rate, raw.presentation_source_id,
                            raw.presentation_id, tuple(speakers), raw.signal_count, raw.access_unit,
                            raw.source_byte_offset, raw.start_sample, raw.delay_samples, raw.tail_samples)

    def accept_config(self, config: StreamConfig, epoch: int | None = None) -> StreamConfig:
        """Accepts a pending configuration. The first one keeps the creation (or reset)
        epoch; later ones default to the next epoch, wrapping from 2**64 - 1 to 0 like
        the 64-bit epoch counter of the CLI and C API."""
        if epoch is None:
            epoch = self.epoch if not self._accepted else (self.epoch + 1) % (1 << 64)
        epoch = unsigned("epoch", epoch, 64)
        status = self.library.call("decoder_accept_config", self._live(), config.config_id, epoch)
        if status != OK:
            self._fail("decoder_accept_config", status)
        self.epoch = epoch
        self._accepted += 1
        accepted = dataclasses.replace(config, epoch=epoch)
        # The previous configuration's frames, filter tail included, precede this
        # event, and every delivered Frame holds its own configuration.
        self._configs = {config.config_id: accepted}
        return accepted

    def receive(self):
        """Returns a Frame, a pending StreamConfig to accept, None when more input
        is needed, or the END constant after finish()."""
        out = P()
        status = self.library.call("decoder_receive", self._live(), C.byref(out))
        if status == NEED_INPUT:
            return None
        if status == END:
            return END
        if status == CONFIG_CHANGED:
            return self.pending_config()
        if status != OK:
            self._fail("decoder_receive", status)
        try:
            return self._copy(out)
        finally:
            self.library.call("frame_release", out)

    def _copy(self, frame) -> Frame:
        info = sized(FrameInfoStruct)
        status = self.library.call("frame_info", frame, C.addressof(info))
        if status != OK:
            raise Error("frame_info", status)
        planes, ids = [], []
        for index in range(info.signal_count):
            view = sized(SignalView)
            status = self.library.call("frame_signal", frame, index, C.addressof(view))
            if status != OK:
                raise Error("frame_signal", status)
            stride = view.sample_stride or 1
            values = array.array("f")
            if stride == 1:
                if view.sample_count:
                    values.frombytes(C.string_at(view.samples, view.sample_count * C.sizeof(C.c_float)))
            else:
                values.extend(view.samples[i * stride] for i in range(view.sample_count))
            planes.append(values)
            ids.append(view.signal_id)
        valid = info.codec_valid
        config = self._configs.get(info.config_id)
        if config is None:
            raise Error("frame_info", -3)
        return Frame(config, info.epoch, info.sample_rate, info.start_sample, tuple(ids), tuple(planes),
                     (valid.begin if valid.begin_known else None, valid.end if valid.end_known else None),
                     info.access_unit if info.source_known else None,
                     info.source_byte_offset if info.source_known else None, bool(info.filter_tail))

    def _drain(self) -> Iterator:
        """Yields until the decoder asks for input or ends; sets _ended at END."""
        self._ended = False
        while True:
            event = self.receive()
            if event is None:
                return
            if event is END:
                self._ended = True
                return
            if isinstance(event, StreamConfig):
                yield self.accept_config(event)
            else:
                yield event

    def decode(self, chunks: Iterable[bytes]) -> Iterator[StreamConfig | Frame]:
        """Decodes byte chunks to the end of input, accepting each configuration.
        Yields every accepted StreamConfig followed by its frames."""
        for chunk in chunks:
            view = memoryview(chunk).cast("B")
            if not len(view):
                continue
            buffer = (C.c_char * len(view)).from_buffer_copy(view)
            offset = 0
            while offset < len(view):
                used = self._push_at(buffer, offset, len(view) - offset)
                offset += used
                delivered = 0
                for event in self._drain():
                    delivered += 1
                    yield event
                if used == 0 and delivered == 0:
                    raise Error("decoder_push", -3)
        self.finish()
        while True:
            delivered = 0
            for event in self._drain():
                delivered += 1
                yield event
            if self._ended:
                return
            if delivered == 0:
                raise Error("decoder_receive", -3)  # Input requested after finish.


def read_chunks(path: str | os.PathLike, size: int = 1 << 16) -> Iterator[bytes]:
    with open(path, "rb") as source:
        while chunk := source.read(size):
            yield chunk
