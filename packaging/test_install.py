# SPDX-License-Identifier: Apache-2.0
"""Verify a Homebrew keg or a Debian installation from a separate CMake build."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
TESTS = HERE.parent / "tests"


def check_playback(library, tool, source, work):
    sys.path.insert(0, str(TESTS))
    from cli_tests import matroska, mp4_tracks
    from python_wrapper_tests import wav_planes
    from truehd_containers import access_units, mp4
    from truehd_render import timeline

    def render(path):
        output = work / (path.name + ".wav")
        subprocess.run([tool, "render", path, "--target", "7.1.4", "-o", output], check=True)
        return wav_planes(output)

    raw = render(source)
    if len(raw) != 12 or any(len(plane) != 2688 for plane in raw) or not any(map(any, raw)):
        raise SystemExit("Invalid 7.1.4 output for the authored room signal")
    check_cursor(library, source, raw)

    # Both edits remove the first 4 ms of the 1536 coded samples after the 577-sample JOC delay.
    frame = source.read_bytes()
    delay, skip, samples = 577, 192, 1536
    expected = [plane[delay + skip:delay + samples] for plane in raw]
    movie, audio = work / "room.mp4", work / "room.mka"
    movie.write_bytes(mp4_tracks([([frame], skip, samples - skip, 90_000)]))
    audio.write_bytes(matroska([(0, frame, -4_000_000)]))
    for path in (movie, audio):
        track, = library.probe(path).streams
        if track.codec != "eac3" or track.sample_rate != 48000 or render(path) != expected:
            raise SystemExit(f"Unexpected E-AC-3 track or edited PCM in {path.name}")
    check_cursor(library, audio, expected)

    # MP4 cursor playback uses TrueHD. Three access units share each packet.
    raw_track, movie = work / "objects.thd", work / "objects.mp4"
    stream = timeline()
    raw_track.write_bytes(stream)
    movie.write_bytes(mp4((access_units(stream), 90_000, 72, 264), group=3))
    expected = [plane[72:336] for plane in render(raw_track)]
    if not any(map(any, expected)) or render(movie) != expected:
        raise SystemExit("TrueHD MP4 output differs from the edited raw signal")
    check_cursor(library, movie, expected)


def check_cursor(library, source, expected):
    with library.open(source, layout="7.1.4") as audio:
        for start in (0, len(expected[0]) // 2):
            if start:
                audio.seek(sample=start)
            pos = start
            while block := audio.read(509):
                end = pos + block.sample_count
                if (block.start_sample != pos or end <= pos or len(block.planes) != len(expected)
                        or any(got != ref[pos:end] for got, ref in zip(block.planes, expected))):
                    raise SystemExit(f"{source.name} cursor differs from expected PCM at sample {pos}")
                pos = end
            if pos != len(expected[0]):
                raise SystemExit(f"Unexpected end of file at sample {pos}")


def check_native_tables(data, receipts):
    etsi = HERE.parent / "third_party/etsi"
    aht = json.loads((etsi / "eac3-aht-pinned.json").read_bytes())
    dts = json.loads((etsi / "dts-pinned.json").read_bytes())
    core = receipts["dts-core"]
    if (receipts["EAC3"] != "native" or "FFmpeg" in receipts or receipts["eac3-aht"] != aht
            or any(core[key] != dts[key] for key in ("standard", "source_url", "notice", "pdf_sha256", "vq"))
            or core["output_sha256"] != {"ooa_dts_tables.hpp": dts["header_sha256"],
                                         "ooa_dts_lbr.hpp": dts["lbr_header_sha256"],
                                         "ooa_dts_vq.hpp": dts["vq"]["header_sha256"]}):
        raise SystemExit("Native AHT and DTS table receipts differ from the Full SDK inputs")
    if (data / "licenses/etsi/NOTICE.md").read_bytes() != (etsi / "NOTICE.md").read_bytes():
        raise SystemExit("Installed ETSI notices differ from the SDK sources")


def check_native_dts(library, tool, work):
    from measure_dts_vq import high_band, pulse

    # Exercise both measured codebooks with a predictor and a high-band index.
    source = work / "vectors.dts"
    raw = pulse(0, 7, 0) + high_band(10) + pulse(0)
    source.write_bytes(raw)
    output = work / "vectors.f32le"
    result = json.loads(subprocess.check_output([tool, "streams", "decode", "dts", source, output]))
    pcm = bytearray()
    with library.dts_reader(presentation="native_auto_v1") as reader:
        for frame in reader.decode([raw]):
            with frame:
                mono, = frame.copy().planes
                pcm.extend(struct.pack(f"<{len(mono)}f", *mono))
    if (result["channels"] != 1 or result["sample_rate"] != 48000 or result["frames"] != 3072
            or len(pcm) != 3072 * 4 or not any(pcm) or pcm != output.read_bytes()):
        raise SystemExit("Default CLI and native Python DTS decoders disagree on the authored vectors")


def check_pkg_config(prefix, libdir, work, version):
    env = dict(os.environ, PKG_CONFIG_LIBDIR=str(libdir / "pkgconfig"), PKG_CONFIG_PATH="")

    def query(*args):
        return subprocess.check_output(["pkg-config", *args], env=env, text=True).strip()

    room = TESTS / "c_api_room.ec3"
    for module, source, args in (("libooa-io", "io_host.c", (room, "1")),
                                 ("libooa-transport", "transport_host_tests.c", (TESTS / "c_api_mono.ac3", room))):
        location, = shlex.split(query("--variable=prefix", module))
        if not Path(location).samefile(prefix):
            raise SystemExit(f"{module} points outside the installed SDK")
        flags = shlex.split(query("--cflags", "--libs", module))
        exe = work / module
        subprocess.run(["cc", "-std=c11", TESTS / source, *flags, f"-Wl,-rpath,{libdir}", "-o", exe], check=True)
        subprocess.run([exe, *args], check=True)
    if query("--modversion", "libooa") != version:
        raise SystemExit("pkg-config selects a different SDK version")


def check_install(prefix, work):
    sys.path.insert(0, str(HERE.parent / "tools"))
    from build_sdk import CONFIG_FEATURES
    from sdk_package import header_abi

    bin_dir = prefix / "bin"
    data = prefix / "share/OpenObjectAudio"
    subprocess.run(["cmake", "-S", HERE / "consumer", "-B", work, f"-Dprefix={prefix}",
                    "-DCMAKE_BUILD_TYPE=Release"], check=True)
    subprocess.run(["cmake", "--build", work, "--target", "ooa_c_capabilities", "transport", "file_io"], check=True)
    caps = json.loads(subprocess.check_output([work / "examples/ooa_c_capabilities"]))
    loaded = Path(caps["library_path"]).resolve()
    receipts = json.loads((data / "licenses/manifest.json").read_text())
    check_native_tables(data, receipts)
    manifest = receipts["OpenObjectAudio"]
    io = receipts["OpenObjectAudioIO"]
    if io.get("backend") != "native" or "FFmpeg" in io:
        raise SystemExit("Expected the native file I/O runtime")
    if hashlib.sha256((loaded.parent / io["file"]).read_bytes()).hexdigest() != io["sha256"]:
        raise SystemExit("File I/O library differs from the installed manifest")
    if not loaded.is_relative_to(prefix) or hashlib.sha256(loaded.read_bytes()).hexdigest() != manifest["sha256"]:
        raise SystemExit(f"Loaded library disagrees with the installed manifest: {loaded}")

    # Debian registers the module with the system interpreter. Homebrew ships SDK sources.
    if sys.platform == "darwin":
        sys.path.insert(0, str(data / "python"))
    import ooa
    if not Path(ooa.__file__).samefile(data / "python/ooa/__init__.py"):
        raise SystemExit(f"Unexpected Python module: {ooa.__file__}")
    library = ooa.Library.from_prefix(prefix)
    if not library.path.samefile(loaded):
        raise SystemExit(f"Python and CMake loaded different libraries: {library.path}, {loaded}")
    version = (HERE.parent / "VERSION").read_text().strip()
    io_abi = header_abi(prefix / "include/ooa/io.h", "OOA_IO")
    if (library.version != version or library.version != manifest["version"] or library.version != caps["library_version"]
            or list(library.abi) != caps["library_abi"] or caps["library_abi"] != caps["header_abi"]
            or library.capabilities() != caps["features"]
            or {k for k, v in caps["features"].items() if v} != set(CONFIG_FEATURES["full"])
            or library.io_abi != (io_abi["major"], io_abi["minor"])):
        raise SystemExit(f"Unexpected Full capability report: {caps}")

    tool = bin_dir / "ooa"
    reported = json.loads(subprocess.check_output([tool, "capabilities", "--library-path"]))
    if (subprocess.check_output([tool, "--version"], text=True).strip() != f"OpenObjectAudio {version}"
            or reported["library_version"] != version or reported["features"] != caps["features"]
            or not Path(reported["library_path"]).samefile(loaded)):
        raise SystemExit("The ooa command and installed C host loaded different capabilities or runtimes")
    native = library.capability_report()
    for key in ("dts_native_auto", "dts_native_auto_clone", "dts_native_vq", "dts_native_hra", "dts_native_express"):
        if not (native[key] and reported[key]):
            raise SystemExit(f"Missing native DTS capability: {key}")
    if not (caps["dts_native_auto"] and caps["dts_native_auto_clone"]):
        raise SystemExit("C host could not query native automatic DTS decoding and cloning")
    check_pkg_config(prefix, loaded.parent, work, version)
    check_native_dts(library, tool, work)
    source = TESTS / "c_api_room.ec3"
    subprocess.run([work / "file_io", source, "1"], check=True)
    check_playback(library, tool, source, work)
    subprocess.run([work / "transport", TESTS / "c_api_mono.ac3", source], check=True)
    subprocess.run([sys.executable, "-B", TESTS / "truehd_probe.py", tool, "--via-ooa"], check=True)
    carrier = work / "capture.iec"
    packed = json.loads(subprocess.check_output([tool, "pack", "eac3", source, carrier]))
    report = json.loads(subprocess.check_output([tool, "hdmi", "--inspect", carrier]))
    if (report["input"]["source_rate_hz"] != 48000 or report["input"]["source_channels"] != 5
            or report["input"]["periods"] != packed["bursts"] or packed["bytes"] != carrier.stat().st_size):
        raise SystemExit(f"Unexpected E-AC-3 carrier: {packed} / {report}")
    print(f"Verified {loaded} ({manifest['sha256']}) and {packed['bursts']} E-AC-3 bursts")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    with tempfile.TemporaryDirectory() as directory:
        check_install(parser.parse_args().prefix.resolve(), Path(directory))
