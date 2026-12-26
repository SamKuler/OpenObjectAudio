# SPDX-License-Identifier: Apache-2.0
"""ADM/BW64 (ABI 1.4) and serial ADM (ABI 1.50) through libooa's C readers.

AdmReader reads a seekable source: a path, a bytes-like object or a binary
file with seek() and read(). Metadata and frames are copied into Python
objects, so they stay valid after the reader closes. The reader keeps its
source until close(); a file object passed in stays open and owned by the
caller. AdmSerialReader pairs a sequence of XML documents with separate
interleaved float32 PCM.
"""
from __future__ import annotations

from collections.abc import Mapping
import ctypes as C
from contextlib import closing
from dataclasses import dataclass, field
from fractions import Fraction
from numbers import Real
import os
from pathlib import Path
import sys
from typing import Iterator, Optional, Tuple

from . import (ADM_OBJECT_CONTROLS, END, F64, I32, I64, NEED_INPUT, NEED_OUTPUT, OK, OUT_HEADER, P, U32, U64,
               CapabilityError, ClosedError, Error, STATUS_NAMES, signed, sized, unsigned)
from .scene import FractionStruct, NativeFrame, SceneFrame, _fraction, _has_field

INVALID_STATE, NOT_FOUND, IO_ERROR = -3, -12, -13
STAGES = ["container", "xml", "binding", "timeline", "reader"]
XML_CARRIER_FLAGS = {"axml": 2, "bxml": 4, "sxml": 8}
SELECT_TRANSPORT = 16
MULTI_TRANSPORT = 32
MATRIX_CONTROLS = 64
MATRIX_FIR = 128
SERIAL_FIR = 256
# ooa_adm_object_control.parameter and ooa_adm_path_view.parameters use the same order.
OBJECT_PARAMETERS = ("gain", "mute", "azimuth", "elevation", "distance", "x", "y", "z")
SERIAL_TYPES = ("header", "full", "intermediate", "divided", "all")
SERIAL_REFERENCES = ("total", "local")
SERIAL_CHANGES = ("added", "changed", "extended", "expired")
SERIAL_STATUSES = ("presented", "resynchronised", "waiting", "partial")
NATIVE_FLOAT_FORMATS = ("f", "@f", "=f", "<f" if sys.byteorder == "little" else ">f")
READ_AT = C.CFUNCTYPE(I32, P, U64, P, U64)
TRANSPORT_CALLBACK = C.CFUNCTYPE(I32, P, C.c_char_p, C.c_char_p, U32, U32)


class Input(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("context", P), ("read_at", READ_AT),
                ("byte_count", U64)]


class FileTransport(C.Structure):
    _fields_ = [("transport_id", C.c_char_p), ("input", Input)]


class TransportLayout(C.Structure):
    _fields_ = [("id", C.c_char_p), ("channels", U32)]


class TransportPcm(C.Structure):
    _fields_ = [("transport_id", C.c_char_p), ("interleaved", C.POINTER(C.c_float)),
                ("start_sample", I64), ("epoch", U64), ("sample_rate", U32), ("channels", U32),
                ("frame_count", U32)]


class MatrixVariable(C.Structure):
    _fields_ = [("name", C.c_char_p), ("value", C.c_char_p)]


class ObjectControl(C.Structure):
    _fields_ = [("object_id", C.c_char_p), ("parameter", U32), ("value", F64)]


class ControlRange(C.Structure):
    _fields_ = [("enabled", U32), ("value", F64), ("minimum", F64), ("maximum", F64)]


class Config(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("programme_id", C.c_char_p), ("epoch", U64),
                ("limits", P), ("complementary_objects", C.POINTER(C.c_char_p)),
                ("complementary_object_count", U32), ("complementary_reserved", U32), ("transport_id", C.c_char_p),
                ("matrix_variables", C.POINTER(MatrixVariable)), ("matrix_variable_count", U32),
                ("object_controls", C.POINTER(ObjectControl)), ("object_control_count", U32)]


class SerialConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("sample_rate", U32), ("channels", U32),
                ("programme_id", C.c_char_p), ("transport_id", C.c_char_p), ("epoch", U64), ("limits", P),
                ("transports", C.POINTER(TransportLayout)), ("transport_count", U32),
                ("matrix_variables", C.POINTER(MatrixVariable)), ("matrix_variable_count", U32),
                ("matrix_max_delay_samples", U32),
                ("object_controls", C.POINTER(ObjectControl)), ("object_control_count", U32)]


class SerialView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("status", U32), ("type", U32), ("time_reference", U32), ("transport_tracks", U32),
        ("epoch", U64), ("counter", U64), ("start_sample", I64), ("sample_count", U32),
        ("chunk", U32), ("chunk_count", U32), ("count_to_full_known", U32), ("count_to_same_chunk_known", U32),
        ("count_to_full", U64), ("count_to_same_chunk", U64), ("frame_format_id", C.c_char_p),
        ("flow_id", C.c_char_p), ("start", C.c_char_p), ("duration", C.c_char_p),
        ("change_count", U64), ("chunk_element_count", U64)]


class DiagnosticStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("status", I32), ("stage", U32), ("byte_known", U32), ("xml_line_known", U32), ("xml_column_known", U32),
        ("chna_row_known", U32), ("byte_offset", U64), ("xml_line", U64), ("xml_column", U64), ("chna_row", U32),
        ("message_bytes", U64), ("message", C.c_char * 256)]


class MetadataView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("sample_rate", U32), ("channels", U32), ("bits_per_sample", U32), ("declared_programme_frames_known", U32),
        ("explicit_version_known", U32), ("explicit_version", U32), ("source_frames", U64),
        ("readable_frames", U64), ("declared_programme_frames", U64), ("programme_count", U64),
        ("element_count", U64), ("profile", C.c_char_p), ("selected_programme", C.c_char_p), ("axml", P),
        ("axml_bytes", U64), ("sample_format", U32), ("valid_bits_per_sample", U32), ("diffuse", U32),
        ("diffuse_reserved", U32), ("complementary_group_count", U64),
        ("xml_carrier", U32), ("xml_compressed", U32), ("serial_documents", U64), ("serial_document", U64),
        ("transport_id", C.c_char_p)]


class ProgrammeView(C.Structure):
    _fields_ = OUT_HEADER + [("id", C.c_char_p), ("name", C.c_char_p), ("start", C.c_char_p), ("end", C.c_char_p)]


class BindingView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("element_id", U64), ("signal_id", U64), ("content_id", C.c_char_p), ("channel_id", C.c_char_p),
        ("uid", C.c_char_p), ("content_occurrence", U64), ("object_path_count", U64), ("pack_path_count", U64),
        ("pack_instance", U64), ("slot", U64), ("physical_track_known", U32), ("physical_track", U32),
        ("chna_row_known", U32), ("chna_row", U32), ("transport_id", C.c_char_p), ("transport_track", U32),
        ("matrix_channel_id", C.c_char_p), ("matrix_term_count", U64), ("matrix_block_count", U64),
        ("matrix_encode_pack_id", C.c_char_p), ("matrix_bus_count", U64)]


class MatrixEncoding(C.Structure):
    _fields_ = [("channel_id", C.c_char_p), ("decode_term_index", U64),
                ("coefficient_gain", F64), ("block_gain", F64), ("delay_samples", U64),
                ("decode_coefficient_gain", F64), ("start_decode_coefficient_gain", F64),
                ("decode_delay_samples", U64)]


class MatrixTermView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("channel_id", C.c_char_p), ("uid", C.c_char_p), ("transport_id", C.c_char_p),
        ("physical_track_known", U32), ("physical_track", U32), ("chna_row_known", U32), ("chna_row", U32),
        ("transport_track", U32), ("gain", F64), ("delay_samples", U64),
        ("coefficient_gain", F64), ("start_coefficient_gain", F64), ("encoding", MatrixEncoding),
        ("bus_index_known", U32), ("bus_index", U64), ("phase_degrees", F64)]


class MatrixBusView(C.Structure):
    _fields_ = OUT_HEADER + [("channel_id", C.c_char_p), ("matrix_term_count", U64), ("matrix_block_count", U64)]


class MatrixBlockView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("first_term", U64), ("term_count", U64),
        ("begin_sample", I64), ("end_sample", I64), ("interpolation_end_sample", I64),
        ("begin_fraction", FractionStruct), ("end_fraction", FractionStruct),
        ("interpolation_end_fraction", FractionStruct), ("start_gain", F64), ("gain", F64)]


class PathView(C.Structure):
    _fields_ = OUT_HEADER + [("id", C.c_char_p), ("occurrence", U64), ("alternative_value_set", C.c_char_p),
                            ("parameters", ControlRange * len(OBJECT_PARAMETERS))]


class GroupView(C.Structure):
    _fields_ = OUT_HEADER + [("members", C.POINTER(C.c_char_p)), ("member_count", U64), ("selected", C.c_char_p)]


OBJECT_PATH, PACK_PATH = 0, 1


def _text(value: Optional[bytes]) -> Optional[str]:
    return value.decode("utf-8", errors="replace") if value is not None else None


@dataclass(frozen=True)
class AdmProgramme:
    id: str
    name: str
    start: Optional[str]  # As authored.
    end: Optional[str]


@dataclass(frozen=True)
class AdmTransport:
    """One SXML transportTrackFormat declared in the opening frame header."""
    id: str
    name: Optional[str]
    track_count: int
    uid_count: int


@dataclass(frozen=True)
class AdmMatrixEncoding:
    """A raw input's path through an intermediate Encode channel (ABI 1.56).

    decode_term_index identifies the original zero-based term in the Decode
    block. The unprefixed gains and delay belong to the Encode stage.
    """
    channel_id: str
    decode_term_index: int
    coefficient_gain: float
    block_gain: float
    delay_samples: int
    decode_coefficient_gain: float
    start_decode_coefficient_gain: float
    decode_delay_samples: int


@dataclass(frozen=True)
class AdmMatrixTerm:
    """A matrix input and its source track.

    gain includes the block gain at the end of interpolation. ABI 1.55 also
    reports the input delay and the coefficient endpoints before block gain.
    These three fields are None with ABI 1.54. For a flattened Encode/Decode
    path, delay_samples sums both stages and encoding holds their separate
    values. Timed encoders and chains opened with matrix_fir=True use a
    zero-based bus_index into the binding's matrix_buses. A term with
    bus_index describes the Decode stage alone.
    The signed gains include whole half-turns of phase. phase_degrees gives
    the residual FIR angle in [-90, 90] degrees, zero before ABI 1.59.
    """
    channel_id: str
    track_uid: Optional[str]
    physical_track: Optional[int]
    chna_row: Optional[int]
    gain: float
    transport_id: Optional[str] = None
    transport_track: Optional[int] = None
    delay_samples: Optional[int] = None
    coefficient_gain: Optional[float] = None
    start_coefficient_gain: Optional[float] = None
    encoding: Optional[AdmMatrixEncoding] = None
    bus_index: Optional[int] = None
    phase_degrees: float = 0.0


@dataclass(frozen=True)
class AdmMatrixBlock:
    """A timed row using matrix_terms[first_term:first_term + term_count].

    Subtract each fraction from its sample index to get the exact endpoint.
    start_gain and gain apply to the row separately from the input coefficients.
    """
    first_term: int
    term_count: int
    begin_sample: int
    end_sample: int
    interpolation_end_sample: int
    begin_fraction: Fraction
    end_fraction: Fraction
    interpolation_end_fraction: Fraction
    start_gain: float
    gain: float


@dataclass(frozen=True)
class AdmMatrixBus:
    """An intermediate Encode channel with its own term and block indices (ABI 1.57)."""
    channel_id: str
    matrix_terms: Tuple[AdmMatrixTerm, ...]
    matrix_blocks: Tuple[AdmMatrixBlock, ...]


@dataclass(frozen=True)
class AdmControlRange:
    """One enabled parameter on one object path entry (ABI 1.117).

    The value includes the selected alternative and range clipping, before
    composition with ancestors or the block. Infinite bounds are open.
    """
    parameter: str
    value: float | bool
    minimum: float
    maximum: float


@dataclass(frozen=True)
class AdmBinding:
    """One signal's pack slot and source identity. Matrix inputs are listed in matrix_terms."""
    element_id: int
    signal_id: int
    content_id: Optional[str]
    content_occurrence: int
    channel_id: Optional[str]
    track_uid: Optional[str]  # None for a silent slot or an output mixed from source tracks.
    object_path: Tuple[Tuple[str, int], ...]  # (audioObjectID, occurrence of that reference).
    pack_path: Tuple[str, ...]
    pack_instance: int
    slot: int
    physical_track: Optional[int]  # One-based across transports in configuration order.
    chna_row: Optional[int]  # Zero-based.
    # Per object_path entry: the alternativeValueSet active on this path, or None.
    alternative_value_sets: Tuple[Optional[str], ...] = ()
    transport_id: Optional[str] = None
    transport_track: Optional[int] = None  # One-based within this transport.
    matrix_channel_id: Optional[str] = None
    matrix_terms: Tuple[AdmMatrixTerm, ...] = ()
    matrix_blocks: Tuple[AdmMatrixBlock, ...] = ()
    matrix_encode_pack_id: Optional[str] = None
    matrix_buses: Tuple[AdmMatrixBus, ...] = ()
    # One tuple per object_path entry. Older libraries return an empty outer tuple.
    object_controls: Tuple[Tuple[AdmControlRange, ...], ...] = ()


@dataclass(frozen=True)
class AdmComplementaryGroup:
    """Mutually exclusive objects the presentation reaches: the default first."""
    members: Tuple[str, ...]
    selected: str


@dataclass(frozen=True)
class AdmMetadata:
    profile: str
    sample_rate: int
    channels: int
    bits_per_sample: int
    adm_version: Optional[int]  # The declared BS.2076 version, when the AXML gives one.
    source_frames: int
    declared_programme_frames: Optional[int]  # From the programme's start and end.
    readable_frames: int
    programmes: Tuple[AdmProgramme, ...]
    selected_programme: Optional[str]  # None when the reader presents the root objects.
    bindings: Tuple[AdmBinding, ...]
    axml: bytes = field(repr=False)
    sample_format: str = "integer"  # "integer" PCM or IEEE "float"; bits_per_sample is the container word.
    valid_bits_per_sample: int = 0  # Bits carrying signal.
    diffuse: bool = False  # A selected Objects block is diffuse: render with decorrelate=True.
    complementary_groups: Tuple[AdmComplementaryGroup, ...] = ()
    xml_carrier: Optional[str] = None
    xml_compressed: bool = False
    serial_documents: int = 0
    serial_document: int = 0
    transport_id: Optional[str] = None

    @property
    def serial(self) -> bool:
        return self.xml_carrier in ("sxml", "serial")


@dataclass(frozen=True)
class AdmSerialChange:
    id: str
    status: str  # added (authored as "new"), changed, extended or expired.


@dataclass(frozen=True)
class AdmSerialFrameHeader:
    frame_format_id: str
    counter: int
    type: str
    flow_id: Optional[str]
    count_to_full: Optional[int]
    time_reference: str
    start: str
    duration: str
    start_sample: int
    sample_count: int
    changes: Tuple[AdmSerialChange, ...]
    transport_tracks: bool
    chunk: Optional[int]
    chunk_count: int
    count_to_same_chunk: Optional[int]
    chunk_elements: Tuple[str, ...]


@dataclass(frozen=True)
class AdmSerialFrame:
    """One pushed document, including the epoch of the scene frames that follow."""
    header: AdmSerialFrameHeader
    status: str  # presented, resynchronised, waiting or partial.
    epoch: int


def _diagnostic(d: DiagnosticStruct) -> dict:
    known = lambda flag, value: value if flag else None  # noqa: E731
    return {"status": d.status, "status_name": STATUS_NAMES.get(d.status, str(d.status)),
            "stage": STAGES[d.stage] if d.stage < len(STAGES) else str(d.stage),
            "byte": known(d.byte_known, d.byte_offset), "xml_line": known(d.xml_line_known, d.xml_line),
            "xml_column": known(d.xml_column_known, d.xml_column), "chna_row": known(d.chna_row_known, d.chna_row),
            "message": d.message.decode("utf-8", errors="replace")}


class _Source:
    """The reader's bytes: a file the reader opened, a caller's file, or a buffer."""

    def __init__(self, source):
        self.owned = None
        self.buffer = None
        self.error: Optional[BaseException] = None
        if isinstance(source, (str, os.PathLike)):
            self.file = self.owned = open(Path(source), "rb")
        elif isinstance(source, (bytes, bytearray, memoryview)):
            view = memoryview(source).cast("B")
            # c_char_p pins the bytes while read_at copies explicit lengths,
            # including embedded zeros. Mutable buffers still need a snapshot.
            self.buffer = C.c_char_p(source if isinstance(source, bytes) else bytes(view))
            self.address = C.cast(self.buffer, P).value
            self.size = len(view)
            return
        elif hasattr(source, "seek") and hasattr(source, "read"):
            self.file = source
        else:
            raise TypeError("source must be a path, a bytes-like object or a seekable binary file")
        try:
            self.size = self.file.seek(0, os.SEEK_END)
        except Exception:
            self.close()
            raise

    def input(self) -> Input:
        given = sized(Input)
        given.read_at = READ_AT(self.read_at)
        given.byte_count = self.size
        return given

    def read_at(self, _context, offset: int, destination: int, size: int) -> int:
        try:
            if offset > self.size or size > self.size - offset:
                return IO_ERROR
            if self.buffer is not None:
                C.memmove(destination, self.address + offset, size)
                return OK
            self.file.seek(offset)
            data = self.file.read(size)
            if data is None or len(data) != size:
                return IO_ERROR
            C.memmove(destination, data, size)
            return OK
        except BaseException as error:  # A callback must not unwind through libooa.
            self.error = error
            return IO_ERROR

    def close(self) -> None:
        self.buffer = None
        if self.owned is not None:
            owned, self.owned = self.owned, None
            owned.close()


def adm_transports(library, source) -> Tuple[AdmTransport, ...]:
    """Copy the first SXML header's mappings without opening a programme."""
    if not library.can_read_adm_transports():
        raise CapabilityError("adm_transports")
    result = []
    callback_error = None

    @TRANSPORT_CALLBACK
    def collect(_context, identifier, name, track_count, uid_count):
        nonlocal callback_error
        try:
            result.append(AdmTransport(_text(identifier), _text(name), track_count, uid_count))
            return OK
        except BaseException as error:
            callback_error = error
            return INVALID_STATE

    with closing(_Source(source)) as src:
        given, diagnostic = src.input(), sized(DiagnosticStruct)
        status = library.call("adm_file_transports", C.byref(given), None, collect, None, C.byref(diagnostic))
        if callback_error is not None:
            raise callback_error
        if status != OK:
            raise Error("adm_file_transports", status, _diagnostic(diagnostic)) from src.error
    return tuple(result)


def _identifier(name: str, value: str) -> bytes:
    if not isinstance(value, str):
        raise TypeError(f"{name} must be a string")
    if "\0" in value:
        raise ValueError(f"{name} contains a null character")
    return value.encode("utf-8")


def _matrix_controls(library, config, variables, *, matrix_fir=False):
    if matrix_fir:
        if isinstance(config, SerialConfig):
            if not library.can_read_adm_serial_fir():
                raise CapabilityError("adm_serial_fir")
            config.required_flags |= SERIAL_FIR
        else:
            if not library.can_read_adm_matrix_fir():
                raise CapabilityError("adm_matrix_fir")
            config.required_flags |= MATRIX_FIR
    elif variables is not None and not library.can_read_adm_matrix_controls():
        raise CapabilityError("adm_matrix_controls")
    if variables is None:
        return
    if not isinstance(variables, Mapping):
        raise TypeError("matrix_variables must be a mapping keyed by variable name")
    config.required_flags |= MATRIX_CONTROLS
    entries = []
    for name, value in variables.items():
        key = _identifier("matrix variable name", name)
        if not key or key.startswith((b"+", b"-")):
            raise ValueError("matrix variable names must be nonempty and cannot start with '+' or '-'")
        if not isinstance(value, str):
            if isinstance(value, bool) or not isinstance(value, Real):
                raise TypeError("matrix variable values must be real numbers or decimal strings")
            if not -sys.float_info.max <= value <= sys.float_info.max:
                raise ValueError("matrix variable values must be finite")
            value = str(int(value)) if isinstance(value, int) else repr(float(value))
        # libooa parses decimal delays exactly, including half-sample ties.
        entries.append(MatrixVariable(key, _identifier("matrix variable value", value)))
    if entries:
        config.matrix_variable_count = unsigned("matrix_variable_count", len(entries), 32)
        config.matrix_variables = (MatrixVariable * len(entries))(*entries)


def _object_control_array(library, controls):
    if not library.can_read_adm_object_controls():
        raise CapabilityError("adm_object_controls")
    if not isinstance(controls, Mapping):
        raise TypeError("object_controls must be a mapping keyed by audioObjectID")
    entries = []
    for identifier, values in controls.items():
        key = _identifier("audioObjectID", identifier)
        if not isinstance(values, Mapping):
            raise TypeError(f"{identifier} controls must be a mapping keyed by parameter")
        if not values:
            raise ValueError(f"{identifier} requires at least one control")
        for name, value in values.items():
            if name not in OBJECT_PARAMETERS:
                raise ValueError(f"unknown ADM object parameter {name!r}")
            if name == "mute":
                if not isinstance(value, bool):
                    raise TypeError("mute must be a boolean")
            else:
                if isinstance(value, bool) or not isinstance(value, Real):
                    raise TypeError(f"{name} must be a real number")
                if not -sys.float_info.max <= value <= sys.float_info.max:
                    raise ValueError(f"{name} must be finite")
                if name == "gain" and value < 0:
                    raise ValueError("gain must be nonnegative")
            entries.append(ObjectControl(key, OBJECT_PARAMETERS.index(name), float(value)))
    count = unsigned("object_control_count", len(entries), 32)
    return (ObjectControl * count)(*entries)


def _object_controls(library, config, controls):
    if controls is None:
        return
    entries = _object_control_array(library, controls)
    config.required_flags |= ADM_OBJECT_CONTROLS
    config.object_controls = entries or None
    config.object_control_count = len(entries)


def _transport_map(mapping):
    if not isinstance(mapping, Mapping):
        raise TypeError("expected a mapping keyed by transport ID")
    if not 2 <= len(mapping) <= 65535:
        raise ValueError("expected 2 to 65535 transports")
    inputs = {}
    for identifier, value in mapping.items():
        # Match S-ADM's case-insensitive IDs and surrounding XML whitespace.
        key = _identifier("transport_id", identifier).strip(b" \t\r\n").upper()
        if not key or key in inputs:
            raise ValueError("transport IDs must be nonempty and unique")
        inputs[key] = value
    return inputs


def _copy_scene(frame: Optional[NativeFrame]) -> Optional[SceneFrame]:
    if frame is None:
        return None
    with frame:
        return frame.copy()


class AdmReader:
    """One ADM programme read through the C reader. Use as a context manager or call close().

    read() returns the next SceneFrame or None at the end of the readable
    programme; seek() moves to a sample and starts a new epoch. metadata holds
    the programmes, lengths, TrackUIDs, CHNA rows and object paths.
    With both static and serial ADM, the default is the static presentation.
    Set xml_carrier to "axml", "bxml" or "sxml" to require that chunk (ABI 1.51).
    Set transport_id to select an SXML mapping from Library.adm_transports() (ABI 1.52).
    With ABI 1.58, matrix_variables={} enables phase in multiples of 180 degrees.
    Map case-sensitive names to linear gains, degrees or milliseconds for gainVar,
    phaseVar or delayVar. Decimal strings preserve exact delays.
    With ABI 1.59, matrix_fir=True enables these controls and approximates
    residual phase shifts with a centred Hilbert FIR. Positive angles advance
    a cosine. The reader looks ahead while preserving timestamps and length.
    Constant phases work with matrix_variables=None or {} in this mode.
    With ABI 1.117, object_controls maps audioObjectIDs to parameter values.
    Use nonnegative linear gain, boolean mute, or position offsets (azimuth
    and elevation in degrees, distance, or Cartesian x, y, z).
    """

    def __init__(self, library, source, *, programme: Optional[str] = None, epoch: int = 0,
                 complementary_objects: Tuple[str, ...] = (), xml_carrier: Optional[str] = None,
                 transport_id: Optional[str] = None, matrix_variables: Mapping[str, float | str] | None = None,
                 matrix_fir: bool = False, object_controls: Mapping[str, Mapping[str, float | bool]] | None = None,
                 _multi: bool = False):
        if _multi:
            if not library.can_read_adm_multi_transport():
                raise CapabilityError("adm_multi_transport")
        elif transport_id is None:
            library.require("adm_read")
        elif not library.can_read_adm_transports():
            raise CapabilityError("adm_transports")
        self.library = library
        self.epoch = unsigned("epoch", epoch, 64)
        if isinstance(complementary_objects, str):
            raise TypeError("complementary_objects must be audioObjectID strings")
        chosen = tuple(_identifier("audioObjectID", o) for o in complementary_objects)
        config = sized(Config)
        if xml_carrier is not None:
            if not isinstance(xml_carrier, str):
                raise TypeError("xml_carrier must be a string")
            if xml_carrier not in XML_CARRIER_FLAGS:
                raise ValueError("xml_carrier must be axml, bxml or sxml")
            if library.abi < (1, 51):
                raise CapabilityError("adm_xml_carrier_selection")
            config.required_flags = XML_CARRIER_FLAGS[xml_carrier]
        if transport_id is not None:
            config.transport_id = _identifier("transport_id", transport_id)
            if not transport_id.strip():
                raise ValueError("transport_id must be nonempty")
            if xml_carrier not in (None, "sxml"):
                raise ValueError("transport_id requires SXML")
            config.required_flags |= SELECT_TRANSPORT
        if programme is not None:
            config.programme_id = _identifier("programme", programme)
        config.epoch = self.epoch
        if chosen:
            library._entry("adm_complementary_group")
            config.complementary_object_count = len(chosen)
            config.complementary_objects = (C.c_char_p * len(chosen))(*chosen)
        _matrix_controls(library, config, matrix_variables, matrix_fir=matrix_fir)
        _object_controls(library, config, object_controls)
        self._handle = P()
        self._sources = []
        try:
            # Keep each read_at callback alive until the native reader is destroyed.
            if _multi:
                sources = _transport_map(source)
                self._input = (FileTransport * len(sources))()
                for i, (identifier, item) in enumerate(sources.items()):
                    src = _Source(item)
                    self._sources.append(src)
                    self._input[i] = FileTransport(identifier, src.input())
                operation, args = "adm_reader_open_multi", (self._input, len(sources))
            else:
                self._sources.append(_Source(source))
                self._input = self._sources[0].input()
                operation, args = "adm_reader_open", (C.byref(self._input),)
            diagnostic = sized(DiagnosticStruct)
            status = library.call(operation, *args, C.byref(config), C.byref(self._handle), C.byref(diagnostic))
            if status != OK:
                self._fail(operation, status, diagnostic)
            self.metadata = _reader_metadata(library, self._handle, "adm_reader_metadata")
        except BaseException:
            self.close()
            raise

    @property
    def current_metadata(self) -> AdmMetadata:
        """Snapshot for the most recent read or seek, initially the opening snapshot."""
        if self.metadata.serial:
            return _reader_metadata(self.library, self._live(), "adm_reader_metadata")
        return self.metadata

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def __iter__(self) -> Iterator[SceneFrame]:
        while True:
            frame = self.read()
            if frame is None:
                return
            yield frame

    @property
    def closed(self) -> bool:
        return not self._handle

    def close(self) -> None:
        """Destroys the reader and releases its source. Frames and metadata stay valid."""
        if self._handle:
            handle, self._handle = self._handle, P()
            self.library.call("adm_reader_destroy", handle)
        self._input = None
        for src in self._sources:
            src.close()
        self._sources.clear()

    def _live(self):
        if not self._handle:
            raise ClosedError("ADM reader is closed")
        return self._handle

    def _fail(self, operation: str, status: int, diagnostic: DiagnosticStruct):
        error = next((src.error for src in self._sources if src.error is not None), None)
        for src in self._sources:
            src.error = None
        raise Error(operation, status, _diagnostic(diagnostic)) from error

    def read(self, max_frames: int = 4096) -> Optional[SceneFrame]:
        """The next frame, at most max_frames long, or None at the end of the programme."""
        return _copy_scene(self.read_native(max_frames))

    def read_native(self, max_frames: int = 4096) -> Optional[NativeFrame]:
        """As read(), but hands out the native frame reference for a renderer;
        the caller releases it."""
        max_frames = unsigned("max_frames", max_frames, 32)
        out, diagnostic = P(), sized(DiagnosticStruct)
        frame = NativeFrame(self.library, out)
        status = self.library.call("adm_reader_read", self._live(), max_frames, C.byref(out),
                                   C.addressof(diagnostic))
        if status == END:
            return None
        if status != OK:
            self._fail("adm_reader_read", status, diagnostic)
        return frame

    def seek(self, sample: int, epoch: Optional[int] = None) -> None:
        """Moves to a programme sample (the end is allowed) under a new epoch, by default
        the next one. A failed seek keeps the position and epoch."""
        sample = unsigned("sample", sample, 64)
        epoch = (self.epoch + 1) % (1 << 64) if epoch is None else unsigned("epoch", epoch, 64)
        diagnostic = sized(DiagnosticStruct)
        status = self.library.call("adm_reader_seek", self._live(), sample, epoch, C.addressof(diagnostic))
        if status != OK:
            self._fail("adm_reader_seek", status, diagnostic)
        self.epoch = epoch

    @property
    def position(self) -> int:
        """The next sample read() delivers."""
        value = U64()
        status = self.library.call("adm_reader_position", self._live(), C.byref(value))
        if status != OK:
            raise Error("adm_reader_position", status)
        return value.value


def _reader_metadata(lib, reader, operation: str) -> Optional[AdmMetadata]:
    handle = P()
    status = lib.call(operation, reader, C.byref(handle))
    if status == NOT_FOUND and operation == "adm_serial_metadata":
        return None
    if status != OK:
        raise Error(operation, status)
    return _take_metadata(lib, handle)


def _take_metadata(lib, handle) -> AdmMetadata:
    try:
        return _copy_metadata(lib, handle)
    finally:
        lib.call("adm_metadata_release", handle)


def _matrix_term(term: MatrixTermView) -> AdmMatrixTerm:
    encoding = None
    if _has_field(term, "encoding") and term.encoding.channel_id is not None:
        e = term.encoding
        encoding = AdmMatrixEncoding(_text(e.channel_id), e.decode_term_index, e.coefficient_gain, e.block_gain,
                                     e.delay_samples, e.decode_coefficient_gain, e.start_decode_coefficient_gain,
                                     e.decode_delay_samples)
    return AdmMatrixTerm(
        _text(term.channel_id), _text(term.uid), term.physical_track if term.physical_track_known else None,
        term.chna_row if term.chna_row_known else None, term.gain, _text(term.transport_id), term.transport_track or None,
        term.delay_samples if _has_field(term, "delay_samples") else None,
        term.coefficient_gain if _has_field(term, "coefficient_gain") else None,
        term.start_coefficient_gain if _has_field(term, "start_coefficient_gain") else None, encoding,
        term.bus_index if _has_field(term, "bus_index") and term.bus_index_known else None,
        term.phase_degrees if _has_field(term, "phase_degrees") else 0.0)


def _copy_metadata(lib, handle) -> AdmMetadata:
    def check(operation, status):
        if status != OK:
            raise Error(operation, status)

    def matrix_row(row, binding_index, bus_index=None):
        if bus_index is None:
            term_op, block_op = "adm_matrix_term", "adm_matrix_block"
            indices = (binding_index,)
        else:
            term_op, block_op = "adm_matrix_bus_term", "adm_matrix_bus_block"
            indices = (binding_index, bus_index)
        terms, blocks = [], []
        if _has_field(row, "matrix_term_count"):
            for j in range(row.matrix_term_count):
                term = sized(MatrixTermView)
                check(term_op, lib.call(term_op, handle, *indices, j, C.addressof(term)))
                terms.append(_matrix_term(term))
        if _has_field(row, "matrix_block_count"):
            for j in range(row.matrix_block_count):
                block = sized(MatrixBlockView)
                check(block_op, lib.call(block_op, handle, *indices, j, C.addressof(block)))
                blocks.append(AdmMatrixBlock(
                    block.first_term, block.term_count, block.begin_sample, block.end_sample,
                    block.interpolation_end_sample, _fraction(block.begin_fraction), _fraction(block.end_fraction),
                    _fraction(block.interpolation_end_fraction), block.start_gain, block.gain))
        return tuple(terms), tuple(blocks)

    v = sized(MetadataView)
    check("adm_metadata_info", lib.call("adm_metadata_info", handle, C.addressof(v)))
    programmes = []
    for i in range(v.programme_count):
        p = sized(ProgrammeView)
        check("adm_programme", lib.call("adm_programme", handle, i, C.addressof(p)))
        programmes.append(AdmProgramme(_text(p.id), _text(p.name), _text(p.start), _text(p.end)))
    bindings = []
    for i in range(v.element_count):
        b = sized(BindingView)
        check("adm_binding", lib.call("adm_binding", handle, i, C.addressof(b)))
        objects, packs, alternatives, controls = [], [], [], []
        for j in range(b.object_path_count):
            path = sized(PathView)
            check("adm_binding_path", lib.call("adm_binding_path", handle, i, OBJECT_PATH, j, C.addressof(path)))
            objects.append((_text(path.id), path.occurrence))
            alternatives.append(_text(path.alternative_value_set))
            if _has_field(path, "parameters"):
                controls.append(tuple(
                    AdmControlRange(name, bool(p.value) if name == "mute" else p.value, p.minimum, p.maximum)
                    for name, p in zip(OBJECT_PARAMETERS, path.parameters) if p.enabled))
        for j in range(b.pack_path_count):
            path = sized(PathView)
            check("adm_binding_path", lib.call("adm_binding_path", handle, i, PACK_PATH, j, C.addressof(path)))
            packs.append(_text(path.id))
        terms, blocks = matrix_row(b, i)
        buses = []
        if _has_field(b, "matrix_bus_count"):
            for j in range(b.matrix_bus_count):
                bus = sized(MatrixBusView)
                check("adm_matrix_bus", lib.call("adm_matrix_bus", handle, i, j, C.addressof(bus)))
                buses.append(AdmMatrixBus(_text(bus.channel_id), *matrix_row(bus, i, j)))
        bindings.append(AdmBinding(b.element_id, b.signal_id, _text(b.content_id), b.content_occurrence,
                                   _text(b.channel_id), _text(b.uid), tuple(objects), tuple(packs), b.pack_instance,
                                   b.slot, b.physical_track if b.physical_track_known else None,
                                   b.chna_row if b.chna_row_known else None, tuple(alternatives),
                                   _text(b.transport_id) if _has_field(b, "transport_id") else None,
                                   (b.transport_track or None) if _has_field(b, "transport_track") else None,
                                   _text(b.matrix_channel_id) if _has_field(b, "matrix_channel_id") else None,
                                   terms, blocks,
                                   _text(b.matrix_encode_pack_id) if _has_field(b, "matrix_encode_pack_id") else None,
                                   tuple(buses), tuple(controls)))
    groups = []
    for i in range(v.complementary_group_count):
        g = sized(GroupView)
        check("adm_complementary_group", lib.call("adm_complementary_group", handle, i, C.addressof(g)))
        groups.append(AdmComplementaryGroup(tuple(_text(g.members[n]) for n in range(g.member_count)),
                                            _text(g.selected)))
    axml = C.string_at(v.axml, v.axml_bytes) if v.axml and v.axml_bytes else b""
    return AdmMetadata(_text(v.profile), v.sample_rate, v.channels, v.bits_per_sample,
                       v.explicit_version if v.explicit_version_known else None, v.source_frames,
                       v.declared_programme_frames if v.declared_programme_frames_known else None,
                       v.readable_frames, tuple(programmes), _text(v.selected_programme), tuple(bindings), axml,
                       "float" if v.sample_format == 1 else "integer", v.valid_bits_per_sample or v.bits_per_sample,
                       bool(v.diffuse), tuple(groups),
                       (None, "axml", "bxml", "sxml", "serial")[v.xml_carrier],
                       bool(v.xml_compressed), v.serial_documents, v.serial_document,
                       _text(v.transport_id) if _has_field(v, "transport_id") else None)


class AdmSerialReader:
    """Push one S-ADM frame or chunk, then read the corresponding interleaved PCM.

    Calls on a reader must be serial. Advance by the scene's sample_count
    per channel. A static chunk consumes no PCM. A waiting frame consumes
    the whole interval and yields scenes without elements.
    With transports={id: channels, ...}, use read_multi() or read_multi_native().
    Configuration order defines the global tracks. Blocks may arrive in any order.
    matrix_variables uses the same units and names as AdmReader and applies to all frames.
    object_controls applies only to parameters enabled in each snapshot (ABI 1.117).

    With matrix_fir=True (ABI 1.60), advance by the count returned from write()
    or write_multi(). Pull ready frames after each write. After the last input,
    call finish() and pull until empty. matrix_max_delay_samples bounds the
    coefficient delay at each stage, with zero selecting a quarter of a second.
    """

    def __init__(self, library, *, sample_rate: int, channels: Optional[int] = None, programme: Optional[str] = None,
                 transport_id: Optional[str] = None, epoch: int = 0, transports: Optional[Mapping[str, int]] = None,
                 matrix_variables: Mapping[str, float | str] | None = None, matrix_fir: bool = False,
                 matrix_max_delay_samples: int = 0,
                 object_controls: Mapping[str, Mapping[str, float | bool]] | None = None):
        self.library, self._handle = library, P()
        config = sized(SerialConfig)
        self._transports = {}
        if transports is None:
            if not library.can_read_adm_serial():
                raise CapabilityError("adm_serial_read")
            if channels is None:
                raise TypeError("channels is required for a single transport")
        else:
            if not library.can_read_adm_multi_transport():
                raise CapabilityError("adm_multi_transport")
            if transport_id is not None:
                raise ValueError("transport_id and transports are mutually exclusive")
            self._transports = {key: unsigned("channels", count, 32)
                                for key, count in _transport_map(transports).items()}
            config.required_flags = MULTI_TRANSPORT
            config.transport_count = len(self._transports)
            config.transports = (TransportLayout * config.transport_count)(
                *(TransportLayout(key, count) for key, count in self._transports.items()))
        config.sample_rate = unsigned("sample_rate", sample_rate, 32)
        config.channels = unsigned("channels", channels, 32) if channels is not None else 0
        if programme is not None:
            config.programme_id = _identifier("programme", programme)
        if transport_id is not None:
            config.transport_id = _identifier("transport_id", transport_id)
        config.epoch = unsigned("epoch", epoch, 64)
        config.matrix_max_delay_samples = unsigned("matrix_max_delay_samples", matrix_max_delay_samples, 32)
        if config.matrix_max_delay_samples and not matrix_fir:
            raise ValueError("matrix_max_delay_samples requires matrix_fir=True")
        _matrix_controls(library, config, matrix_variables, matrix_fir=matrix_fir)
        _object_controls(library, config, object_controls)
        diagnostic = sized(DiagnosticStruct)
        status = library.call("adm_serial_create", C.byref(config), C.byref(self._handle), C.byref(diagnostic))
        if status != OK:
            raise Error("adm_serial_create", status, _diagnostic(diagnostic))
        self._sample_rate = config.sample_rate
        self._channels = config.channels or sum(self._transports.values())
        # Match frame_capacity() for the default AdmReaderLimits::max_pcm_bytes_per_read.
        self._copy_capacity = (1024 * 1024) // (2 * (self._channels + 1) * C.sizeof(C.c_float))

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
        if self._handle:
            handle, self._handle = self._handle, P()
            self.library.call("adm_serial_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("S-ADM reader is closed")
        return self._handle

    def _call(self, operation, *args):
        status = self.library.call(operation, self._live(), *args)
        if status != OK:
            raise Error(operation, status)

    def set_object_controls(self, object_controls: Mapping[str, Mapping[str, float | bool]]) -> None:
        """Replace controls for future S-ADM snapshots. Pass {} to restore authored values.

        The current snapshot and any buffered output retain their original settings.
        """
        handle = self._live()
        entries = _object_control_array(self.library, object_controls)
        diagnostic = sized(DiagnosticStruct)
        operation = "adm_serial_set_object_controls"
        status = self.library.call(operation, handle, entries or None, len(entries), C.byref(diagnostic))
        if status != OK:
            raise Error(operation, status, _diagnostic(diagnostic))

    def push(self, xml) -> AdmSerialFrame:
        """Apply a complete frame or chunk as text or bytes and copy the borrowed header."""
        handle = self._live()
        if isinstance(xml, str):
            xml = xml.encode("utf-8")
        elif not isinstance(xml, bytes):
            xml = memoryview(xml).tobytes()
        view, diagnostic = sized(SerialView), sized(DiagnosticStruct)
        status = self.library.call("adm_serial_push", handle, xml, len(xml), C.byref(view), C.byref(diagnostic))
        if status != OK:
            raise Error("adm_serial_push", status, _diagnostic(diagnostic))

        changes, elements = [], []
        for i in range(view.change_count):
            identifier, change = C.c_char_p(), U32()
            self._call("adm_serial_change", i, C.byref(identifier), C.byref(change))
            changes.append(AdmSerialChange(_text(identifier.value), SERIAL_CHANGES[change.value]))
        for i in range(view.chunk_element_count):
            name = C.c_char_p()
            self._call("adm_serial_chunk_element", i, C.byref(name))
            elements.append(_text(name.value))
        header = AdmSerialFrameHeader(
            _text(view.frame_format_id), view.counter, SERIAL_TYPES[view.type],
            _text(view.flow_id), view.count_to_full if view.count_to_full_known else None,
            SERIAL_REFERENCES[view.time_reference], _text(view.start), _text(view.duration), view.start_sample,
            view.sample_count, tuple(changes), bool(view.transport_tracks), view.chunk or None, view.chunk_count,
            view.count_to_same_chunk if view.count_to_same_chunk_known else None, tuple(elements))
        return AdmSerialFrame(header, SERIAL_STATUSES[view.status], view.epoch)

    def read(self, interleaved) -> Optional[SceneFrame]:
        """Copy the next scene from a float32 buffer, or return None at the end of the interval."""
        return _copy_scene(self.read_native(interleaved))

    def _pcm(self, interleaved, channels, limit=None):
        pcm = memoryview(interleaved)
        if (pcm.ndim != 1 or not pcm.c_contiguous or pcm.format not in NATIVE_FLOAT_FORMATS
                or pcm.itemsize != C.sizeof(C.c_float)):
            raise TypeError("interleaved must be a contiguous one-dimensional float32 buffer")
        frames, extra = divmod(len(pcm), channels)
        if extra:
            raise ValueError("interleaved must contain whole sample frames")
        frames = unsigned("max_frames", frames, 32) if limit is None else min(frames, limit)
        # The ctypes array pins a writable buffer for the call. Copy at most
        # one read of the current interval for read-only or unaligned input.
        if frames and not pcm.readonly and C.addressof(C.c_char.from_buffer(pcm)) % C.alignment(C.c_float) == 0:
            return (C.c_float * (frames * channels)).from_buffer(pcm), frames
        frames = min(frames, self.remaining, self._copy_capacity)
        return (C.c_float * (frames * channels)).from_buffer_copy(pcm), frames

    def _read(self, operation, handle, *args) -> Optional[NativeFrame]:
        out, diagnostic = P(), sized(DiagnosticStruct)
        frame = NativeFrame(self.library, out)
        status = self.library.call(operation, handle, *args, C.byref(out), C.byref(diagnostic))
        if status == END:
            return None
        if status != OK:
            raise Error(operation, status, _diagnostic(diagnostic))
        return frame

    def read_native(self, interleaved) -> Optional[NativeFrame]:
        """As read(), retaining a native scene frame for the caller to release."""
        handle = self._live()
        if self._transports:
            raise ValueError("use read_multi() with multiple transports")
        samples, frames = self._pcm(interleaved, self._channels)
        return self._read("adm_serial_read", handle, samples, frames)

    def read_multi(self, blocks: Mapping[str, object], *, start_sample: int, epoch: int,
                   max_frames: int = 4096) -> Optional[SceneFrame]:
        """Copy a scene from synchronised interleaved float32 blocks keyed by transport ID.

        Use the pushed header's start_sample and returned epoch. Advance each block
        and start_sample by the returned sample_count. The shortest block, scene
        boundaries and max_frames limit each read. Returns None when drained.
        """
        return _copy_scene(self.read_multi_native(blocks, start_sample=start_sample, epoch=epoch, max_frames=max_frames))

    def read_multi_native(self, blocks: Mapping[str, object], *, start_sample: int, epoch: int,
                          max_frames: int = 4096) -> Optional[NativeFrame]:
        """As read_multi(), retaining a native scene frame for the caller to release."""
        handle = self._live()
        inputs, max_frames = self._multi_pcm(blocks, start_sample, epoch, max_frames)
        return self._read("adm_serial_read_multi", handle, inputs, len(inputs), max_frames)

    def _multi_pcm(self, blocks, start_sample, epoch, max_frames):
        if not self._transports:
            raise ValueError("multiple inputs require a reader configured with transports")
        buffers = _transport_map(blocks)
        if buffers.keys() != self._transports.keys():
            raise ValueError("blocks must match the configured transport IDs")
        start_sample = signed("start_sample", start_sample, 64)
        epoch = unsigned("epoch", epoch, 64)
        max_frames = unsigned("max_frames", max_frames, 32)
        inputs = (TransportPcm * len(self._transports))()
        for i, (key, buffer) in enumerate(buffers.items()):
            channels = self._transports[key]
            pcm, count = self._pcm(buffer, channels, max_frames)
            inputs[i] = TransportPcm(key, pcm, start_sample, epoch, self._sample_rate, channels, count)
        return inputs, max_frames

    def _write(self, operation, handle, *args) -> int:
        consumed, diagnostic = U32(), sized(DiagnosticStruct)
        status = self.library.call(operation, handle, *args, C.byref(consumed), C.byref(diagnostic))
        if status not in (OK, NEED_OUTPUT, END):
            raise Error(operation, status, _diagnostic(diagnostic))
        return consumed.value

    def write(self, interleaved) -> int:
        """Buffer float32 PCM for matrix_fir. Returns the accepted sample count per track.

        If zero while remaining is positive, pull output before retrying the same input.
        """
        handle = self._live()
        if self._transports:
            raise ValueError("use write_multi() with multiple transports")
        samples, frames = self._pcm(interleaved, self._channels)
        return self._write("adm_serial_write", handle, samples, frames)

    def write_multi(self, blocks: Mapping[str, object], *, start_sample: int, epoch: int,
                    max_frames: int = 4096) -> int:
        """As write(), accepting synchronised blocks keyed by transport ID.

        Start at the pushed header's start_sample and returned epoch. Advance
        each block and start_sample by the returned count before the next call.
        """
        handle = self._live()
        inputs, max_frames = self._multi_pcm(blocks, start_sample, epoch, max_frames)
        return self._write("adm_serial_write_multi", handle, inputs, len(inputs), max_frames)

    def pull(self, max_frames: int = 4096) -> tuple[SceneFrame, AdmMetadata | None] | None:
        """Copy a buffered scene and its metadata. Waiting scenes have no metadata.

        None means more input is needed, or the stream is drained after finish().
        """
        result = self.pull_native(max_frames)
        if result is None:
            return None
        frame, metadata = result
        with frame:
            return frame.copy(), metadata

    def pull_native(self, max_frames: int = 4096) -> tuple[NativeFrame, AdmMetadata | None] | None:
        """As pull(), retaining a native scene frame for the caller to release."""
        handle = self._live()
        max_frames = unsigned("max_frames", max_frames, 32)
        out, metadata, diagnostic = P(), P(), sized(DiagnosticStruct)
        frame = NativeFrame(self.library, out)
        status = self.library.call("adm_serial_pull", handle, max_frames, C.byref(out), C.byref(metadata),
                                   C.byref(diagnostic))
        if status in (NEED_INPUT, END):
            return None
        if status != OK:
            raise Error("adm_serial_pull", status, _diagnostic(diagnostic))
        try:
            return frame, _take_metadata(self.library, metadata) if metadata else None
        except BaseException:
            frame.release()
            raise

    def finish(self) -> None:
        """End buffered input after the last interval. Pull until empty, then reset() to reuse."""
        diagnostic = sized(DiagnosticStruct)
        status = self.library.call("adm_serial_finish", self._live(), C.byref(diagnostic))
        if status != OK:
            raise Error("adm_serial_finish", status, _diagnostic(diagnostic))

    @property
    def remaining(self) -> int:
        """Input samples still required per track for this interval."""
        value = U32()
        self._call("adm_serial_remaining", C.byref(value))
        return value.value

    @property
    def metadata(self) -> Optional[AdmMetadata]:
        """Latest input snapshot, or None until synchronised. pull() supplies the output snapshot."""
        return _reader_metadata(self.library, self._live(), "adm_serial_metadata")

    def reset(self) -> None:
        """Discard the current interval, buffered input and output, metadata and kept chunks."""
        self._call("adm_serial_reset")
