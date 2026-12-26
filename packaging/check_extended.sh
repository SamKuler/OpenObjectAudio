#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Full with local-only tables. Build and test only, with a temporary installation.
set -euo pipefail
work=${1:?Specify a temporary directory outside the source tree}
mkdir -p "$work"
work=$(cd "$work" && pwd)
cache=${2:-$work/cache}
python=${PYTHON:-python3}
jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-2}
materials="$work/materials"
profile=(--config full --with-ac4-ajoc --with-dts-ace)
fetch=(bash packaging/fetch_materials.sh "$materials")

"${fetch[@]}" "${profile[@]}"
fdp=$("${fetch[@]}" --source-pin third_party/mpegh-fdp/pinned.json)
nodes=$("${fetch[@]}" --source-pin third_party/mpegh-hoa/pinned.json)
huffman=$("${fetch[@]}" --source-pin third_party/mpegh-hoa/huffman.json)
codebook=$("${fetch[@]}" --source-pin third_party/mpegh-hoa/codebook.json)

# prepare clears local MPEG-H tables, so supply them after the initial cache.
"$python" -B tools/build_sdk.py prepare "${profile[@]}" --materials "$materials" \
  --cache "$cache" --output "$work/full.cmake" --jobs "$jobs"
build="$work/build"
cmake -S . -B "$build" -C "$work/full.cmake" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib \
  -DOOA_MPEGH_FDP="$fdp" -DOOA_MPEGH_HOA_NODES="$nodes" \
  -DOOA_MPEGH_HOA_HUFFMAN="$huffman" -DOOA_MPEGH_HOA_CODEBOOK="$codebook"
cmake --build "$build" --parallel "$jobs" --target ooa_cli ooa_streams ooa_shared ooa_io \
  ooa_adm_shared ooa_iamf_shared ooa_dts_ace_host_tests ooa_dts_host_fixture ooa_io_render_host \
  ooa_cli_fixture ooa_adm_c_api_fixture

# Require an actual pass for each case. A single CTest regex can lose a test silently.
check_cases() {
  local tree=$1 pattern
  shift
  pattern=$(IFS='|'; echo "$*")
  ctest --test-dir "$tree" --output-on-failure --no-tests=error -j "$jobs" \
    -R "^ooa[.]($pattern)$" --output-junit "$tree/extended.xml"
  "$python" -B - "$tree/extended.xml" "$@" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, "tools")
from build_sdk import record_ctest_results
cases = [{"name": "ooa." + name} for name in sys.argv[2:]]
record_ctest_results(Path(sys.argv[1]), cases)
for case in cases:
    if case.get("skipped"):
        print(f"{case['name']}: {case['skipped']} unittest skips")
required = {"ooa.io_render", "ooa.installed_io_render", "ooa.installed_python", "ooa.installed_mpegh_prediction",
            "ooa.installed_mpegh_vectors", "ooa.installed_mpegh_codebook"}
missing = [case["name"] for case in cases if case.get("result") != "passed" or
           ((case["name"] in required or case["name"].startswith("ooa.installed_ac4_")) and case.get("skipped"))]
if missing:
    sys.exit("Missing or skipped tests: " + ", ".join(missing))
PY
}

check_cases "$build" ac4_asf_tables ac4_ajoc_tables ac4_surround_cli ac4_objects_cli \
  ac4_direct_qmf_cli ac4_direct_substreams_mp4_qmf \
  ac4_ajoc_objects_cli ac4_ajoc_wet_cli ac4_adaptive_cli ac4_adaptive_core_cli ac4_scene dts_ace dts_ace_mp4 \
  dts_ace_host dts_ace_file_cli mpegh_fdp_python mpegh_hoa_fdp_python mpegh_spatial_prediction \
  mpegh_directions_python mpegh_vectors_python mpegh_codebook_python file_io io_render

install=$(mktemp -d "$work/install-XXXXXXXX")
sdk="$install/extended SDK"
consumer="$install/consumer"
mkdir -p "$install/adm-fixtures"
"$build/ooa_adm_c_api_fixture" "$install/adm-fixtures"
cmake --install "$build" --prefix "$install/staging"
mv "$install/staging" "$sdk"
features=$("$python" -B - <<'PYTHON'
import sys
sys.path.insert(0, "tools")
from build_sdk import AC4_AJOC_EXTENSIONS, AC4_ASF_EXTENSIONS, CONFIG_FEATURES
print(";".join((*CONFIG_FEATURES["full"], "ac4_asf", *AC4_ASF_EXTENSIONS, "ac4_ajoc_objects",
                *AC4_AJOC_EXTENSIONS, "mpegh_fd_fdp", "mpegh_fd_hoa_directions", "mpegh_fd_hoa_huffman",
                "mpegh_fd_hoa_codebook", "mpegh_fd_hoa_spatial_prediction")))
PYTHON
)
ajoc_tables=$(sed -n 's/^OOA_AC4_AJOC_TABLES_DIR:[^=]*=//p' "$build/CMakeCache.txt")
cmake -S tests/installed -B "$consumer" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$sdk" \
  -DOOA_EXPECTED_FEATURES="$features" -DOOA_EXPECT_IO=ON -DOOA_EXPECT_DTS_NATIVE=ON -DOOA_EXPECT_DTS_HRA=ON -DOOA_EXPECT_DTS_LBR=ON \
  -DOOA_MPEGH_HOA_HUFFMAN="$huffman" -DOOA_MPEGH_HOA_CODEBOOK="$codebook" -DOOA_MPEGH_HOA_NODES="$nodes" \
  -DOOA_TEST_FIXTURE="$build/ooa_cli_fixture" -DOOA_EXPECT_ADM_GZIP=ON -DOOA_ADM_FIXTURE_DIR="$install/adm-fixtures" \
  -DOOA_DTS_TEST_FIXTURE="$build/ooa_dts_host_fixture" \
  -DOOA_EXPECT_AC4_ASF=ON -DOOA_EXPECT_AC4_AJOC=ON -DOOA_EXPECT_DTS_ACE=ON -DOOA_EXPECT_MPEGH_FD=ON \
  -DOOA_EXPECT_STREAMS=ON -DOOA_AC4_AJOC_TABLES_DIR="$ajoc_tables"
cmake --build "$consumer" --parallel "$jobs"
check_cases "$consumer" installed_ac4 installed_ac4_ajoc installed_ac4_python installed_ac4_objects \
  installed_ac4_embedded installed_ac4_grouped_channels installed_ac4_presentations installed_ac4_presentation_hfr \
  installed_ac4_hfr installed_ac4_hfr_ajoc installed_ac4_group_timing installed_ac4_precision \
  installed_ac4_surround installed_dts_ace installed_dts_express installed_mpegh installed_mpegh_python \
  installed_python installed_adm_sxml \
  installed_mpegh_prediction installed_mpegh_vectors installed_mpegh_codebook \
  installed_io installed_file_io installed_io_render installed_ac4_scene installed_ac4_playback \
  installed_ac4_adaptive installed_ac4_adaptive_core

# Compare the installed HOA predictor against the source table.
lib="$sdk/lib/libooa.so"
if [[ $(uname -s) == Darwin ]]; then lib="$sdk/lib/libooa.dylib"; fi
py="$sdk/share/OpenObjectAudio/python"
"$python" -B tests/mpegh_hoa_fdp.py "$lib" "$py" --rom "$fdp" --nodes "$nodes"
