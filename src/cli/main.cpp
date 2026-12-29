// SPDX-License-Identifier: Apache-2.0
#include "adm.hpp"
#include "dts.hpp"
#include "eac3_file.hpp"
#ifdef OOA_CLI_DTS
#include "dts_raw.hpp"
#endif
#include "truehd.hpp"
#include "native_options.hpp"
#include "iamf.hpp"
#include "metadata.hpp"
#include "polar_layout.hpp"
#include "speaker_names.hpp"
#include "loaded_library.h"
#include "programmes.hpp"
#include <boost/program_options.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <vector>

namespace cli {
namespace fs = std::filesystem;
namespace po = boost::program_options;
using json::object;
using json::value;

constexpr DtsPanner psr_5_1{"psr-5.1", OOA_RENDER_PSR_5_1, 54};
constexpr DtsPanner psr_auto{"psr-auto", OOA_RENDER_PSR_AUTO, 55};
constexpr AdmCartesian adm_polar{"polar", 0, 0};
constexpr AdmCartesian adm_allocentric{"allocentric", OOA_RENDER_ADM_ALLOCENTRIC, 56};
constexpr AdmCartesian adm_direct{"direct", OOA_RENDER_ADM_ALLOCENTRIC_DIRECT, 57};
constexpr AdmCartesian adm_all{"all", adm_allocentric.render_flags | adm_direct.render_flags, 57};

constexpr DtsHdProfile hd_mode1{"dts-hd-mode1", "dts_hd_mode1_v1", "DTS-HD Mode 1 v1", 13,
                                 OOA_DTS_MODE1_SCENE, OOA_DTS_HD_MODE1_V1};
constexpr DtsHdProfile hd_objects{"dts-hd-objects", "dts_hd_objects_v1", "DTS-HD Objects v1", 14,
                                   OOA_DTS_HD_OBJECT_SCENE, OOA_DTS_HD_OBJECTS_V1};
constexpr DtsHdProfile native_objects{"dts-native-objects", "dts_native_hd_objects_v1", "Native DTS-HD Objects v1",
                                      17, OOA_DTS_NATIVE_CORE, OOA_DTS_NATIVE_HD_OBJECTS_V1};
constexpr DtsHdProfile native_auto{"dts-native-auto", "dts_native_auto_v1", "Native DTS automatic bed", 101,
                                    OOA_DTS_NATIVE_AUTO, OOA_DTS_NATIVE_AUTO_V1};
constexpr DtsHdProfile native_core{"dts-native-core", "dts_native_core_v1", "Native DTS Core", 17,
                                    OOA_DTS_NATIVE_CORE, OOA_DTS_NATIVE_CORE_V1};
constexpr DtsHdProfile mono_a{"dts-native-mono-a", "dts_native_mono_a_v1", "DTS dual mono A", 41,
                              OOA_DTS_NATIVE_CORE, OOA_DTS_NATIVE_MONO_A_V1};
constexpr DtsHdProfile mono_b{"dts-native-mono-b", "dts_native_mono_b_v1", "DTS dual mono B", 41,
                              OOA_DTS_NATIVE_CORE, OOA_DTS_NATIVE_MONO_B_V1};
constexpr DtsHdProfile native_es{"dts-native-es", "dts_native_es_v1", "Native DTS-ES", 19,
                                  OOA_DTS_NATIVE_XCH, OOA_DTS_NATIVE_ES_V1};
constexpr DtsHdProfile native_x96{"dts-native-96-24", "dts_native_96_24_v1", "Native DTS 96/24", 19,
                                   OOA_DTS_NATIVE_X96, OOA_DTS_NATIVE_96_24_V1};
constexpr DtsHdProfile native_hra{"dts-native-hra", "dts_native_hra_v1", "Native DTS-HD HRA", 20,
                                 OOA_DTS_NATIVE_HRA, OOA_DTS_NATIVE_HRA_V1};
constexpr DtsHdProfile native_express{"dts-native-express", "dts_native_express_v1", "Native DTS Express", 21,
                                     OOA_DTS_NATIVE_EXPRESS, OOA_DTS_NATIVE_EXPRESS_V1};
constexpr DtsHdProfile express_stereo{"dts-native-express-stereo", "dts_native_express_stereo_v1",
                                     "DTS Express embedded stereo", 40, OOA_DTS_NATIVE_EXPRESS,
                                     OOA_DTS_NATIVE_EXPRESS_STEREO_V1};
constexpr DtsHdProfile native_xll{"dts-native-xll", "dts_native_xll_v1", "Native standalone DTS-HD XLL", 25,
                                 OOA_DTS_NATIVE_XLL, OOA_DTS_NATIVE_XLL_V1};
constexpr DtsHdProfile native_ma{"dts-native-xll-core", "dts_native_xll_core_v1", "Native DTS-HD MA bed", 17,
                                 OOA_DTS_NATIVE_CORE, OOA_DTS_NATIVE_XLL_CORE_V1};
constexpr DtsHdProfile native_heights{"dts-native-fixed-heights", "dts_native_fixed_heights_v1",
                                      "Native DTS:X fixed 7.1.4", 17, OOA_DTS_NATIVE_CORE,
                                      OOA_DTS_NATIVE_FIXED_HEIGHTS_V1};
constexpr DtsHdProfile native_mix{"dts-native-mix", "dts_native_exss_mix_v1", "Native DTS-HD ExSS mix", 43,
                                  OOA_DTS_NATIVE_CORE, OOA_DTS_NATIVE_EXSS_MIX_V1};
constexpr DtsHdProfile dts_hd_profiles[] = {hd_mode1, hd_objects, native_objects, native_core, mono_a, mono_b,
                                           native_es, native_x96, native_hra, native_express,
                                           express_stereo, native_xll, native_ma, native_heights, native_mix, native_auto};

struct Options {
    std::string command, input, output, target, layout_file;
    std::vector<ooa_speaker> custom_speakers;
    std::optional<unsigned> stream, segment;
    DtsOptions dts;
    std::optional<uint32_t> programme;    // E-AC-3 independent programme.
    std::optional<std::string> programme_text; // --programme as given: E-AC-3 ID or ADM audioProgrammeID.
    std::optional<uint32_t> presentation; // IAMF mix presentation.
    bool iamf_movie{};
    std::optional<std::string> presentation_name; // markers: DTS-HD AUPRINFO text.
    // markers: half-open range of presentation samples.
    int64_t from_sample{std::numeric_limits<int64_t>::min()}, to_sample{std::numeric_limits<int64_t>::max()};
    std::optional<uint32_t> native_profile;
    bool scene{}, base{}, prepare{}, overwrite{}, library_path{}, assume_au_offset{}, dts_scene{};
    uint32_t evolution_clock{};
    std::string truehd_head_poses, truehd_sofa;
    ooa::dts::UhdTrackType uhd_type{ooa::dts::UhdTrackType::automatic};
    std::vector<std::string> complementary; // ADM audioObjectIDs chosen in complementary groups.
    uint32_t adm_xml{};
    std::vector<AdmInput> adm_inputs; // Explicit SXML mappings, starting with --adm-transport.
    AdmMatrixControls adm_matrix_controls;
    AdmObjectControls adm_object_controls;
    const AdmCartesian *adm_cartesian{};
    double hoa_playback_distance_m{};
    std::string binaural_filters;           // A named filter set; empty for the default.
};
void check_usage() {
    std::cout << "ooa check INPUT [--stream N] [--programme N] (--target LAYOUT | --layout-file FILE.json)\n"
                 "          [--native-profile NAME] [--binaural-filters NAME] [--prepare]\n\n"
                 "Decode the selected E-AC-3/JOC programme (0-7, default 0) and try each frame on a fresh renderer.\n"
                 "--prepare tests speaker plan preparation only. JSONL results cover independent cold starts.\n"
                 "Use render to verify continuous output.\n\n"
                 "Layouts";
    for (const auto &[name, target] : targets) std::cout << ' ' << name;
    std::cout << "\nProfiles";
    for (const auto &[name, id] : native_profiles) std::cout << ' ' << name;
    std::cout << "\n\nExit 0 for all yes, 3 for any no or unknown, 1 for a failed scan, 2 for invalid arguments.\n";
}
void usage() {
    std::cout << "ooa capabilities [--library-path]\n"
                 "ooa render TrueHD.thd|INPUT.mkv|INPUT.mp4 [--stream N] (--target LAYOUT | --layout-file FILE.json) "
                 "[--assume-au-offset] [--evolution-clock pcm|metadata-48k] [--head-poses FILE] --output FILE.wav [--overwrite]\n"
                 "TrueHD decode --base selects presentation 2, --scene exports presentation 3 signals.\n"
                 "--assume-au-offset treats omitted TrueHD outer offsets as zero for known encoders.\n"
                 "TrueHD built-in headphone filters output 48 kHz stereo, converting 96 kHz input automatically.\n"
#ifdef OOA_CLI_MYSOFA
                 "--binaural-sofa FILE selects 48 or 96 kHz SOFA responses for TrueHD. 96 kHz requires matching input.\n"
#endif
                 "--head-poses FILE supplies frame w x y z on the headphone output clock before edits.\n"
                 "When converting 96 to 48 kHz, end.source_frames includes replays at the input rate.\n"
                 "end.exported_samples counts WAVE frames at the output rate including edit silence.\n"
                 "For TrueHD speakers or 96 kHz binaural input, --evolution-clock interprets outer offsets and\n"
                 "durations in PCM samples or 48 kHz ticks. At 96 kHz the default accepts only zero offsets\n"
                 "and no explicit duration. OAMD updates and ramps always use 48 kHz ticks.\n"
                 "ooa tracks INPUT\n"
                 "ooa programmes INPUT [--stream N]\n"
#ifdef OOA_CLI_DTS
                 "ooa markers INPUT.dtshd [--presentation N | --presentation-name TEXT] "
                 "[--from-sample S] [--to-sample E]\n"
#endif
                 "ooa transports ADM.wav\n"
                 "ooa inspect INPUT [--stream N] [--programme N | --presentation ID] [--output REPORT.jsonl] [--overwrite]\n"
                 "ooa inspect INPUT.dts DTS_PROFILE [--stream N] [--presentation P] [--output REPORT.jsonl] [--overwrite]\n"
                 "ooa render INPUT.dts DTS_PROFILE [--stream N] [--presentation P] --target LAYOUT "
                 "[--adapt-bed | --binaural-filters NAME] "
                 "--output FILE.wav [--overwrite]\n"
                 "DTS_PROFILE: --dts-native-auto | --dts-native-core | --dts-native-mono-a | --dts-native-mono-b | --dts-native-es | "
                 "--dts-native-96-24 | --dts-hd-mode1 | --dts-hd-objects | --dts-native-objects | --dts-native-hra | "
                 "--dts-native-express | --dts-native-express-stereo | --dts-native-xll | "
                 "--dts-native-xll-core | --dts-native-fixed-heights | --dts-native-mix\n"
                 "--dts-hd-mode1 selects the experimental OOA Mode 1 v1 model for DTS-HD "
                 "(7.1.4 bed and point objects).\n"
                 "--dts-hd-objects selects experimental OOA HD Objects v1 for DTS-HD, adding 5.1 with one point\n"
                 "and 7.1.4 with two Mode 0 points. When dts_hd_expanded_sources is available, this option also\n"
                 "reads LCR components and mixed fold modes. hd_position_ids lists points with approximate folds\n"
                 "when hd_fold is position or mixed. hd_declarations counts sources before expansion.\n"
                 "--dts-native-auto selects a channel bed from the first AU and unfolds supported fixed heights.\n"
                 "Use an explicit option for dual mono, multi-asset mixes and objects.\n"
                 "--dts-native-objects selects HD objects with optional ExSS programme selection.\n"
                 "For .dtshd, programmes lists each clock, encoder delay, original length and AUPRINFO name.\n"
#ifdef OOA_CLI_DTS
                 "markers lists the BRANCHPT branch points on each presentation's clock after the encoder delay.\n"
#endif
                 "Use --presentation N for multi-programme files. DTS_PROFILE defaults to the native reader.\n"
                 "--dts-native-hra selects a DTS-HD High Resolution bed at the Core rate (88.2 or 96 kHz with X96).\n"
                 "--dts-native-xll selects a standalone DTS-HD lossless bed without a Core substream.\n"
                 "--dts-native-xll-core decodes the DTS-HD MA bed using the Core reference where required.\n"
                 "--dts-native-fixed-heights requires the verified four-channel height extension for 7.1.4.\n"
                 "--dts-start-at-xll starts when every active XLL asset has a complete frame.\n"
                 "--dts-native-express [--presentation N] selects a DTS Express channel bed.\n"
                 "With --dts-native-express, --lbr-lfe-bits 16|24 specifies a known LFE ADPCM predictor width.\n"
                 "--dts-native-express-stereo [--presentation N] selects the asset's embedded stereo pair.\n"
                 "For native DTS-HD readers, --presentation 0..7 selects a programme in the highest ExSS directory.\n"
                 "--dts-native-mix --presentation N combines the programme's active assets using its mix metadata.\n"
                 "ABI 1.94 mixes assets within a single family at the lowest active ID's rate.\n"
                 "Rates (kHz): 8/16/32/64/128, 22.05/44.1/88.2/176.4 or 12/24/48/96/192.\n"
                 "An external primary Core also permits 11.025 kHz output in the 44.1 kHz family.\n"
                 "--dts-mix-drc 0..100 requests pre-mix compression (default 100, limited by the programme).\n"
                 "--adapt-bed pans missing DTS-HD or DTS-UHD bed channels to the target speakers. Stereo omits LFE.\n"
                 "Use --dts-native-ace for DTS-UHD full-channel ACE mixes (raw, dtsx or dtsy in MP4).\n"
                 "--dts-ace-order ROLE,ROLE,... accepts full or short speaker names and _ for unknown slots.\n"
                 "--dts-ace-spectral-profile default|envelope_v1 selects the ACE spectral rules (envelope_v1 is experimental).\n"
                 "--dts-ace-prediction uniform11|unary21 selects the allocation syntax (default uniform11).\n"
                 "Use --dts-bed-order mask with ACE only for a known REM matrix row order.\n"
                 "ooa inspect INPUT.dtsuhd [--dts-uhd] [--output REPORT.jsonl] [--overwrite]\n"
                 "ooa render INPUT.dtsuhd [--dts-uhd] --target LAYOUT [--adapt-bed | --binaural-filters NAME] "
                 "--output FILE.wav [--overwrite]\n"
                 "DTS-UHD inspect/render: repeat --dts-object ID for 1 to 32 distinct object or group IDs (0-255).\n"
                 "This implies --dts-uhd and replaces the default selection before active group masks apply.\n"
                 "--dts-adjust ID,GAIN_DB[,AZ,EL] implies --dts-uhd and leaves selection unchanged. Repeat once per\n"
                 "interactive object (0-223). Gain is -200 (mute) to +12 dB, offsets are -180 to +180 degrees\n"
                 "(left/up positive). Each object's interaction limits apply.\n"
                 "--dts-uhd-presentation N implies --dts-uhd (0-31, default 0). For multiple presentations,\n"
                 "count only selectable entries. Use either this option or --dts-object.\n"
                 "--dts-source-index auto|last-index|count implies --dts-uhd. For N sources in type 7 metadata,\n"
                 "last-index uses bit_width(N-1) and count uses bit_width(N). The default is auto.\n"
                 "--dts-new-points strict|object-defaults|point-start implies --dts-uhd. The default, strict,\n"
                 "requires all type 7 indices at object start. For known encoder conventions, object-defaults\n"
                 "starts new indices at unit radius and zero angles without position fields. point-start reads\n"
                 "initial position fields for each new index. Returning indices retain their own state.\n"
                 "--dts-bed-order strict|mask selects the bed order. The default, strict, accepts single-channel XLL beds.\n"
                 "For known multichannel encoders, mask uses Table 7-28 low bit first and left before right.\n"
                 "Matching rendering exceptions replace the full-band mix before bed adaptation. LFE routes separately.\n"
                 "--dts-scale strict|table-25|text-19 implies --dts-uhd. The default, strict, rejects explicit\n"
                 "presentation scale tables. Choose table-25 for (code - 25) dB or text-19 for (code - 19) dB.\n"
                 "DTS-UHD render: --dts-screen none|WIDTH,ASPECT[,AZ,EL] sets the playback screen for linked points.\n"
                 "WIDTH is the horizontal angle in degrees, ASPECT is width/height. The centre defaults to 0,0\n"
                 "(degrees, left/up positive). The default screen spans 58 degrees at aspect 1.78.\n"
                 "DTS-UHD render: --dts-panner psr-5.1 selects PSR direction gains on --target 5.1.\n"
                 "Use --dts-panner psr-auto for physical points on --target 7.1, 5.1.4 or 7.1.4.\n"
                 "With psr_extent, both PSR modes use OOA power rules for spread and near-field points.\n"
                 "Earlier versions require zero spread and a radius of at least 1. EAR remains the default.\n"
                 "Beds and HOA keep their usual rendering.\n"
                 "DTS-UHD render: --dts-target-loudness DB (-40 to 0) and --dts-drc low|medium|high opt into\n"
                 "ooa_dts_uhd_v1 independently. Both accept ACE or XLL and require a complete presentation\n"
                 "(omit --dts-object). DRC applies explicit curves only. The default leaves levels unchanged.\n"
                 "DTS scene render: --ranges FILE [--interval FRAMES] [--max-checkpoints N] exports ordered slices.\n"
                 "Each range line gives a zero-based start frame and positive count after movie edits.\n"
                 "DTS-HD file render: --branch-path FILE [--interval FRAMES] [--max-checkpoints N] plays branch segments.\n"
                 "Each line gives FROM TO: a BRANCHPT entry as listed by markers, start or end.\n"
                 "DTS-HD flags accept raw, MKV, MP4 and MOV. Use --stream N for a container track.\n"
                 "Use --stream N for DTS-UHD in MP4. Raw XLL scenes use .dtsuhd, a UHD sync word or --dts-uhd.\n"
                 "When dts_uhd_hoa is available, supported type 4 soundfields are decoded as AmbiX automatically.\n"
                 "ooa decode INPUT [--stream N] [--programme N] (--base | --scene) --output FILE.wav [--overwrite]\n"
                 "ooa inspect ADM.wav [--programme APR_ID] [--complementary AO_ID]... [--adm-control AO_ID:FIELD=VALUE]... "
                 "[--output REPORT.jsonl] [--overwrite]\n"
                 "ooa render ADM.wav [--programme APR_ID] [--complementary AO_ID]... [--adm-control AO_ID:FIELD=VALUE]... "
                 "--target LAYOUT --output FILE.wav "
                 "[--adm-cartesian polar|allocentric|direct|all] [--hoa-playback-distance METRES] [--overwrite]\n"
                 "ooa render INPUT [--stream N] [--programme N | --presentation ID] "
                 "--target {";
    const char *separator = "";
    for (const auto &[name, target] : targets) {
        std::cout << separator << name;
        separator = ",";
    }
    std::cout << "} "
                 "[--base | --native-profile {s420-s448-v2,ooa-room-v1,ooa-isf-reference-v1,ooa-isf-916-approx-v1,ooa-isf-overlap-v1,ooa-polar-v1}] "
                 "[--binaural-filters NAME] --output FILE.wav [--overwrite]\n"
                 "--stream N selects the container stream by index.\n"
                 "--segment N selects an independent TrueHD clock segment in MKV, starting at zero.\n"
                 "--programme N selects an independent E-AC-3 programme within that stream (0-7, default 0).\n"
                 "For IAMF, --presentation ID selects a mix presentation by its mix_presentation_id "
                 "(default: the first in the stream).\n"
                 "For IAMF in MP4, render --timeline movie applies track edits and stops at the movie endpoint.\n"
                 "programmes lists the independent programmes observed in the stream's first complete access unit,\n"
                 "or the mix presentations of a raw IAMF file.\n"
                 "E-AC-3 binaural output requires a 48 kHz JOC scene and renders through virtual 7.1.4 speakers.\n"
                 "ooa render JOC_INPUT [--stream N] [--programme N] --layout-file FILE.json "
                 "[--native-profile ooa-polar-v1] --output FILE.wav [--overwrite]\n"
                 "JOC and TrueHD layout files select ooa-polar-v1. The JSON speakers array lists 1 to 64 outputs\n"
                 "in WAVE order, including at least one full-band speaker.\n"
                 "Example (64 KiB file limit): {\"speakers\":[{\"id\":1,\"azimuth\":30,\"elevation\":0},{\"role\":\"LFE\"}]}\n"
                 "Custom IDs are positive integers. Angles are degrees, positive left and up. Distance defaults to 1.\n"
                 "LFE and LFE2 positions are optional. The .jsonl sidecar identifies each output channel.\n"
                 "IAMF targets: 1.0, 2.0, 3.1.2, 5.1, 5.1.2, 5.1.4, 7.1, 7.1.2, 7.1.4, 7.1.5.4, 9.1.6,\n"
                 "10.2.9.3, system-e, system-f, system-g and binaural. Native profiles apply to JOC and TrueHD.\n"
                 "A WAVE, RF64 or BW64 file with ADM metadata (an axml, bxml, sxml or chna chunk) is read by the\n"
                 "ADM reader: programmes lists its audioProgrammes, tracks its PCM tracks with their CHNA rows and\n"
                 "TrackUIDs, and --programme APR_ID selects an audioProgramme (default: the lowest numeric ID).\n"
                 "ADM programmes, tracks, inspect and render accept --adm-xml axml|bxml|sxml. The default uses\n"
                 "the first available carrier in that order. Explicit selection requires that carrier.\n"
                 "These commands also accept --adm-matrix-controls for Matrix phase in multiples of 180 degrees.\n"
                 "--adm-matrix-fir enables those controls and approximates other phases with an offline FIR.\n"
                 "Matrix terms report nonzero phase_degrees after folding polarity into the gain.\n"
                 "--adm-matrix-var NAME=VALUE enables controls and binds one decimal value (linear gain, phase\n"
                 "in degrees or delay in milliseconds). The last '=' separates the case-sensitive name from its\n"
                 "value. Repeat for each variable.\n"
                 "inspect and render accept --adm-control AO_1001:gain=0.5 once per object and parameter.\n"
                 "Use gain (linear), mute (0 or 1), or position offsets azimuth, elevation, distance, X, Y, Z.\n"
                 "transports lists the first SXML frame's transportTrackFormat entries. Use --adm-transport TP_ID\n"
                 "with programmes, tracks, inspect or render to select a mapping and its SXML carrier.\n"
                 "For synchronised SXML files, name the first with --adm-transport TP_0001 and add one\n"
                 "--adm-input TP_0002=second.wav per additional transport. PCM tracks follow file order.\n"
                 "--complementary AO_ID presents that audioObject instead of its complementary group's default.\n"
                 "An ADM file renders to every LAYOUT of the list above, binaural at 48 kHz.\n"
                 "--adm-cartesian defaults to polar conversion. For native Cartesian routing, choose allocentric\n"
                 "for Objects, direct for DirectSpeakers or all for both.\n"
                 "Cartesian DirectSpeakers with bounds or screen edge locks require direct or all.\n"
                 "--hoa-playback-distance sets the playback radius for ADM HOA near-field compensation (0.1 to 100 m).\n"
                 "--binaural-filters NAME selects the filter set of a binaural render; capabilities lists them\n"
                 "(default: oar-ambient for JOC, TrueHD, DTS scenes and ADM, each element's own for IAMF).\n";
}
double next_dts_number(std::istringstream &fields, const char *usage) {
    char comma;
    double value;
    if (!(fields >> comma) || comma != ',' || !(fields >> value) || !std::isfinite(value))
        throw po::error(usage);
    return value;
}

ooa_dts_uhd_adjustment parse_dts_adjustment(const std::string &text) {
    auto adjustment = sized<ooa_dts_uhd_adjustment>();
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), adjustment.object_id);
    if (error != std::errc{} || adjustment.object_id > 223)
        throw po::error("--dts-adjust expects an object ID from 0 to 223");
    std::istringstream fields(text.substr(end - text.data()));
    fields.imbue(std::locale::classic());
    constexpr auto usage = "--dts-adjust expects ID,GAIN_DB[,AZ,EL]";
    adjustment.gain_db = next_dts_number(fields, usage);
    if (adjustment.gain_db < -200 || adjustment.gain_db > 12)
        throw po::error("--dts-adjust gain must be in [-200,12] dB");
    if (!fields.eof()) {
        adjustment.azimuth_delta = next_dts_number(fields, usage);
        adjustment.elevation_delta = next_dts_number(fields, usage);
        if (!fields.eof()) throw po::error(usage);
        if (std::abs(adjustment.azimuth_delta) > 180 || std::abs(adjustment.elevation_delta) > 180)
            throw po::error("--dts-adjust angles must be in [-180,180] degrees");
    }
    return adjustment;
}

ooa_dts_ace_options ace_options(const po::variables_map &vars) {
    ooa_dts_ace_options options{};
    if (vars.count("dts-ace-prediction")) {
        const auto &value = vars["dts-ace-prediction"].as<std::string>();
        if (value == "unary21") options.prediction = OOA_DTS_ACE_UNARY21;
        else if (value != "uniform11") throw po::error("--dts-ace-prediction expects uniform11 or unary21");
    }
    if (vars.count("dts-ace-order")) {
        try {
            for (auto role : ace_source_order(vars["dts-ace-order"].as<std::string>()))
                options.source_roles[options.source_count++] = role == ooa::SpeakerRole::custom
                    ? OOA_DTS_ACE_UNKNOWN_ROLE : static_cast<uint32_t>(role);
        } catch (const std::invalid_argument &error) {
            throw po::error(std::string("--dts-ace-order ") + error.what());
        }
    }
    return options;
}

void parse_dts_screen(const std::string &text, DtsOptions &options) {
    if (text == "none") {
        options.screen_mode = OOA_ADM_SCREEN_NONE;
        return;
    }
    std::istringstream fields(text);
    fields.imbue(std::locale::classic());
    auto &screen = options.screen;
    screen = sized<ooa_adm_screen>();
    screen.kind = OOA_ADM_POLAR_SCREEN;
    screen.distance = 1;
    constexpr auto usage = "--dts-screen expects none or WIDTH,ASPECT[,AZ,EL]";
    if (!(fields >> screen.width_azimuth) || !(screen.width_azimuth > 0 && screen.width_azimuth <= 180))
        throw po::error("--dts-screen width must be in (0,180] degrees");
    screen.aspect_ratio = next_dts_number(fields, usage);
    if (screen.aspect_ratio <= 0)
        throw po::error("--dts-screen aspect ratio must be positive");
    if (!fields.eof()) {
        screen.azimuth = next_dts_number(fields, usage);
        screen.elevation = next_dts_number(fields, usage);
        if (!fields.eof() || !(std::abs(screen.azimuth) <= 180 && std::abs(screen.elevation) <= 90))
            throw po::error("--dts-screen centre expects azimuth in [-180,180] and elevation in [-90,90]");
    }
    options.screen_mode = OOA_ADM_SCREEN_GIVEN;
}

void parse_adm_control(AdmObjectControls &controls, const std::string &text) {
    const auto colon = text.find(':'), equal = text.find('=');
    if (colon == 0 || colon == std::string::npos || equal == std::string::npos || equal <= colon + 1)
        throw po::error("--adm-control expects audioObjectID:parameter=value");
    const auto name = text.substr(colon + 1, equal - colon - 1);
    const auto it = std::find(adm_parameter_names.begin(), adm_parameter_names.end(), name);
    if (it == adm_parameter_names.end()) throw po::error("unknown --adm-control parameter: " + name);
    const auto parameter = static_cast<uint32_t>(it - adm_parameter_names.begin());
    std::istringstream field(text.substr(equal + 1));
    field.imbue(std::locale::classic());
    double value;
    if (!(field >> std::noskipws >> value) || !field.eof() || !std::isfinite(value))
        throw po::error("--adm-control expects a finite number");
    if (parameter == OOA_ADM_GAIN && value < 0) throw po::error("--adm-control gain must be nonnegative");
    if (parameter == OOA_ADM_MUTE && value != 0 && value != 1) throw po::error("--adm-control mute expects 0 or 1");
    if (!controls.try_emplace(std::pair{text.substr(0, colon), parameter}, value).second)
        throw po::error("duplicate --adm-control: " + text.substr(0, equal));
}

Options parse(int argc, char **argv) {
    Options o;
    o.command = argv[1];
    const auto inspect = o.command == "inspect", decode = o.command == "decode", render = o.command == "render";
    const bool check = o.command == "check";
    const bool consume = check || inspect || decode || render;
    const bool catalogue = o.command == "programmes";
    const bool transports = o.command == "transports";
    const bool markers = o.command == "markers";
    const bool has_input = consume || catalogue || o.command == "tracks" || transports || markers;
    if (!has_input && o.command != "capabilities") throw po::error("unknown command");
    po::options_description flags("Options");
    if (o.command == "capabilities")
        flags.add_options()("library-path", po::bool_switch(&o.library_path), "show the loaded libooa path");
    if (has_input)
        flags.add_options()("input", po::value(&o.input)->required(), "local input file");
    if (markers)
        flags.add_options()("presentation", po::value<int64_t>(), "zero-based DTS-HD presentation")(
            "presentation-name", po::value<std::string>(), "DTS-HD presentation by its AUPRINFO text")(
            "from-sample", po::value<int64_t>(&o.from_sample), "first presentation sample, inclusive")(
            "to-sample", po::value<int64_t>(&o.to_sample), "last presentation sample, exclusive");
    if (has_input && !check && !decode && !transports && !markers)
        flags.add_options()("adm-xml", po::value<std::string>(), "select ADM XML carrier")(
            "adm-transport", po::value<std::string>(), "select an SXML transportID")(
            "adm-input", po::value<std::vector<std::string>>()->composing(), "additional SXML transportID=file")(
            "adm-matrix-controls", "enable ADM Matrix phase and variable controls")(
            "adm-matrix-fir", "enable ADM Matrix controls with offline FIR phase shifts")(
            "adm-matrix-var", po::value<std::vector<std::string>>()->composing(), "bind an ADM Matrix NAME=VALUE");
    if (consume || catalogue)
        flags.add_options()("stream", po::value<int>(), "zero-based container stream index");
    if (inspect || render) {
        flags.add_options()("presentation", po::value<int64_t>(), "IAMF mix_presentation_id or native DTS-HD presentation")(
            "dts-start-at-xll", po::bool_switch(&o.dts.start_at_xll), "preroll until all active XLL assets are ready")(
            "dts-mix-drc", po::value<int>(), "DTS-HD pre-mix DRC percentage")(
            "lbr-lfe-bits", po::value<int>(), "DTS Express LFE predictor width")(
            "dts-uhd", "read DTS-UHD XLL scenes")(
            "dts-native-ace", "read a DTS-UHD full-channel ACE mix")(
            "dts-ace-order", po::value<std::string>(), "speaker roles in encoded order")(
            "dts-ace-prediction", po::value<std::string>(), "ACE allocation prediction")(
            "dts-ace-spectral-profile", po::value<std::string>(), "ACE spectral profile")(
            "dts-uhd-presentation", po::value<int>(), "zero-based ordinal among selectable DTS-UHD presentations")(
            "dts-source-index", po::value<std::string>(), "DTS-UHD type 7 source index width")(
            "dts-new-points", po::value<std::string>(), "DTS-UHD type 7 late point registration convention")(
            "dts-bed-order", po::value<std::string>(), "DTS-UHD type 0 bed waveform order")(
            "dts-scale", po::value<std::string>(), "DTS-UHD presentation scale mapping")(
            "dts-object", po::value<std::vector<std::string>>()->composing(), "select a DTS-UHD object or group")(
            "dts-adjust", po::value<std::vector<std::string>>()->composing(), "adjust a DTS-UHD interactive object");
        for (const auto &profile : dts_hd_profiles) flags.add_options()(profile.option, profile.name);
    }
    if (consume)
        flags.add_options()("programme", po::value<std::string>(),
                            "independent E-AC-3 programme ID (0-7, default 0) or ADM audioProgrammeID");
    if (check)
        flags.add_options()("prepare", po::bool_switch(&o.prepare), "try speaker plan preparation");
    if (consume && !check)
        flags.add_options()("segment", po::value<int>(), "zero-based TrueHD clock segment in MKV")(
            "output,o", po::value(&o.output), "output path")(
            "overwrite", po::bool_switch(&o.overwrite), "replace existing output");
    if (inspect || render)
        flags.add_options()("complementary", po::value(&o.complementary)->composing(),
                            "ADM audioObjectID to present instead of its complementary group's default")(
            "adm-control", po::value<std::vector<std::string>>()->composing(), "set ADM audioObjectID:parameter=value");
    if (decode || render) flags.add_options()("base", po::bool_switch(&o.base), "decode base channels");
    if (decode) flags.add_options()("scene", po::bool_switch(&o.scene), "reconstruct complete scene");
    if (render)
        flags.add_options()("assume-au-offset", po::bool_switch(&o.assume_au_offset),
                            "allow omitted zero outer offset in TrueHD")(
            "evolution-clock", po::value<std::string>(), "TrueHD outer timing for known encoders")(
            "head-poses", po::value(&o.truehd_head_poses), "TrueHD headphone trajectory before edits")(
            "adm-cartesian", po::value<std::string>(), "routing for ADM Cartesian Objects and DirectSpeakers")(
            "hoa-playback-distance", po::value<double>(), "ADM HOA playback radius in metres");
    if (check || render)
        flags.add_options()("target", po::value(&o.target), "target layout")(
            "layout-file", po::value(&o.layout_file), "custom JOC or TrueHD speaker layout in JSON")(
            "native-profile", po::value<std::string>(), "native OAMD rendering algorithm")(
            "binaural-filters", po::value(&o.binaural_filters), "named filter set of a binaural render");
#ifdef OOA_CLI_MYSOFA
    if (render)
        flags.add_options()("binaural-sofa", po::value(&o.truehd_sofa), "measured TrueHD headphone responses");
#endif
    if (render)
        flags.add_options()("timeline", po::value<std::string>(), "movie: apply IAMF track edits")(
            "adapt-bed", po::bool_switch(&o.dts.adapt_bed), "adapt DTS bed to target speakers")(
            "dts-screen", po::value<std::string>(), "DTS-UHD playback screen")(
            "dts-panner", po::value<std::string>(), "DTS-UHD physical point panner")(
            "dts-target-loudness", po::value<double>(), "DTS-UHD programme target in dB")(
            "dts-drc", po::value<std::string>(), "DTS-UHD low, medium or high dynamic range control")(
            "ranges", po::value<std::string>(), "DTS scene PCM ranges after edits")(
            "branch-path", po::value<std::string>(), "DTS-HD file segments between BRANCHPT entries")(
            "interval", po::value<int64_t>(), "checkpoint interval in decoded PCM frames")(
            "max-checkpoints", po::value<int64_t>(), "maximum retained checkpoints including the origin");
    po::positional_options_description position;
    if (has_input) position.add("input", 1);
    po::variables_map vars;
    po::store(po::command_line_parser(argc - 1, argv + 1)
                  .options(flags)
                  .positional(position)
                  .style(po::command_line_style::default_style & ~po::command_line_style::allow_guessing)
                  .run(),
              vars);
    po::notify(vars);
    if (vars.count("adm-xml")) {
        const auto &name = vars["adm-xml"].as<std::string>();
        if (name == "axml") o.adm_xml = OOA_ADM_SELECT_AXML;
        else if (name == "bxml") o.adm_xml = OOA_ADM_SELECT_BXML;
        else if (name == "sxml") o.adm_xml = OOA_ADM_SELECT_SXML;
        else throw po::error("--adm-xml expects axml, bxml or sxml");
    }
    if (vars.count("adm-control"))
        for (const auto &item : vars["adm-control"].as<std::vector<std::string>>())
            parse_adm_control(o.adm_object_controls, item);
    if (vars.count("adm-matrix-controls") || vars.count("adm-matrix-var"))
        o.adm_matrix_controls.flags |= OOA_ADM_MATRIX_CONTROLS;
    if (vars.count("adm-matrix-fir")) o.adm_matrix_controls.flags |= OOA_ADM_MATRIX_FIR;
    if (vars.count("adm-matrix-var")) {
        for (const auto &item : vars["adm-matrix-var"].as<std::vector<std::string>>()) {
            const auto split = item.rfind('=');
            if (split == std::string::npos || split == 0 || split + 1 == item.size())
                throw po::error("--adm-matrix-var expects NAME=VALUE");
            const auto name = item.substr(0, split);
            if (name.find_first_of("+- \t\r\n") == 0 || name.find_last_of(" \t\r\n") == name.size() - 1)
                throw po::error("invalid ADM Matrix variable name: " + name);
            if (!o.adm_matrix_controls.variables.try_emplace(name, item.substr(split + 1)).second)
                throw po::error("duplicate ADM Matrix variable: " + name);
        }
    }
    if (vars.count("adm-input") && !vars.count("adm-transport"))
        throw po::error("--adm-input requires --adm-transport for the first file");
    if (vars.count("adm-transport")) {
        if (o.adm_xml && o.adm_xml != OOA_ADM_SELECT_SXML)
            throw po::error("--adm-transport requires the sxml carrier");
        o.adm_xml = OOA_ADM_SELECT_SXML;
        std::set<std::string> ids;
        const auto add_input = [&](const std::string &id, const std::string &path) {
            constexpr auto spaces = " \t\r\n";
            const auto first = id.find_first_not_of(spaces);
            if (first == std::string::npos) throw po::error("expected a nonempty SXML transportID");
            auto key = id.substr(first, id.find_last_not_of(spaces) - first + 1);
            for (auto &c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (!ids.insert(key).second) throw po::error("duplicate SXML transportID: " + id);
            o.adm_inputs.push_back({fs::path(path), id});
        };
        add_input(vars["adm-transport"].as<std::string>(), o.input);
        if (vars.count("adm-input")) {
            for (const auto &item : vars["adm-input"].as<std::vector<std::string>>()) {
                const auto split = item.find('=');
                if (split == std::string::npos || split + 1 == item.size())
                    throw po::error("--adm-input expects transportID=file");
                add_input(item.substr(0, split), item.substr(split + 1));
            }
        }
    }
    if (vars.count("adm-cartesian")) {
        const auto &name = vars["adm-cartesian"].as<std::string>();
        for (const auto *mode : {&adm_polar, &adm_allocentric, &adm_direct, &adm_all})
            if (name == mode->name) o.adm_cartesian = mode;
        if (!o.adm_cartesian) throw po::error("--adm-cartesian expects polar, allocentric, direct or all");
    }
    if (vars.count("hoa-playback-distance")) {
        const auto distance = vars["hoa-playback-distance"].as<double>();
        if (!(distance >= 0.1 && distance <= 100))
            throw po::error("--hoa-playback-distance expects a radius in [0.1,100] metres");
        o.hoa_playback_distance_m = distance;
    }
    if (vars.count("dts-target-loudness")) {
        const auto target = vars["dts-target-loudness"].as<double>();
        if (!(target >= -40 && target <= 0))
            throw po::error("--dts-target-loudness expects a target in [-40,0] dB");
        o.dts.playback.target_known = 1;
        o.dts.playback.target_loudness = target;
    }
    if (vars.count("dts-drc")) {
        const auto mode = std::ranges::find(dts_drc_names, vars["dts-drc"].as<std::string>());
        if (mode == dts_drc_names.end() || mode == dts_drc_names.begin())
            throw po::error("--dts-drc expects low, medium or high");
        o.dts.playback.drc = static_cast<uint32_t>(mode - dts_drc_names.begin());
    }
    if (o.dts.playback_enabled() && vars.count("dts-object"))
        throw po::error("--dts-target-loudness and --dts-drc require a complete presentation without --dts-object");
    if (vars.count("dts-panner")) {
        const auto &name = vars["dts-panner"].as<std::string>();
        if (name == psr_5_1.name) {
            if (o.target != "5.1") throw po::error("--dts-panner psr-5.1 requires --target 5.1");
            o.dts.panner = &psr_5_1;
        } else if (name == psr_auto.name) {
            if (o.target != "7.1" && o.target != "5.1.4" && o.target != "7.1.4")
                throw po::error("--dts-panner psr-auto requires --target 7.1, 5.1.4 or 7.1.4");
            o.dts.panner = &psr_auto;
        } else throw po::error("--dts-panner expects psr-5.1 or psr-auto");
    }
    const bool xll = vars.count("dts-uhd") || vars.count("dts-object") || vars.count("dts-uhd-presentation") ||
                     vars.count("dts-source-index") || vars.count("dts-new-points") || vars.count("dts-scale") ||
                     vars.count("dts-screen") || vars.count("dts-adjust") || o.dts.panner;
    if (vars.count("dts-native-ace") || vars.count("dts-ace-order") || vars.count("dts-ace-prediction") ||
        vars.count("dts-ace-spectral-profile")) {
        if (xll) throw po::error("ACE channel mixes are incompatible with DTS-UHD XLL options");
        o.dts.ace = ace_options(vars);
        if (vars.count("dts-ace-spectral-profile")) {
            const auto &value = vars["dts-ace-spectral-profile"].as<std::string>();
            if (value == "envelope_v1") o.dts.ace_spectral_profile = OOA_DTS_ACE_ENVELOPE_V1;
            else if (value != "default")
                throw po::error("--dts-ace-spectral-profile expects default or envelope_v1");
        }
    }
    if (xll) o.uhd_type = ooa::dts::UhdTrackType::objects;
    if (o.dts.ace) o.uhd_type = ooa::dts::UhdTrackType::ace;
    o.dts_scene = xll || o.dts.ace || vars.count("dts-bed-order") || o.dts.playback_enabled();
    if (vars.count("dts-screen"))
        parse_dts_screen(vars["dts-screen"].as<std::string>(), o.dts);
    for (const auto &profile : dts_hd_profiles) {
        if (!vars.count(profile.option)) continue;
        if (o.dts.hd) throw po::error("select one DTS-HD presentation");
        if (o.dts_scene)
            throw po::error(std::string("--") + profile.option + " is incompatible with DTS-UHD options");
        o.dts.hd = &profile;
        o.dts_scene = true;
    }
    if (vars.count("lbr-lfe-bits")) {
        if (!vars.count(native_express.option)) throw po::error("--lbr-lfe-bits requires --dts-native-express");
        const auto bits = vars["lbr-lfe-bits"].as<int>();
        if (bits != 16 && bits != 24) throw po::error("--lbr-lfe-bits expects 16 or 24");
        o.dts.lbr_lfe_bits = static_cast<unsigned>(bits);
    }
    if (vars.count("dts-uhd-presentation")) {
        if (vars.count("dts-object"))
            throw po::error("--dts-uhd-presentation and --dts-object are mutually exclusive");
        const int ordinal = vars["dts-uhd-presentation"].as<int>();
        if (ordinal < 0 || ordinal > 31)
            throw po::error("--dts-uhd-presentation must be an integer from 0 to 31");
        o.dts.uhd_presentation = static_cast<uint32_t>(ordinal);
    }
    if (vars.count("dts-source-index")) {
        const auto &mode = vars["dts-source-index"].as<std::string>();
        if (mode == "last-index") o.dts.source_index = OOA_DTS_UHD_INDEX_LAST;
        else if (mode == "count") o.dts.source_index = OOA_DTS_UHD_INDEX_COUNT;
        else if (mode != "auto") throw po::error("--dts-source-index expects auto, last-index or count");
    }
    if (vars.count("dts-new-points")) {
        const auto &mode = vars["dts-new-points"].as<std::string>();
        if (mode == "object-defaults") o.dts.new_points = OOA_DTS_UHD_NEW_POINT_DEFAULTS;
        else if (mode == "point-start") o.dts.new_points = OOA_DTS_UHD_NEW_POINT_START;
        else if (mode != "strict") throw po::error("--dts-new-points expects strict, object-defaults or point-start");
    }
    if (vars.count("dts-bed-order")) {
        const auto &mode = vars["dts-bed-order"].as<std::string>();
        if (mode == "mask") o.dts.bed_order = OOA_DTS_UHD_BED_MASK_ORDER;
        else if (mode != "strict") throw po::error("--dts-bed-order expects strict or mask");
    }
    if (vars.count("dts-scale")) {
        const auto &mode = vars["dts-scale"].as<std::string>();
        if (mode == "table-25") o.dts.scale = OOA_DTS_UHD_SCALE_TABLE_25;
        else if (mode == "text-19") o.dts.scale = OOA_DTS_UHD_SCALE_TEXT_19;
        else if (mode != "strict") throw po::error("--dts-scale expects strict, table-25 or text-19");
    }
    if (vars.count("dts-object")) {
        const auto &ids = vars["dts-object"].as<std::vector<std::string>>();
        if (ids.size() > OOA_DTS_MAX_OBJECT_IDS) throw po::error("--dts-object accepts up to 32 IDs");
        for (const auto &text : ids) {
            uint8_t id{};
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
            if (error != std::errc{} || end != text.data() + text.size())
                throw po::error("--dts-object must be an integer from 0 to 255");
            if (std::ranges::find(o.dts.object_ids, id) != o.dts.object_ids.end())
                throw po::error("--dts-object IDs must be distinct");
            o.dts.object_ids.push_back(id);
        }
    }
    if (vars.count("dts-adjust")) {
        auto &adjustments = o.dts.adjustments;
        for (const auto &text : vars["dts-adjust"].as<std::vector<std::string>>()) {
            auto adjustment = parse_dts_adjustment(text);
            if (std::ranges::find(adjustments, adjustment.object_id, &ooa_dts_uhd_adjustment::object_id) != adjustments.end())
                throw po::error("--dts-adjust IDs must be distinct");
            adjustments.push_back(adjustment);
        }
    }
    if (vars.count("ranges") && vars.count("branch-path"))
        throw po::error("--ranges and --branch-path are mutually exclusive");
    if (vars.count("branch-path")) {
        o.dts.branch_path = vars["branch-path"].as<std::string>();
        if (!fs::is_regular_file(o.dts.branch_path)) throw po::error("--branch-path requires a local file");
    }
    if (vars.count("ranges")) {
        o.dts.ranges_file = vars["ranges"].as<std::string>();
        if (!fs::is_regular_file(o.dts.ranges_file)) throw po::error("--ranges requires a local file");
    }
    if (o.dts.exports_slices()) {
        if (vars.count("interval")) {
            const auto interval = vars["interval"].as<int64_t>();
            if (interval <= 0) throw po::error("--interval must be positive");
            o.dts.interval = static_cast<uint64_t>(interval);
        }
        if (vars.count("max-checkpoints")) {
            const auto limit = vars["max-checkpoints"].as<int64_t>();
            if (limit <= 0 || static_cast<uint64_t>(limit) > SIZE_MAX)
                throw po::error("expected a positive checkpoint budget");
            o.dts.max_checkpoints = static_cast<size_t>(limit);
        }
    } else if (vars.count("interval") || vars.count("max-checkpoints")) {
        throw po::error("checkpoint options require --ranges or --branch-path");
    }
    if (vars.count("timeline")) {
        if (vars["timeline"].as<std::string>() != "movie") throw po::error("--timeline expects movie");
        o.iamf_movie = true;
    }
    if (vars.count("stream")) {
        const int index = vars["stream"].as<int>();
        if (index < 0) throw po::error("--stream must be a non-negative stream index");
        o.stream = static_cast<unsigned>(index);
    }
    if (vars.count("segment")) {
        const int index = vars["segment"].as<int>();
        if (index < 0) throw po::error("--segment must be a non-negative index");
        o.segment = static_cast<unsigned>(index);
    }
    if (vars.count("programme")) o.programme_text = vars["programme"].as<std::string>();
    if (markers) {
        if (vars.count("presentation") && vars.count("presentation-name"))
            throw po::error("--presentation and --presentation-name are mutually exclusive");
        if (vars.count("presentation")) {
            const auto id = vars["presentation"].as<int64_t>();
            if (id < 0 || id > 7) throw po::error("DTS-HD --presentation must be an integer from 0 to 7");
            o.presentation = static_cast<uint32_t>(id);
        }
        if (vars.count("presentation-name")) o.presentation_name = vars["presentation-name"].as<std::string>();
        if (o.from_sample >= o.to_sample) throw po::error("--from-sample must be less than --to-sample");
        return o;
    }
    if (vars.count("presentation")) {
        const auto id = vars["presentation"].as<int64_t>();
        if (o.programme_text) throw po::error("--programme and --presentation are mutually exclusive");
        if (o.dts.hd && o.dts.hd->presentation >= OOA_DTS_NATIVE_CORE_V1) {
            if (id < 0 || id > 7) throw po::error("DTS-HD --presentation must be an integer from 0 to 7");
            o.dts.exss_presentation = static_cast<unsigned>(id);
        } else {
            if (id < 0 || id > int64_t{UINT32_MAX})
                throw po::error("--presentation must be an integer from 0 to 4294967295");
            o.presentation = static_cast<uint32_t>(id);
        }
    }
    if (o.dts.hd && o.dts.hd->kind == DtsHdKind::mix && !o.dts.exss_presentation)
        throw po::error("--dts-native-mix requires --presentation 0..7");
    if (vars.count("dts-mix-drc")) {
        const auto percent = vars["dts-mix-drc"].as<int>();
        if (percent < 0 || percent > 100)
            throw po::error("--dts-mix-drc requires an integer in 0..100");
        o.dts.mix_drc_percent = static_cast<unsigned>(percent);
    }
    if (decode && o.base == o.scene) throw po::error("decode requires exactly one of --base and --scene");
    if ((decode || render) && o.output.empty()) throw po::error("--output is required");
    if ((check || render) && vars.count("target") == vars.count("layout-file"))
        throw po::error(o.command + " requires exactly one of --target or --layout-file");
    if (vars.count("target") && !targets.contains(o.target)) {
#ifdef OOA_CLI_IAMF
        if (check || !iamf_target(o.target))
#endif
            throw po::error("unknown target layout");
    }
    if (vars.count("evolution-clock")) {
        if (o.base) throw po::error("--evolution-clock requires TrueHD rendering");
        const auto &clock = vars["evolution-clock"].as<std::string>();
        if (clock == "pcm") o.evolution_clock = OOA_TRUEHD_EVOLUTION_PCM;
        else if (clock == "metadata-48k") o.evolution_clock = OOA_TRUEHD_EVOLUTION_48K;
        else throw po::error("--evolution-clock expects pcm or metadata-48k");
    }
    if (o.dts.adapt_bed && o.target == "binaural")
        throw po::error("--adapt-bed requires a speaker target");
    if (vars.count("binaural-filters") && (o.target != "binaural" || o.binaural_filters.empty()))
        throw po::error("--binaural-filters names a filter set for --target binaural");
    if (vars.count("binaural-sofa")) {
        if (o.target != "binaural" || o.truehd_sofa.empty())
            throw po::error("--binaural-sofa requires a response file and --target binaural");
        if (!o.binaural_filters.empty()) throw po::error("--binaural-sofa and --binaural-filters are mutually exclusive");
    }
    if (vars.count("head-poses") && (o.target != "binaural" || o.truehd_head_poses.empty()))
        throw po::error("--head-poses requires a trajectory file and --target binaural");
    if (vars.count("native-profile")) {
        if (o.base) throw po::error("--native-profile requires native OAMD rendering");
        const auto it = native_profiles.find(vars["native-profile"].as<std::string>());
        if (it == native_profiles.end()) throw po::error("unknown native profile");
        o.native_profile = it->second;
    }
    if (vars.count("layout-file")) {
        if (o.layout_file.empty()) throw po::error("--layout-file expects a JSON path");
        if (o.base || (o.native_profile && *o.native_profile != OOA_NATIVE_RENDER_OOA_POLAR_V1))
            throw po::error("--layout-file requires JOC or TrueHD rendering with ooa-polar-v1");
        o.custom_speakers = read_polar_layout(o.layout_file);
        o.target = "custom";
        o.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    }
    return o;
}
// E-AC-3 input takes --programme as an independent programme ID.
void eac3_programme(Options &o) {
    if (!o.programme_text) return;
    const auto &text = *o.programme_text;
    int id = -1;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
    if (error != std::errc{} || end != text.data() + text.size() || id < 0 || id > 7)
        throw po::error("--programme must be an integer from 0 to 7");
    o.programme = static_cast<uint32_t>(id);
}
bool dts_hd_supported(const ooa_api_v1 &api, const DtsHdProfile &profile, uint32_t extra_flags = 0);
bool express_selection_supported(const ooa_api_v1 &api);

// Probe both outputs on the same AU. The embedded pair can be playable
// independently of residual layers needed to recover the original bed.
const DtsHdProfile *probe_express(const fs::path &path, const ooa_api_v1 &api, DtsHdInput *hd,
                                  DtsOptions options, object *row) {
    const DtsHdProfile *preferred = nullptr;
    std::string bed_error;
    for (const auto *profile : {&native_express, &express_stereo}) {
        if (!dts_hd_supported(api, *profile)) continue;
        options.hd = profile;
        try {
            const auto first = read_dts_scene(api, path, 1, nullptr, options, {}, hd);
            if (!row) return profile;
            if (profile == &express_stereo)
                (*row)["dts_embedded_stereo_option"] = std::string("--") + profile->option;
            if (preferred) continue;
            preferred = profile;
            (*row)["codec_supported"] = true;
            (*row)["probe"] = "first_access_unit";
            (*row)["channels"] = first.channels;
            (*row)["sample_rate"] = first.sample_rate;
            (*row)["dts_profile_option"] = std::string("--") + profile->option;
        } catch (const std::runtime_error &error) {
            if (profile == &native_express) bed_error = error.what();
        }
    }
    // When both outputs fail, let playback report the original decoder's
    // structured error with the failing AU and file offset.
    if (row && !preferred && !bed_error.empty())
        (*row)["diagnostic"] = object{{"message", bed_error}};
    return preferred;
}

void describe_dts_probe(const ooa_api_v1 &api, const DtsOptions &options, const DtsHdUnit &unit,
                        const DtsTrackProbe &first, object &row) {
    const auto &start = options.xll_start;
    row["codec_supported"] = true;
    row["probe"] = unit.split_core ? "first_core_frame" :
                   first.delayed ? "first_lossless_access_unit" : "first_access_unit";
    if (unit.split_core) row["exss_core_aus"] = dts_group_aus(api, first.dts);
    if (const auto lookahead = dts_mix_lookahead(api, first.dts))
        row["exss_mix_lookahead_samples"] = *lookahead;
    row["channels"] = first.channels;
    row["sample_rate"] = first.sample_rate;
    if (start.units) {
        row["xll_preroll_aus"] = start.units;
        row["xll_preroll_samples"] = start.samples;
        if (start.audible) row["dts_start_option"] = "--dts-start-at-xll";
    }
    if (options.hd->kind == DtsHdKind::dual_mono)
        row["dts_mono_options"] = json::array{std::string("--") + mono_a.option,
                                              std::string("--") + mono_b.option};
    else row["dts_profile_option"] = std::string("--") + options.hd->option;
}

// A mix or a delayed XLL asset can advance the demuxer while probing
// the first output. Each such programme needs a private cursor.
const DtsHdProfile *probe_dts_programme(const fs::path &path, const ooa_api_v1 &api, unsigned stream,
                                        DtsHdInput &hd, DtsHdUnit unit, std::optional<unsigned> id,
                                        const DtsXllStart &start, object &row) {
    const auto available = [&](const DtsHdProfile &profile) {
        return dts_hd_supported(api, profile) ? &profile : nullptr;
    };
    const auto *compat = available(hd_objects);
    if (!compat) compat = available(hd_mode1);
    const auto *native = available(native_objects);
    const auto *core = available(native_core);
    const auto *hra = available(native_hra);
    const auto *express = available(native_express);
    const auto *xll = available(native_xll);
    const auto *mix = available(native_mix);
    if (unit.split_core && (api.abi_minor < 46 || !core))
        throw std::runtime_error("split ExSS Core requires libooa ABI 1.46 with the native Core decoder");
    if (unit.split_core && unit.kind != DtsHdKind::pending_core && api.abi_minor < 47)
        throw std::runtime_error("split ExSS Core extensions and mixing require libooa ABI 1.47");
    if (unit.split_core && api.abi_minor < 48 &&
        (unit.kind == DtsHdKind::objects || unit.kind == DtsHdKind::fixed_heights))
        throw std::runtime_error("split ExSS Core spatial decoding requires libooa ABI 1.48");
    if (unit.kind == DtsHdKind::pending_core)
        unit.kind = first_core_format(path, stream, id).kind;
    // Object tracks advertise the compatibility mix. Channel readers expose the decoded bed.
    if (unit.channels) row["channels"] = unit.channels;
    if (unit.kind == DtsHdKind::hra && !hra)
        throw std::runtime_error("native DTS-HD HRA decoder unavailable");
    if (unit.kind == DtsHdKind::express) {
        if (!express) throw std::runtime_error("native DTS Express decoder unavailable");
        if (id && !express_selection_supported(api))
            throw std::runtime_error("DTS Express presentation selection requires libooa ABI 1.24");
        DtsOptions options;
        options.exss_presentation = id;
        return probe_express(path, api, &hd, options, &row);
    }
    if (unit.kind == DtsHdKind::xll && !xll)
        throw std::runtime_error("native standalone DTS-HD XLL decoder unavailable");
    // A complete first frame can precede buffered contributions.
    // Only the native reader unfolds across their packet boundaries.
    if (unit.kind == DtsHdKind::mix && !mix)
        throw std::runtime_error("DTS-HD asset mixing requires libooa ABI 1.43 with the native Core decoder");
    if (unit.kind == DtsHdKind::mix && unit.buffered_xll && api.abi_minor < 45)
        throw std::runtime_error("buffered mixed XLL requires libooa ABI 1.45");
    if (id && api.abi_minor < 42)
        throw std::runtime_error("native DTS-HD presentation selection requires libooa ABI 1.42");
    if (id || unit.split_core || (unit.buffered_xll && native)) compat = nullptr;
    // The two mono selections share the same coding and layout. No
    // programme is the default for a host that has not selected one.
    for (const auto *profile : {compat, native, hra, xll, available(native_ma), available(native_heights),
                                mix, core, available(mono_a),
                                available(native_es), available(native_x96)}) {
        if (!profile || unit.kind != profile->kind) continue;
        try {
            DtsOptions options;
            options.hd = profile;
            options.exss_presentation = id;
            if (hd.needs_xll_preroll(profile->kind, &start)) options.xll_start = start;
            const auto first = read_dts_scene(api, path, 1, nullptr, options, {}, &hd);
            describe_dts_probe(api, options, unit, first, row);
            return profile;
        } catch (const std::runtime_error &) {
            if (profile != compat || !native) throw;
        }
    }
    if (id) throw std::runtime_error("native decoder unavailable for selected DTS-HD programme");
    return nullptr;
}

const DtsHdProfile *describe_dts_programme(const fs::path &path, const ooa_api_v1 &api, unsigned stream,
                                           DtsHdInput &hd, DtsHdUnit unit, std::optional<unsigned> id, object &row) {
    DtsXllStart start;
    const auto spatial = [&] { return unit.kind == DtsHdKind::objects || unit.kind == DtsHdKind::fixed_heights; };
    const auto can_retry = [&] {
        if (unit.construction == 17) return spatial();
        return unit.split_core && unit.kind != DtsHdKind::mix && unit.kind != DtsHdKind::pending_core;
    };
    // Each trial can consume several physical packets. Reopen the same
    // programme at its sync AU and retain the measured XLL acquisition time.
    const auto retry = [&](DtsHdKind kind) {
        DtsHdInput cursor(path, stream, id, kind);
        cursor.next();
        unit.kind = kind;
        return probe_dts_programme(path, api, stream, cursor, unit, id, start, row);
    };
    try {
        if (unit.kind == DtsHdKind::pending_xll || hd.needs_xll_preroll(unit.kind)) {
            start = first_xll_presentation(path, stream, id, unit.kind);
            unit.kind = start.kind;
            unit.split_core |= start.inside_core;
        }
        const auto *profile = probe_dts_programme(path, api, stream, hd, unit, id, start, row);
        if (profile || !can_retry()) return profile;
    } catch (const std::runtime_error &error) {
        if (!can_retry()) throw;
        if (spatial())
            row["dts_spatial_diagnostic"] = error.what();
        else row["dts_extension_diagnostic"] = error.what();
    }
    if (spatial()) {
        if (unit.construction == 17) return retry(DtsHdKind::xll);
        try {
            if (auto *profile = retry(DtsHdKind::ma)) return profile;
        } catch (const std::runtime_error &error) {
            row["dts_extension_diagnostic"] = error.what();
        }
    }
    return retry(DtsHdKind::pending_core);
}

void describe_dts_track(const fs::path &path, const ooa_api_v1 &api, unsigned stream, object &row) {
    try {
        DtsHdInput hd(path, stream);
        const auto first = hd.next();
        const auto unit = dts_hd_unit(first);
        if (!unit.requires_presentation()) {
            describe_dts_programme(path, api, stream, hd, unit, {}, row);
            return;
        }
        row["channels"] = nullptr;
        row["dts_presentation_required"] = true;
        json::array entries;
        const DtsHdProfile *common = nullptr;
        bool heterogeneous = false;
        for (unsigned id = 0; id < unit.presentations; ++id) {
            object entry{{"presentation", id}, {"codec_supported", false}};
            try {
                const auto selected = dts_hd_unit(first, id);
                entry["asset_index"] = selected.asset_index;
                entry["asset_mask"] = selected.asset_mask;
                std::optional<DtsHdInput> cursor;
                if (selected.split_core || selected.kind == DtsHdKind::pending_xll ||
                    selected.kind == DtsHdKind::xll || selected.kind == DtsHdKind::mix) {
                    cursor.emplace(path, stream, id);
                    cursor->next();
                }
                const auto *profile = describe_dts_programme(path, api, stream, cursor ? *cursor : hd, selected, id, entry);
                if (profile) {
                    if (common && common->kind != profile->kind) heterogeneous = true;
                    if (!common || profile == &native_express) common = profile;
                }
            } catch (const std::runtime_error &error) {
                entry["diagnostic"] = object{{"message", error.what()}};
            }
            entries.push_back(std::move(entry));
        }
        row["dts_presentations"] = std::move(entries);
        row["codec_supported"] = common != nullptr;
        if (common && !heterogeneous && common->kind != DtsHdKind::dual_mono)
            row["dts_profile_option"] = std::string("--") + common->option;
    } catch (const std::runtime_error &error) {
        row["diagnostic"] = object{{"message", error.what()}};
    }
}

std::vector<object> tracks(const fs::path &path, const ooa_api_v1& api) {
    std::vector<object> rows;
    const auto input = open_input(path);
    const auto describe = [&](const ooa::container::AudioTrack &track) {
        using ooa::container::Codec;
        const auto *name = ooa::container::codec_name(track);
        const bool dts = track.codec == Codec::dts;
        const bool supported = !track.encrypted && (supported_audio(track) ||
            (track.codec == Codec::truehd && truehd_rate_supported(api, track.sample_rate)));
        rows.push_back({{"type", "track"},
                        {"stream", track.index},
                        {"media_type", track.media_type},
                        {"codec", name ? value(name) : value(nullptr)},
                        {"codec_supported", supported},
                        {"sample_rate", track.sample_rate ? value(track.sample_rate) : value(nullptr)},
                        {"channels", track.channels && !(dts && input.mov()) ? value(track.channels) : value(nullptr)},
                        {"title", track.name.empty() ? value(nullptr) : value(track.name)},
                        {"language", track.language.empty() ? value(nullptr) : value(track.language)},
                        {"default", track.is_default}});
        if (dts && !track.encrypted) describe_dts_track(path, api, track.index, rows.back());
    };
    const auto &file = input.file();
    rows.reserve(file.track_count);
    auto other = file.other_tracks.begin();
    for (const auto &track : file.tracks) {
        while (other != file.other_tracks.end() && other->index < track.index) describe(*other++);
        describe(track);
    }
    while (other != file.other_tracks.end()) describe(*other++);
    return rows;
}
[[noreturn]] void framing_failure(const char *error, std::optional<uint64_t> offset) {
    emit(std::cerr, {{"type", "diagnostic"},
                     {"operation", "programmes"},
                     {"stage", "framing"},
                     {"error", error},
                     {"elementary_offset", offset ? value(*offset) : value(nullptr)}});
    throw std::runtime_error(std::string("first access unit: ") + error +
                             (offset ? " at elementary byte " + std::to_string(*offset) : std::string()));
}
void programmes(const Options &options) try {
    InputFile input(options.input, options.stream);
    const auto info = first_programmes(input.mov(), [&](Packet &packet) { return input.read_demuxed(packet); },
                                       [](ooa_status, const char *error, std::optional<uint64_t> offset) {
                                           framing_failure(error, offset);
                                       });
    for (unsigned id = 0; id < info.independent_substreams; ++id) {
        const auto &programme = info.programmes[id];
        const char *type = programme.stream_type == ooa::Eac3StreamType::ac3_core ? "ac3_core"
                           : programme.stream_type == ooa::Eac3StreamType::converted_from_ac3
                               ? "converted_from_ac3"
                               : "independent";
        emit(std::cout, {{"type", "programme"},
                         {"stream", input.stream().index},
                         {"programme", id},
                         {"stream_type", type},
                         {"dependents", unsigned{programme.dependent_substreams}},
                         {"sample_rate", info.sample_rate_hz},
                         {"observation", "first_access_unit"},
                         {"time_groups", unsigned{info.time_groups}},
                         {"syncframes", info.syncframe_count}});
    }
} catch (const RawHeaderError &error) {
    framing_failure(framing_error_name(error.detail), error.offset);
}
ooa_api_v1 load_api() {
    // The common features work with ABI 1.5. Gate later entries on the returned prefix.
    ooa_api_v1 api{};
    require(ooa_get_api(OOA_ABI_MAJOR, 5, sizeof(api), &api), "ooa_get_api");
    return api;
}
bool has_filter_catalogue(const ooa_api_v1 &api) {
    return api.written_size >= offsetof(ooa_api_v1, binaural_filters) + sizeof(api.binaural_filters) &&
           api.binaural_filters;
}
bool has_adm_transports(const ooa_api_v1 &api) {
    return api.abi_minor >= 52 &&
           api.written_size >= offsetof(ooa_api_v1, adm_file_transports) + sizeof(api.adm_file_transports) &&
           api.adm_file_transports;
}
bool has_adm_multi_transport(const ooa_api_v1 &api) {
    return api.abi_minor >= 53 &&
           api.written_size >= offsetof(ooa_api_v1, adm_serial_read_multi) + sizeof(api.adm_serial_read_multi) &&
           api.adm_reader_open_multi && api.adm_serial_read_multi;
}
// The named filter sets of the library's binaural renderers; null without any.
value binaural_filters(const ooa_api_v1 &api) {
    if (!has_filter_catalogue(api)) return nullptr;
    json::array sets;
    for (uint32_t i = 0, count = 1; i < count; ++i) {
        auto v = sized<ooa_binaural_filters_view>();
        const auto status = api.binaural_filters(i, &v);
        if (status == OOA_UNSUPPORTED) return nullptr;
        require(status, "binaural_filters");
        count = v.count;
        sets.push_back(object{{"name", v.name},
                              {"description", v.description},
                              {"source", v.source},
                              {"sha256", v.sha256},
                              {"sample_rate", v.sample_rate},
                              {"length", v.length},
                              {"ambisonic_order", v.ambisonic_order}});
    }
    return sets;
}
void require_binaural_filters(const ooa_api_v1 &api, const std::string &name) {
    if (name.empty()) return;
    if (!has_filter_catalogue(api)) throw po::error("this libooa does not support named binaural filters");
    for (uint32_t i = 0, count = 1; i < count; ++i) {
        auto v = sized<ooa_binaural_filters_view>();
        require(api.binaural_filters(i, &v), "binaural_filters");
        count = v.count;
        if (name == v.name) return;
    }
    throw po::error("unknown binaural filter set: " + name);
}
object render_profiles(const ooa_api_v1 &api, uint32_t feature) {
    object supported;
    for (const auto &[name, id] : native_profiles) {
        auto query = sized<ooa_capability_query>();
        query.feature = feature;
        query.native_profile_known = 1;
        query.native_profile = id;
        auto info = sized<ooa_capability_info>();
        require(api.query_capability(&query, &info), "query_capability");
        if (info.supported) supported[name] = info.native_render_profile;
    }
    return supported;
}
bool dts_selection_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 11 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_SELECT_OBJECTS);
}
bool dts_uhd_presentation_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 28 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_SELECT_UHD_PRESENTATION);
}
bool dts_source_index_supported(const ooa_api_v1 &api, uint32_t mode) {
    return api.abi_minor >= 26 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, mode);
}
bool dts_new_points_supported(const ooa_api_v1 &api, uint32_t mode) {
    return api.abi_minor >= 29 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, mode);
}
bool dts_bed_order_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 31 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_UHD_BED_MASK_ORDER);
}
bool dts_scale_supported(const ooa_api_v1 &api, uint32_t mode) {
    return api.abi_minor >= 27 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, mode);
}
bool dts_hd_supported(const ooa_api_v1 &api, const DtsHdProfile &profile, uint32_t extra_flags) {
    return api.abi_minor >= profile.abi_minor && supports(api, OOA_CAP_DTS_DECODE, profile.query_flag | extra_flags);
}
bool dts_clone_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 10 && api.dts_clone && supports(api, OOA_CAP_DTS_DECODE, OOA_SCENE_CLONEABLE);
}
bool express_selection_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 24 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_SELECT_EXPRESS_PRESENTATION);
}
bool exss_selection_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 42 && (supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XLL) ||
                                   supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_CORE) ||
                                   supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_EXPRESS));
}
bool scene_adapt_bed_supported(const ooa_api_v1 &api) {
    return api.abi_minor >= 22 && supports(api, OOA_CAP_SCENE_RENDER, OOA_SCENE_ADAPT_BED);
}
#ifdef OOA_CLI_DTS
bool dts_hd_seek_supported(const ooa_api_v1 &api, bool binaural, const DtsHdProfile &profile = hd_objects) {
    const bool core = profile.query_flag == OOA_DTS_NATIVE_CORE && profile.kind != DtsHdKind::objects;
    const bool clone = core || profile.kind == DtsHdKind::xll || profile.kind == DtsHdKind::native_auto;
    const uint32_t flags = clone ? OOA_SCENE_CLONEABLE : 0;
    return api.abi_minor >= 16 && api.renderer_clone && dts_hd_supported(api, profile, flags) &&
           (profile.kind == DtsHdKind::objects ? api.dts_preroll != nullptr : api.dts_clone != nullptr) &&
           supports(api, binaural ? OOA_CAP_SCENE_BINAURAL : OOA_CAP_SCENE_RENDER, OOA_SCENE_CLONEABLE);
}
bool dts_seek_supported(const ooa_api_v1 &api, bool binaural) {
    return api.abi_minor >= 10 && api.dts_clone && api.renderer_clone &&
           supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_SCENE_CLONEABLE) &&
           supports(api, binaural ? OOA_CAP_SCENE_BINAURAL : OOA_CAP_SCENE_RENDER, OOA_SCENE_CLONEABLE);
}
#else
bool dts_hd_seek_supported(const ooa_api_v1 &, bool, const DtsHdProfile & = hd_objects) { return false; }
bool dts_seek_supported(const ooa_api_v1 &, bool) { return false; }
#endif
void capabilities(const ooa_api_v1 &api, bool library_path) {
    // ooa_capability_query features in enum order.
    static const char *names[] = {"decode",        "joc",            "scene_render",  "oamd_render",
                                  "isf",           "realtime",       "iamf_decode",   "oar_render",
                                  "adm_read",      "scene_binaural", "oamd_binaural", "oamd_prepare",
                                  "truehd_decode", "truehd_render",  "truehd_isf",    "truehd_binaural",
                                  "dts_decode",    "dts_fixed_heights", "dts_uhd_objects", "ac4_asf",
                                  "ac4_asf_multichannel", "mpegh_fd", "ac4_asf_seven_channels",
                                  "mpegh_fd_dependent", "ac4_direct_objects", "ac4_oamd",
                                  "mpegh_fd_short", "ac4_ajoc_core", "ac4_ajoc_objects",
                                  "ac4_ajoc_wet", "mpegh_fd_kbd", "mpegh_fd_tns", "ac4_ajoc_rates",
                                  "mpegh_fd_separate", "mpegh_fd_bed", "mpegh_fd_objects",
                                  "ac4_ajoc_adaptive", "ac4_ajoc_adaptive_core", "mpegh_fd_spread",
                                  "ac4_direct_qmf", "mpegh_fd_hoa", "mpegh_fd_element_lengths", "mpegh_fd_mae",
                                  "mpegh_fd_mae_position", "mpegh_fd_mae_downmix", "ac4_oamd_precision",
                                  "ac4_oamd_zones", "mpegh_fd_hoa_higher", "ac4_oamd_divergence",
                                  "mpegh_fd_prediction", "ac4_ajoc_group_timing", "mpegh_fd_hoa_directions",
                                  "ac4_hfr", "ac4_presentation", "ac4_playback", "mpegh_fd_hoa_variable",
                                  "mpegh_fd_hoa_vectors", "ac4_grouped_channels", "ac4_embedded",
                                  "mpegh_fd_hoa_huffman", "ac4_oamd_width", "mpegh_fd_hoa_codebook",
                                  "ac4_oamd_anchors", "mpegh_fd_hoa_spatial_prediction", "dts_uhd_sync",
                                  "ac4_direct_lfe", "ac4_direct_substreams", "truehd_segments",
                                  "mpegh_fd_fdp", "mpegh_fd_bed_downmix", "ac4_ajoc_slots", "ac4_direct_slots",
                                  "ac4_distributed_beds", "ac4_ajoc_substreams", "ac4_ajoc_main", "ac4_main_groups"};
    static_assert(std::size(names) == OOA_CAP_AC4_MAIN_GROUPS + 1);
    object features;
    json::array unrecognized;
    value native_profile, truehd_profile;
    object supported_native, supported_truehd;
    std::string version;
    for (uint32_t i = 0; i < std::size(names); ++i) {
        auto query = sized<ooa_capability_query>();
        query.feature = i;
        auto info = sized<ooa_capability_info>();
        const auto status = api.query_capability(&query, &info);
        if (status == OOA_UNSUPPORTED) {
            features[names[i]] = false;
            unrecognized.emplace_back(names[i]);
            continue;
        }
        require(status, "query_capability");
        features[names[i]] = bool(info.supported);
        version = info.library_version;
        if (info.supported && i == OOA_CAP_OAMD_RENDER) {
            if (info.native_render_profile_known) native_profile = info.native_render_profile;
            supported_native = render_profiles(api, i);
        } else if (info.supported && i == OOA_CAP_TRUEHD_RENDER) {
            if (info.native_render_profile_known) truehd_profile = info.native_render_profile;
            supported_truehd = render_profiles(api, i);
        }
    }
    json::array joc_phase_rates;
    if (features.at("joc").as_bool()) {
        if (api.abi_minor >= 125 && supports(api, OOA_CAP_JOC, OOA_JOC_PHASE_HALF_RATES))
            joc_phase_rates = {16000, 22050, 24000};
        if (api.abi_minor >= 116 && supports(api, OOA_CAP_JOC, OOA_JOC_PHASE_RATES)) {
            joc_phase_rates.emplace_back(32000);
            joc_phase_rates.emplace_back(44100);
        }
        joc_phase_rates.emplace_back(48000);
    }
    json::array rates, fourth_rates, speaker_rates, binaural_input_rates;
    for (const int rate : truehd_fourth_rates) {
        if (truehd_fourth_rate_supported(api, rate)) fourth_rates.emplace_back(rate);
        if (truehd_speaker_rate_supported(api, rate)) speaker_rates.emplace_back(rate);
        if (supports(api, OOA_CAP_TRUEHD_BINAURAL, rate == 48000 ? 0u : OOA_TRUEHD_BINAURAL_96K))
            binaural_input_rates.emplace_back(rate);
    }
    for (const int rate : truehd_rates)
        if (truehd_rate_supported(api, rate)) rates.emplace_back(rate);
    const bool uhd = features.at("dts_uhd_objects").as_bool();
    const bool playback = api.abi_minor >= 38 && uhd;
    const bool scene = features.at("scene_render").as_bool();
    const bool scene_binaural = features.at("scene_binaural").as_bool();
    const bool matrix_timing = has_adm_matrix_timing(api) && features.at("adm_read").as_bool();
    object report = {{"type", "capabilities"},
                     {"joc_phase_rates", std::move(joc_phase_rates)},
                     {"truehd_compatibility_rates", std::move(rates)},
                     {"truehd_fourth_rates", std::move(fourth_rates)},
                     {"truehd_speaker_rates", std::move(speaker_rates)},
                     {"truehd_binaural_input_rates", std::move(binaural_input_rates)},
                     {"truehd_external_filters", api.abi_minor >= 134 &&
                          supports(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_EXTERNAL_FILTERS)},
                     {"mpegh_fd_oam_reuse", api.abi_minor >= 112 &&
                         supports(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_REUSE)},
                     {"iamf_headphone_layers", api.abi_minor >= 130 &&
                         supports(api, OOA_CAP_IAMF_DECODE, OOA_IAMF_HEADPHONE_LAYERS)},
                     {"oar_external_filters", api.abi_minor >= 131 &&
                         supports(api, OOA_CAP_OAR_RENDER, OOA_OAR_EXTERNAL_FILTERS)},
                     {"oar_extended_targets", api.abi_minor >= 119 &&
                         supports(api, OOA_CAP_OAR_RENDER, OOA_OAR_EXTENDED_TARGETS)},
                     {"mpegh_fd_downmix_eq", api.abi_minor >= 120 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_DOWNMIX_EQ)},
                     {"mpegh_fd_active_downmix", api.abi_minor >= 124 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_ACTIVE_DOWNMIX)},
                     {"mpegh_fd_mae_hoa", api.abi_minor >= 133 &&
                         supports(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_MAE)},
                     {"mpegh_fd_object_hoa", api.abi_minor >= 132 &&
                         supports(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_OBJECTS)},
                     {"mpegh_fd_bed_hoa", api.abi_minor >= 131 &&
                         supports(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_BED)},
                     {"mpegh_fd_bed_groups", api.abi_minor >= 129 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_GROUPS)},
                     {"mpegh_fd_object_bed_groups", api.abi_minor >= 129 &&
                         supports(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_BED_GROUPS)},
                     {"mpegh_fd_mae_downmix_matrix", api.abi_minor >= 130 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_MAE)},
                     {"mpegh_fd_group_downmix", api.abi_minor >= 127 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_GROUP_DOWNMIX)},
                     {"mpegh_fd_oam_preroll", api.abi_minor >= 125 &&
                         supports(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PREROLL)},
                     {"ac4_oamd_layout_trim", api.abi_minor >= 125 &&
                         supports(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_LAYOUT_TRIM)},
                     {"ac4_oamd_balance", api.abi_minor >= 130 &&
                         supports(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_BALANCE)},
                     {"ac4_oamd_screen_trim", api.abi_minor >= 129 &&
                         supports(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_SCREEN_TRIM)},
                     {"ac4_oamd_snap_trim", api.abi_minor >= 127 &&
                         supports(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ZONES)},
                     {"ac4_oamd_trim", api.abi_minor >= 124 &&
                         supports(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_TRIM)},
                     {"ac4_oamd_warp", api.abi_minor >= 123 &&
                         supports(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_WARP)},
                     {"mpegh_fd_oam_at_end", api.abi_minor >= 123 &&
                         supports(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_METADATA_AT_END)},
                     {"mpegh_fd_hoa_variable_at_end", api.abi_minor >= 128 &&
                         supports(api, OOA_CAP_MPEGH_FD_HOA_VARIABLE, OOA_MPEGH_FD_METADATA_AT_END)},
                     {"mpegh_fd_hoa_at_end", api.abi_minor >= 123 &&
                         supports(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_METADATA_AT_END)},
                     {"mpegh_fd_fixed_spread_refresh", api.abi_minor >= 122 &&
                         supports(api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_FIXED_SPREAD_REFRESH)},
                     {"mpegh_fd_spread_priority", api.abi_minor >= 121 &&
                         supports(api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_OAM_PRIORITY)},
                     {"mpegh_fd_group_spread", api.abi_minor >= 118 &&
                         supports(api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_GROUP_SPREAD)},
                     {"mpegh_fd_oam_groups", api.abi_minor >= 117 &&
                         supports(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_GROUPS)},
                     {"mpegh_fd_oam_priority", api.abi_minor >= 115 &&
                         supports(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PRIORITY)},
                     {"mpegh_fd_bed_22_2", api.abi_minor >= 111 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_22_2)},
                     {"mpegh_fd_bed_22_2_indexed", api.abi_minor >= 113 &&
                         supports(api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_22_2_INDEXED)},
                     {"mpegh_fd_baseline", api.abi_minor >= 126 &&
                         supports(api, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_BASELINE)},
                     {"mpegh_fd_earcon", api.abi_minor >= 113 &&
                         supports(api, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_EARCON)},
                     {"scene_adapt_bed", scene_adapt_bed_supported(api)},
                     {"psr_5_1", api.abi_minor >= psr_5_1.abi_minor && scene},
                     {"psr_auto", api.abi_minor >= psr_auto.abi_minor && scene},
                     {"psr_extent", api.abi_minor >= 56 && scene},
                     {"frame_render_query", api.abi_minor >= 135 && api.query_frame_render != nullptr},
                     {"scene_custom_array", api.abi_minor >= 135 && scene_adapt_bed_supported(api)},
                     {"ac4_main_dual_lfe", api.abi_minor >= 135 &&
                         supports(api, OOA_CAP_AC4_AJOC_MAIN, OOA_AC4_DIRECT_DUAL_LFE)},
                     {"ac4_direct_dual_lfe", api.abi_minor >= 115 &&
                         supports(api, OOA_CAP_AC4_DIRECT_LFE, OOA_AC4_DIRECT_DUAL_LFE)},
                     {"ac4_direct_wide_objects", api.abi_minor >= 119 &&
                         supports(api, OOA_CAP_AC4_DIRECT_SLOTS, OOA_AC4_WIDE_OBJECTS)},
                     {"ac4_ajoc_wide_objects", api.abi_minor >= 119 &&
                         supports(api, OOA_CAP_AC4_AJOC_SLOTS, OOA_AC4_WIDE_OBJECTS)},
                     {"ac4_direct_object_substreams",
                      !features.at("ac4_direct_objects").as_bool()    ? "unavailable"
                      : features.at("ac4_direct_substreams").as_bool() ? "multiple"
                                                                       : "single"},
                     {"hoa_nfc", api.abi_minor >= 54 && scene},
                     {"hoa_nfc_binaural", api.abi_minor >= 54 && scene_binaural},
                     {"adm_allocentric", api.abi_minor >= adm_allocentric.abi_minor && scene},
                     {"adm_allocentric_binaural", api.abi_minor >= adm_allocentric.abi_minor && scene_binaural},
                     {"adm_allocentric_direct", api.abi_minor >= adm_direct.abi_minor && scene},
                     {"adm_allocentric_direct_binaural", api.abi_minor >= adm_direct.abi_minor && scene_binaural},
                     {"scene_binaural_pose_clone", api.abi_minor >= 97 && api.renderer_clone &&
                          supports(api, OOA_CAP_SCENE_BINAURAL, OOA_RENDER_CLONE_HEAD_POSES)},
                     {"adm_matrix", has_adm_matrix(api) && features.at("adm_read").as_bool()},
                     {"adm_matrix_timing", matrix_timing},
                     {"adm_matrix_chain", api.abi_minor >= 56 && matrix_timing},
                     {"adm_matrix_dynamic", has_adm_matrix_dynamic(api) && features.at("adm_read").as_bool()},
                     {"adm_object_controls", has_adm_object_controls(api)},
                     {"adm_matrix_controls", api.abi_minor >= 58 && features.at("adm_read").as_bool()},
                     {"adm_matrix_fir", api.abi_minor >= 59 && features.at("adm_read").as_bool()},
                     {"adm_serial_fir", api.abi_minor >= 60 && features.at("adm_read").as_bool() &&
                                        api.written_size >= offsetof(ooa_api_v1, adm_serial_finish) +
                                                                sizeof(api.adm_serial_finish) &&
                                        api.adm_serial_write && api.adm_serial_write_multi &&
                                        api.adm_serial_pull && api.adm_serial_finish},
                     {"adm_sxml", api.abi_minor >= 51 && features.at("adm_read").as_bool()},
                     {"adm_transports", has_adm_transports(api) && features.at("adm_read").as_bool()},
                     {"adm_multi_transport", has_adm_multi_transport(api) && features.at("adm_read").as_bool()},
                     {"adm_xml_gzip", api.abi_minor >= 51 && supports(api, OOA_CAP_ADM_READ, OOA_ADM_XML_GZIP)},
                     {"adm_serial_read", api.abi_minor >= 50 && features.at("adm_read").as_bool() &&
                                         api.written_size >= offsetof(ooa_api_v1, adm_serial_chunk_element) +
                                                                 sizeof(api.adm_serial_chunk_element) &&
                                         api.adm_serial_chunk_element},
                     {"dts_hd_expanded_sources", dts_hd_expanded_sources(api)},
                     {"dts_uhd_object_selection", dts_selection_supported(api)},
                     {"dts_uhd_presentation_selection", dts_uhd_presentation_supported(api)},
                     {"dts_uhd_hoa", api.abi_minor >= 30 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_UHD_HOA)},
                     {"dts_uhd_bed_mask_order", dts_bed_order_supported(api)},
                     {"dts_uhd_rem", api.abi_minor >= 31 && supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_UHD_REM)},
                     {"dts_uhd_rem_smoothing", api.abi_minor >= 32 &&
                                               supports(api, OOA_CAP_DTS_UHD_OBJECTS,
                                                        OOA_DTS_UHD_REM | OOA_LAYOUT_MIX_SMOOTHING)},
                     {"dts_uhd_point_rem", api.abi_minor >= 33 &&
                                           supports(api, OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_UHD_REM | OOA_POINT_LAYOUT_MIXES)},
                     {"dts_uhd_point_controls", api.abi_minor >= 34 && uhd},
                     {"dts_uhd_point_geometry", api.abi_minor >= 35 && uhd},
                     {"dts_uhd_object_metadata", api.abi_minor >= 36 && uhd},
                     {"dts_uhd_adjustments", api.abi_minor >= 36 && uhd},
                     {"dts_uhd_static_metadata", api.abi_minor >= 37 && uhd},
                     {"dts_uhd_pbr", api.abi_minor >= 39 && uhd},
                     {"dts_uhd_playback", playback && scene},
                     {"dts_uhd_playback_binaural", playback && scene_binaural},
                     {"dts_uhd_source_index", dts_source_index_supported(api, OOA_DTS_UHD_INDEX_LAST) &&
                                              dts_source_index_supported(api, OOA_DTS_UHD_INDEX_COUNT)},
                     {"dts_uhd_new_points", dts_new_points_supported(api, OOA_DTS_UHD_NEW_POINT_DEFAULTS) &&
                                            dts_new_points_supported(api, OOA_DTS_UHD_NEW_POINT_START)},
                     {"dts_uhd_presentation_scale", dts_scale_supported(api, OOA_DTS_UHD_SCALE_TABLE_25) &&
                                                   dts_scale_supported(api, OOA_DTS_UHD_SCALE_TEXT_19)},
                     {"dts_native_auto", dts_hd_supported(api, native_auto)},
                     {"dts_native_auto_clone", dts_hd_supported(api, native_auto, OOA_SCENE_CLONEABLE)},
                     {"dts_native_auto_seek", dts_hd_seek_supported(api, false, native_auto)},
                     {"dts_native_auto_binaural_seek", dts_hd_seek_supported(api, true, native_auto)},
                     {"dts_native_core", dts_hd_supported(api, native_core)},
                     {"dts_native_dual_mono", dts_hd_supported(api, mono_a)},
                     {"dts_native_core_termination", api.abi_minor >= 41 && dts_hd_supported(api, native_core)},
                     {"dts_native_core_seek", dts_hd_seek_supported(api, false, native_core)},
                     {"dts_native_core_binaural_seek", dts_hd_seek_supported(api, true, native_core)},
                     {"dts_native_vq", api.abi_minor >= 18 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_VQ)},
                     {"dts_native_xll_core_double_rate", api.abi_minor >= 96 &&
                          supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE)},
                     {"dts_native_x96", api.abi_minor >= 19 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_X96)},
                     {"dts_native_xch", api.abi_minor >= 19 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XCH)},
                     {"dts_native_hra", api.abi_minor >= 20 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_HRA)},
                     {"dts_native_express", dts_hd_supported(api, native_express)},
                     {"dts_express_lfe_bits", api.abi_minor >= 128 && dts_hd_supported(api, native_express)},
                     {"dts_native_express_stereo", dts_hd_supported(api, express_stereo)},
                     {"dts_express_presentation_selection", express_selection_supported(api)},
                     {"dts_exss_presentation_selection", exss_selection_supported(api)},
                     {"dts_exss_core_span", api.abi_minor >= 46 && dts_hd_supported(api, native_core)},
                     {"dts_exss_core_alignment", api.abi_minor >= 47 && dts_hd_supported(api, native_core)},
                     {"dts_exss_core_spatial", api.abi_minor >= 48 && dts_hd_supported(api, native_core)},
                     {"dts_native_exss_mix", dts_hd_supported(api, native_mix)},
                     {"dts_exss_mix_drc", api.abi_minor >= 44 && dts_hd_supported(api, native_mix)},
                     {"dts_exss_mix_xll", api.abi_minor >= 45 && dts_hd_supported(api, native_mix)},
                     {"dts_exss_mix_resample", dts_exss_mix_resample(api)},
                     {"dts_native_exss_mix_seek", dts_hd_seek_supported(api, false, native_mix)},
                     {"dts_native_exss_mix_binaural_seek", dts_hd_seek_supported(api, true, native_mix)},
                     {"dts_native_xll", dts_hd_supported(api, native_xll)},
                     {"dts_native_xll_clone", dts_hd_supported(api, native_xll, OOA_SCENE_CLONEABLE)},
                     {"dts_native_ace", api.abi_minor >= 23 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE)},
                     {"dts_native_ace_envelope_v1", api.abi_minor >= 98 &&
                         supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE | OOA_DTS_ACE_ENVELOPE_V1)},
                     {"dts_native_ace_partial_order", api.abi_minor >= 95 &&
                         supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE)},
                     {"dts_native_ace_channel_mask", api.abi_minor >= 81 &&
                         supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE)},
                     {"dts_native_ace_rem", api.abi_minor >= 67 && supports(api, OOA_CAP_DTS_DECODE,
                                                      OOA_DTS_NATIVE_ACE | OOA_DTS_UHD_REM)},
                     {"dts_native_ace_clone", api.abi_minor >= 23 && supports(api, OOA_CAP_DTS_DECODE,
                                                        OOA_DTS_NATIVE_ACE | OOA_SCENE_CLONEABLE)},
                     {"dts_clone", dts_clone_supported(api)},
                     {"dts_native_clone", api.abi_minor >= 18 && supports(api, OOA_CAP_DTS_DECODE,
                                                                         OOA_DTS_NATIVE_CORE | OOA_SCENE_CLONEABLE)},
                     {"dts_native_hra_seek", dts_hd_seek_supported(api, false, native_hra)},
                     {"dts_native_hra_binaural_seek", dts_hd_seek_supported(api, true, native_hra)},
                     {"dts_native_express_seek", dts_hd_seek_supported(api, false, native_express)},
                     {"dts_native_express_binaural_seek", dts_hd_seek_supported(api, true, native_express)},
                     {"dts_native_express_stereo_seek", dts_hd_seek_supported(api, false, express_stereo)},
                     {"dts_native_express_stereo_binaural_seek", dts_hd_seek_supported(api, true, express_stereo)},
                     {"dts_native_xll_seek", dts_hd_seek_supported(api, false, native_xll)},
                     {"dts_native_xll_binaural_seek", dts_hd_seek_supported(api, true, native_xll)},
                     {"dts_native_xll_core_seek", dts_hd_seek_supported(api, false, native_ma)},
                     {"dts_native_xll_core_binaural_seek", dts_hd_seek_supported(api, true, native_ma)},
                     {"dts_native_fixed_heights_seek", dts_hd_seek_supported(api, false, native_heights)},
                     {"dts_native_fixed_heights_binaural_seek", dts_hd_seek_supported(api, true, native_heights)},
                     {"dts_native_hd_seek", dts_hd_seek_supported(api, false, native_objects)},
                     {"dts_native_hd_binaural_seek", dts_hd_seek_supported(api, true, native_objects)},
                     {"dts_hd_seek", dts_hd_seek_supported(api, false)},
                     {"dts_hd_binaural_seek", dts_hd_seek_supported(api, true)},
                     {"dts_uhd_seek", dts_seek_supported(api, false)},
                     {"dts_uhd_binaural_seek", dts_seek_supported(api, true)},
                     {"truehd_binaural_seek", supports(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_CLONEABLE)},
                     {"truehd_binaural_head_poses", api.abi_minor >= 106 && api.truehd_add_head_pose &&
                          supports(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_CLONE_HEAD_POSES)},
                     {"abi_major", api.abi_major},
                     {"abi_minor", api.abi_minor},
                     {"library_version", version},
                     {"native_render_profile", std::move(native_profile)},
                     {"native_render_profiles", std::move(supported_native)},
                     {"truehd_render_profile", std::move(truehd_profile)},
                     {"truehd_render_profiles", std::move(supported_truehd)},
                     {"features", features},
                     {"unrecognized_features", std::move(unrecognized)},
                     {"binaural_filters", binaural_filters(api)},
#ifdef OOA_CLI_IAMF
                     {"iamf", iamf_capabilities()}};
#else
                     {"iamf", nullptr}};
#endif
#ifdef OOA_CLI_MYSOFA
    report["cli_truehd_sofa"] = report.at("truehd_external_filters").as_bool();
#else
    report["cli_truehd_sofa"] = false;
#endif
    for (const auto &profile : dts_hd_profiles) report[profile.codec] = dts_hd_supported(api, profile);
    if (library_path) {
        const auto *path = ooa_loaded_library(&api);
        if (!path) throw std::runtime_error("could not locate the loaded libooa");
        report["library_path"] = path;
    }
    emit(std::cout, std::move(report));
}
class Consumer {
  public:
    Consumer(const ooa_api_v1 &api, const Options &options)
        : api_(api), options_(options), renderer_(nullptr, api.renderer_destroy),
          decoder_(nullptr, api.decoder_destroy) {
        inspect_ = options.command == "inspect";
        render_ = options.command == "render";
        check_ = options.command == "check";
        if (!options.output.empty()) {
            outputs_ = std::make_unique<Outputs>(options.output, options.overwrite);
            const auto path = inspect_ ? options.output : options.output + ".jsonl";
            file_.exceptions(std::ios::badbit | std::ios::failbit);
            file_.open(stage(path));
            report_ = &file_;
        }
    }

    void run_dts_scene(const DtsTrack *track, uint32_t movie_clock, DtsHdInput *hd) {
        if (options_.dts.exports_slices()) {
#ifdef OOA_CLI_DTS
            render_dts_ranges(api_, hd, options_.input, track, movie_clock, options_.dts, options_.target,
                              options_.binaural_filters, stage(options_.output), *report_);
            publish();
            return;
#else
            throw std::runtime_error("DTS ranges require OOA_BUILD_STREAMS=ON");
#endif
        }
        if (track) {
            movie_.emplace(dts_timeline(*track, movie_clock));
            packets_ = track->samples.size();
        } else if (hd && render_) {
            movie_ = hd->container().dts_placements(options_.dts.xll_start.samples);
        }
        read_dts_scene(api_, options_.input, epoch_, track, options_.dts,
                       [&](const ooa_frame *frame, const ooa_frame_info &info, object row) {
            if (!frames_) {
                auto input = dts_input(track, options_.dts, info.sample_rate, hd);
                if (options_.dts.hd_file) {
                    const auto cut = hd_file_window(options_.dts.file_presentation(), info.sample_rate);
                    cuts_.set({cut});
                }
                if (const auto lookahead = row.if_contains("exss_mix_lookahead_samples"))
                    input["exss_mix_lookahead_samples"] = *lookahead;
                emit(*report_, std::move(input));
                if (render_) configure_renderer(info.profile, info.sample_rate);
            }
            if (hd) {
                if (!movie_ && !placements_) cuts_.set(hd->windows());
                packets_ = hd->packet_count();
            }
            output(frame, info, std::move(row), {}, !track && !hd && !options_.dts.hd_file);
        }, hd);
        finish();
    }

    int run(InputFile &input) {
        const auto intent = inspect_ ? OOA_INSPECT : (options_.base ? OOA_BASE_AUDIO : OOA_COMPLETE_SCENE);
        const auto cfg = eac3_decoder_config(input, epoch_, options_.programme.value_or(0), intent);
        ooa_decoder *decoder = nullptr;
        require(api_.decoder_create(&cfg, &decoder), "decoder_create");
        decoder_.reset(decoder);
        const auto &s = input.stream();
        if (input.mov()) {
            movie_rate_ = s.sample_rate;
            if (const auto *plan = input.placements()) movie_.emplace(*plan);
        }
        const auto clock = input.time_base();
        object header{
            {"type", "input"},
            {"format", input.format()},
            {"stream", s.index},
            {"programme", cfg.presentation_source_id},
            {"intent", cfg.intent},
            {"mode", cfg.input_mode},
            {"byte_coordinates",
             input.raw() || input.mov() ? "file_or_elementary_if_unavailable" : "elementary"},
            {"time_base", json::array{clock.num, clock.den}},
            {"frame_origin_ticks", input.frame_origin_ticks()},
            {"start", input.raw() ? value(nullptr) : timestamp(input.start())},
            {"duration", input.raw() ? value(nullptr) : timestamp(input.duration())},
            {"initial_padding", input.initial_padding()},
            {"trailing_padding", 0},
            {"author_content_extent", "unknown"}};
        if (check_) {
            header["scope"] = "cold_per_frame";
            header["render_mode"] = options_.prepare ? "prepare" : "process";
            header["target"] = options_.target;
            header["requested_profile"] = options_.native_profile ? value(*options_.native_profile) : value(nullptr);
            if (!options_.binaural_filters.empty()) header["binaural_filters"] = options_.binaural_filters;
        } else {
            header["export_extent"] = input.raw() ? "decoded_including_filter_preroll_and_tail"
                                                   : "container_packet_intersections";
        }
        emit(*report_, std::move(header));

        Packet packet;
        PacketSamples samples;
        while (input.read(packet, samples))
            push(input, packet, samples);
        fail(api_.decoder_finish(decoder_.get()), false, "decoder_finish");
        if (receive(input.raw()) != OOA_END) throw std::runtime_error("decoder requested input after finish");
        finish();
        return rejected_ || unknown_ ? 3 : 0;
    }

  private:
    void finish() {
        finish_segment();
        if (frames_ == 0) throw std::runtime_error("input produced no frames");
        if (check_) {
            emit(*report_, {{"type", "end"}, {"frames", frames_}, {"yes", frames_ - rejected_ - unknown_},
                            {"no", rejected_}, {"unknown", unknown_}});
            return;
        }
        emit(*report_, {{"type", "end"},
                        {"frames", frames_},
                        {"packets", options_.dts_scene && !packets_ ? value(nullptr) : value(packets_)},
                        {"segments", segments_},
                        {"exported_samples", exported_}});
        if (outputs_) publish();
    }
    void publish() {
        file_.close();
        outputs_->publish();
    }

    const ooa_api_v1 &api_;
    const Options &options_;
    std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)> renderer_;
    std::unique_ptr<ooa_decoder, decltype(ooa_api_v1::decoder_destroy)> decoder_;
    std::unique_ptr<Outputs> outputs_;
    std::ofstream file_;
    std::ostream *report_{&std::cout};
    std::unique_ptr<WaveFile> wave_;
    ContainerCuts cuts_;
    uint32_t movie_rate_{};
    std::optional<ooa::mp4::PcmTimeline> movie_;
    std::optional<ooa::mp4::PcmEdits> placements_;
    int64_t edit_silence_{};
    uint64_t epoch_{1}, config_{}, packets_{}, frames_{}, segments_{}, exported_{}, elementary_{};
    fs::path segment_;
    bool inspect_{}, render_{}, check_{};
    uint64_t rejected_{}, unknown_{};
    json::array speakers_;
    std::vector<uint32_t> roles_;
    RenderBuffer pcm_;
    PcmSelection selected_;

    fs::path stage(const fs::path &path) {
        if (fs::exists(path) && (fs::equivalent(path, options_.input) ||
                                 (!options_.layout_file.empty() && fs::equivalent(path, options_.layout_file)) ||
                                 (!options_.dts.ranges_file.empty() && fs::equivalent(path, options_.dts.ranges_file)) ||
                                 (!options_.dts.branch_path.empty() && fs::equivalent(path, options_.dts.branch_path))))
            throw std::runtime_error("output aliases input");
        return outputs_->stage(path);
    }
    void fail(ooa_status status, bool renderer, const char *name, const ooa_frame_info *source = nullptr) {
        if (status == OOA_OK) return;
        auto d = sized<ooa_diagnostic>();
        auto result = renderer ? api_.renderer_diagnostic(renderer_.get(), &d)
                               : api_.decoder_diagnostic(decoder_.get(), &d);
        if (result == OOA_OK) {
            // The decoder frame retains elementary offsets. Use the
            // selected file sample's coordinates when reporting its render.
            if (source && options_.dts_scene && d.byte_known && source->source_known)
                d.source_byte_offset = source->source_byte_offset;
            auto row = diagnostic(d);
            row["operation"] = name;
            emit(std::cerr, std::move(row));
        }
        require(status, name);
    }
    json::array write_pending(std::span<const Plane> planes, int64_t start, uint32_t count) {
        json::array slices;
        if (placements_) {
            // Compensate delay relative to the first delivered AU, after
            // any XLL preroll. Report source positions on the media clock.
            const auto first = options_.dts.xll_start.samples;
            const auto skip = static_cast<uint32_t>(std::clamp<int64_t>(first - start, 0, count));
            placements_->write(count - skip, [&](int64_t destination, int64_t offset, int64_t length) {
                slices.push_back(object{{"source_sample", start + skip + offset}, {"output_sample", destination},
                                        {"samples", length}});
                wave_->position(destination);
                wave_->append(planes, static_cast<uint32_t>(skip + offset), static_cast<uint32_t>(length));
            });
            return slices;
        }
        selected_.deliver(start, count, [&](int64_t source, uint32_t offset, uint32_t length) {
            slices.push_back(object{{"source_sample", source}, {"output_sample", wave_->samples()}, {"samples", length}});
            wave_->append(planes, offset, length);
            exported_ += length;
        });
        return slices;
    }
    void finish_segment() {
        if (renderer_) {
            pcm_.drain(api_, renderer_.get(), static_cast<uint32_t>(speakers_.size()),
                       [&](ooa_status status, const char *name) { fail(status, true, name); },
                       [&](const ooa_render_result &tail) {
                emit(*report_, {{"type", "tail"},
                                {"start_sample", tail.start_sample},
                                {"samples", tail.output_frames},
                                {"delay_samples", tail.delay_samples},
                                {"written", write_pending(pcm_.planes(), tail.start_sample - tail.delay_samples,
                                                          tail.output_frames)}});
            });
            selected_.finish();
            renderer_.reset();
        }
        if (wave_) {
            if (placements_) {
                const auto total = placements_->finish();
                if (wave_->samples() != total) throw std::runtime_error("incomplete MP4 movie timeline");
                wave_->position(total);
                exported_ += total;
            }
            wave_->close();
            object end{{"type", "segment_end"}, {"file", segment_.filename().string()}, {"samples", wave_->samples()}};
            if (placements_) end["silence_samples"] = edit_silence_;
            emit(*report_, std::move(end));
            wave_.reset();
        }
    }
    void configure() {
        auto c = sized<ooa_stream_config>();
        fail(api_.decoder_pending_config(decoder_.get(), &c), false, "decoder_pending_config");
        if (movie_rate_ && c.sample_rate != movie_rate_)
            throw std::runtime_error("audio sample rate differs from MP4 sample entry");
        if (config_ && (movie_ || placements_))
            throw std::runtime_error("audio configuration changed during MP4 edit playback");
        finish_segment();
        if (config_) ++epoch_;
        config_ = c.config_id;
        auto accepted = configuration(c, epoch_);
        speakers_ = speaker_list(c.speakers);
        roles_.clear();
        if (render_) {
            configure_renderer(c.profile, c.sample_rate);
        } else if (options_.base) {
            for (auto &s : speakers_)
                roles_.push_back(static_cast<uint32_t>(s.as_object().at("role").to_number<uint64_t>()));
        } else
            speakers_.clear();
        fail(api_.decoder_accept_config(decoder_.get(), config_, epoch_), false, "decoder_accept_config");
        emit(*report_, std::move(accepted));
    }
    std::pair<ooa_render_config, uint32_t> render_config(uint32_t profile, uint32_t sample_rate) const {
        auto rc = sized<ooa_render_config>();
        options_.dts.configure_renderer(rc);
        rc.epoch = epoch_;
        rc.profile = profile;
        rc.native_profile_known = options_.native_profile.has_value();
        rc.native_profile = options_.native_profile.value_or(0);
        rc.sample_rate = sample_rate;
        uint32_t channels;
        if (options_.custom_speakers.empty()) {
            std::tie(rc.layout, channels) = targets.at(options_.target);
        } else {
            rc.layout = OOA_LAYOUT_CUSTOM;
            rc.speakers = polar_speakers(options_.custom_speakers);
            channels = rc.speakers.count;
        }
        if (rc.layout == OOA_BINAURAL) rc.binaural_filters = options_.binaural_filters.c_str();
        return {rc, channels};
    }
    void configure_renderer(uint32_t profile, uint32_t sample_rate) {
        const auto [rc, channels] = render_config(profile, sample_rate);
        if (rc.layout == OOA_BINAURAL && sample_rate != 48000)
            throw std::runtime_error("binaural rendering takes 48 kHz; this stream has " +
                                     std::to_string(sample_rate) + " Hz");
        ooa_renderer *r = nullptr;
        require(api_.renderer_create(&rc, &r), "renderer_create");
        renderer_.reset(r);
        speakers_.clear();
        for (uint32_t i = 0; i < channels; ++i) {
            if (rc.layout == OOA_BINAURAL) {
                speakers_.push_back(ear(i));
                continue;
            }
            auto v = sized<ooa_speaker_view>();
            fail(api_.renderer_speaker(r, i, &v), true, "renderer_speaker");
            speakers_.push_back(speaker(v.speaker));
            roles_.push_back(v.speaker.role);
        }
    }
    void check_frame(const ooa_frame *frame, const ooa_frame_info &info) {
        const auto rc = render_config(info.profile, info.sample_rate).first;
        auto query = sized<ooa_frame_render_query>();
        query.mode = options_.prepare ? OOA_TRY_PREPARE : OOA_TRY_PROCESS;
        query.render = &rc;
        auto result = sized<ooa_frame_render_info>();
        const auto status = api_.query_frame_render(frame, &query, &result);
        if (status != OOA_OK) {
            emit(std::cerr, {{"type", "diagnostic"}, {"operation", "query_frame_render"}, {"status", status},
                             {"config", info.config_id}, {"start_sample", info.start_sample}});
            require(status, "query_frame_render");
        }
        ++frames_;
        const bool yes = result.support == OOA_SUPPORT_YES;
        const bool no = result.support == OOA_SUPPORT_NO;
        if (no) ++rejected_;
        else if (!yes) ++unknown_;
        emit(*report_, {{"type", "check"},
                        {"config", info.config_id},
                        {"au", info.source_known ? value(info.access_unit) : value(nullptr)},
                        {"start_sample", info.start_sample},
                        {"sample_count", info.sample_count},
                        {"filter_tail", bool(info.filter_tail)},
                        {"support", yes ? "yes" : no ? "no" : "unknown"},
                        {"status", result.status},
                        {"stage", result.stage},
                        {"detail", result.detail},
                        {"element", result.element_known ? value(result.element_index) : value(nullptr)},
                        {"slot", result.slot_known ? value(result.slot_index) : value(nullptr)},
                        {"native_issue", result.issue_known ? value(result.native_issue) : value(nullptr)},
                        {"native_profile", result.native_profile_known ? value(result.native_profile) : value(nullptr)},
                        {"channels", yes ? value(result.channel_count) : value(nullptr)},
                        {"delay_samples", yes ? value(result.delay_samples) : value(nullptr)}});
    }
    ooa_status receive(bool raw_input) {
        for (;;) {
            ooa_frame *raw = nullptr;
            auto status = api_.decoder_receive(decoder_.get(), &raw);
            if (status == OOA_NEED_INPUT || status == OOA_END) return status;
            if (status == OOA_CONFIG_CHANGED) {
                configure();
                continue;
            }
            fail(status, false, "decoder_receive");
            std::unique_ptr<ooa_frame, decltype(api_.frame_release)> frame(raw, api_.frame_release);
            auto info = sized<ooa_frame_info>();
            require(api_.frame_info(frame.get(), &info), "frame_info");
            if (check_) {
                check_frame(frame.get(), info);
                continue;
            }
            std::vector<Plane> planes;
            auto row = frame_metadata(api_, frame.get(), info, planes);
            output(frame.get(), info, std::move(row), planes, raw_input);
        }
    }
    void push(const InputFile &input, const Packet &p, const PacketSamples &samples) {
        Eac3Packet packet;
        packet.prepare(input, p, samples, cuts_, elementary_);
        if (!check_)
            emit(*report_, {{"type", "packet"},
                            {"index", packets_++},
                            {"bytes", p.bytes.size()},
                            {"file_position", input.matroska() ? p.info.block_offset : p.info.offset},
                            {"elementary_offset", elementary_},
                            {"source_offset_is_file", packet.file_offset},
                            {"file_position_is_payload", !input.matroska()},
                            {"start_sample", packet.sample_begin ? value(*packet.sample_begin) : value(nullptr)},
                            {"sample_count", input.raw() ? value(nullptr) : value(samples.count)},
                            {"pts", timestamp(packet.pts)},
                            {"dts", timestamp(packet.dts)},
                            {"duration_ticks", p.info.duration ? value(p.info.duration) : value(nullptr)},
                            {"discard", packet.discard},
                            {"skip_samples", packet.leading},
                            {"discard_padding", packet.trailing}});
        while (!packet.done()) {
            const auto in = packet.chunk(epoch_, input.frame_origin_ticks());
            uint64_t consumed = 0;
            auto status = api_.decoder_push(decoder_.get(), &in, &consumed);
            if (status != OOA_NEED_OUTPUT && status != OOA_NEED_INPUT) fail(status, false, "decoder_push");
            packet.advance(in, consumed, status);
            receive(input.raw());
        }
        elementary_ += p.bytes.size();
    }
    void output(const ooa_frame *frame, const ooa_frame_info &info, object row, std::span<const Plane> planes,
                bool raw_input) {
        ++frames_;
        if (inspect_) {
            emit(*report_, std::move(row));
            return;
        }
        auto start = info.start_sample;
        auto count = info.sample_count;
        auto valid = info.codec_valid;
        uint32_t delay = 0;
        if (render_) {
            const auto rr = pcm_.render(api_, renderer_.get(), frame, static_cast<uint32_t>(speakers_.size()), count,
                                        [&](ooa_status status, const char *name) { fail(status, true, name, &info); });
            planes = pcm_.planes();
            start = rr.start_sample;
            count = rr.output_frames;
            valid = rr.codec_valid;
            delay = rr.delay_samples;
            if (options_.dts.playback_enabled()) row["dts_playback"] = dts_playback_report(rr);
            row["render"] = object{{"start_sample", start},
                                   {"native_profile", rr.native_profile_known ? value(rr.native_profile) : value(nullptr)},
                                   {"output_frames", count},
                                   {"codec_valid", valid_range(valid)},
                                   {"delay_samples", rr.delay_samples},
                                   {"filter_tail", bool(rr.filter_tail)}};
        }
        if (!wave_) {
            segment_ = options_.output;
            if (segments_++)
                segment_ = segment_.parent_path() / (segment_.stem().string() + ".config-" +
                                                     std::to_string(config_) + segment_.extension().string());
            const auto mask = ordered_mask(roles_);
            wave_ = std::make_unique<WaveFile>(stage(segment_), info.sample_rate,
                                               static_cast<int>(planes.size()), mask);
            if (movie_) {
                movie_->visit([](int64_t, Window) {}, [&](int64_t at, int64_t length) {
                    wave_->position(at);
                    wave_->silence(length);
                    edit_silence_ += length;
                });
                placements_.emplace(std::move(*movie_));
                movie_.reset();
            }
            object segment{{"type", "segment"},
                           {"config", options_.dts_scene ? value(nullptr) : value(config_)},
                           {"file", segment_.filename().string()},
                           {"channels", planes.size()},
                           {"rate", info.sample_rate},
                           {"wave_mask", planes.size() > 2 || info.sample_rate > 48000 ? mask : 0},
                           {"speakers", speakers_},
                           {"signal_ids", render_ ? value(nullptr) : row.at("signal_ids")},
                           {"target", render_ ? value(options_.target) : value(nullptr)}};
            if (render_ && (options_.dts_scene || options_.target == "binaural" || !options_.custom_speakers.empty()))
                segment["render_profile"] = info.profile == OOA_SCENE_PROFILE ? "scene" : "oamd";
            if (options_.dts.adapt_bed) segment["adapt_bed"] = true;
            if (options_.target == "binaural") {
                segment["virtual_layout"] = info.profile == OOA_SCENE_PROFILE ? "9.1.6" : "7.1.4";
                segment["binaural_filters"] = options_.binaural_filters;
                segment["delay_samples"] = delay;
                segment["delay_compensated"] = true;
            }
            emit(*report_, std::move(segment));
        }
        if (!placements_) selected_.select(cuts_, raw_input, start, count, valid);
        row["written"] = write_pending(planes, start - delay, count);
        emit(*report_, std::move(row));
    }
};
int run_eac3(const ooa_api_v1 &api, Options &options) try {
    eac3_programme(options);
    const bool check = options.command == "check";
    if (check && (api.abi_minor < 135 ||
                  api.written_size < offsetof(ooa_api_v1, query_frame_render) + sizeof(api.query_frame_render) ||
                  !api.query_frame_render))
        throw std::runtime_error("check requires libooa ABI 1.135 with query_frame_render");
    if (options.target == "binaural") {
        if (options.base) throw po::error("E-AC-3 binaural rendering requires a JOC scene; omit --base");
        if (!check && (!supports(api, OOA_CAP_OAMD_BINAURAL) || !supports(api, OOA_CAP_JOC)))
            throw std::runtime_error("this libooa lacks JOC decoding or OAMD binaural rendering");
        require_binaural_filters(api, options.binaural_filters);
        if (options.binaural_filters.empty()) options.binaural_filters = "oar-ambient";
    }
    InputFile input(options.input, options.stream);
    return Consumer(api, options).run(input);
} catch (const InputError &e) {
    if (options.command != "check") throw;
    emit(std::cerr, {{"type", "diagnostic"}, {"operation", "check"}, {"stage", e.stage}, {"status", e.status},
                     {"offset", e.offset ? value(*e.offset) : value(nullptr)}, {"message", e.what()}});
    return 1;
}
bool is_iamf_mp4(const fs::path &path) {
#ifdef OOA_CLI_IAMF
    return iamf_mp4(path);
#else
    (void)path;
    return false;
#endif
}
// A .dtshd programme can choose its profile after argument parsing.
void validate_dts_controls(const DtsOptions &dts) {
    if (dts.start_at_xll && (!dts.hd || !supports_xll_start(dts.hd->kind)))
        throw po::error("--dts-start-at-xll requires --dts-native-auto, --dts-native-xll-core, --dts-native-fixed-heights, "
                        "--dts-native-objects, --dts-hd-mode1, --dts-hd-objects or --dts-native-mix");
    if (dts.mix_drc_percent && (!dts.hd || dts.hd->kind != DtsHdKind::mix))
        throw po::error("--dts-mix-drc requires a DTS-HD mix programme");
}

void reject_dts_options(const DtsOptions &options) {
    validate_dts_controls(options);
    if (!options.ranges_file.empty()) throw po::error("--ranges requires a DTS track");
    if (!options.branch_path.empty()) throw po::error("--branch-path requires a .dtshd file");
    if (options.adapt_bed) throw po::error("--adapt-bed requires a DTS track");
}
void reject_truehd_options(const Options &options) {
    if (options.assume_au_offset) throw po::error("--assume-au-offset applies to TrueHD rendering");
    if (options.evolution_clock) throw po::error("--evolution-clock requires TrueHD rendering");
    if (!options.truehd_head_poses.empty()) throw po::error("--head-poses requires TrueHD binaural rendering");
    if (!options.truehd_sofa.empty()) throw po::error("--binaural-sofa requires TrueHD binaural rendering");
}
int run_iamf(const Options &options) {
    reject_dts_options(options.dts);
    if (options.segment) throw po::error("--segment applies to Matroska TrueHD tracks");
    reject_truehd_options(options);
    if (options.programme_text) throw po::error("--programme selects an E-AC-3 programme; use --presentation for IAMF");
    if (options.command == "decode") throw po::error("decode applies to E-AC-3; render or inspect an IAMF file");
    if (options.base || options.native_profile)
        throw po::error("--base, --native-profile and --layout-file are incompatible with IAMF input");
#ifdef OOA_CLI_IAMF
    if (options.command == "render" && !iamf_target(options.target))
        throw po::error("unsupported IAMF output target: " + options.target);
    if (!options.binaural_filters.empty()) {
        require_binaural_filters(load_api(), options.binaural_filters);
    }
    const IamfRequest request{options.command, options.input,         options.output, options.target,
                              options.presentation, options.stream, options.overwrite, options.binaural_filters,
                              options.iamf_movie};
    if (options.command == "tracks")
        for (auto &row : iamf_tracks(options.input)) emit(std::cout, std::move(row));
    else if (options.command == "programmes")
        iamf_presentations(request);
    else
        iamf_consume(request);
    return 0;
#else
    throw std::runtime_error("this ooa build has no IAMF support (configure with OOA_OAR_PREFIX and OOA_IAMF_PREFIX)");
#endif
}
bool supports(const ooa_api_v1 &api, uint32_t feature, uint32_t required_flags) {
    auto query = sized<ooa_capability_query>();
    query.feature = feature;
    query.required_flags = required_flags;
    auto info = sized<ooa_capability_info>();
    const auto status = api.query_capability(&query, &info);
    if (status == OOA_UNSUPPORTED) return false;
    require(status, "query_capability");
    return info.supported;
}
int run_dts_scene(const ooa_api_v1 &api, Options &options, const DtsMovie *movie = nullptr) {
    if (movie && !movie->message.empty()) throw std::runtime_error(movie->message);
    if (options.command != "inspect" && options.command != "render")
        throw po::error("use inspect or render for DTS scenes");
    bool container = false;
    if (!options.dts.hd_file) validate_dts_controls(options.dts);
    if (options.dts.hd && !options.dts.hd_file) {
        std::ifstream file(options.input, std::ios::binary);
        if (!file) throw std::runtime_error("cannot open DTS-HD input");
        container = TimedAudioInput::recognizes(file);
#ifdef OOA_CLI_DTS
        if (!container && options.dts.hd->kind == DtsHdKind::mix && !options.dts.start_at_xll) {
            DtsRawInput raw(file);
            if (dts_hd_unit(raw.next().unit, options.dts.exss_presentation).needs_mix_preroll(options.input, {}))
                throw std::runtime_error("this mix needs XLL preroll; use --dts-start-at-xll");
        }
#endif
    }
    if ((!movie && !container && options.stream.value_or(0)) || options.programme_text || options.presentation || options.segment ||
        !options.complementary.empty())
        throw po::error("use --stream for DTS tracks (0 for raw input) and DTS-specific options for presentations");
    reject_truehd_options(options);
    if (options.base || options.native_profile)
        throw po::error("DTS scenes use the scene renderer without native OAMD options");
    const auto *track = movie ? &dts_track(*movie, options.stream) : nullptr;
    if (track && track->full_channel && !options.dts.ace) options.dts.ace.emplace();
    if (const auto *hd = options.dts.hd) {
        if (!dts_hd_supported(api, *hd))
            throw std::runtime_error(std::string("--") + hd->option + " requires libooa ABI 1." +
                                     std::to_string(hd->abi_minor) + " with the " + hd->name + " decoder");
        if (options.dts.exss_presentation) {
            if (hd->kind == DtsHdKind::express) {
                if (!express_selection_supported(api))
                    throw std::runtime_error("DTS Express presentation selection requires libooa ABI 1.24");
            } else if (api.abi_minor < 42)
                throw std::runtime_error("native DTS-HD presentation selection requires libooa ABI 1.42");
        }
    } else if (options.dts.ace) {
        if (api.abi_minor < 23 || !supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE))
            throw std::runtime_error("--dts-native-ace requires the native ACE decoder");
        const auto& ace = *options.dts.ace;
        if (options.dts.ace_spectral_profile && (api.abi_minor < 98 ||
            !supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE | options.dts.ace_spectral_profile)))
            throw std::runtime_error("ACE envelope_v1 requires libooa ABI 1.98");
        if (api.abi_minor < 95 && std::ranges::count(ace.source_roles, OOA_DTS_ACE_UNKNOWN_ROLE))
            throw std::runtime_error("partial --dts-ace-order requires libooa ABI 1.95");
        if (track && api.abi_minor < 81)
            throw std::runtime_error("ACE MP4 channel masks require libooa ABI 1.81");
        if (options.dts.bed_order && (api.abi_minor < 67 ||
            !supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE | OOA_DTS_UHD_REM)))
            throw std::runtime_error("ACE REM row order requires libooa ABI 1.67");
        if (options.dts.playback_enabled() && api.abi_minor < 38)
            throw std::runtime_error("DTS playback levels require libooa ABI 1.38");
    } else {
        if (api.written_size < offsetof(ooa_api_v1, dts_frame_info) + sizeof(api.dts_frame_info))
            throw std::runtime_error("DTS-UHD requires libooa ABI 1.8");
        if (!supports(api, OOA_CAP_DTS_UHD_OBJECTS))
            throw std::runtime_error("this libooa has no DTS-UHD XLL scene decoder (OOA_BUILD_STREAMS=ON)");
        if (const auto *panner = options.dts.panner; panner && api.abi_minor < panner->abi_minor)
            throw std::runtime_error(std::string("--dts-panner ") + panner->name + " requires libooa ABI 1." +
                                     std::to_string(panner->abi_minor));
        if (options.dts.playback_enabled() && api.abi_minor < 38)
            throw std::runtime_error("--dts-target-loudness and --dts-drc require libooa ABI 1.38");
        if (!options.dts.adjustments.empty() && api.abi_minor < 36)
            throw std::runtime_error("--dts-adjust requires libooa ABI 1.36 with DTS-UHD object adjustments");
        if (!options.dts.object_ids.empty() && !dts_selection_supported(api))
            throw std::runtime_error("--dts-object requires libooa ABI 1.11 with DTS-UHD object selection");
        if (options.dts.uhd_presentation && !dts_uhd_presentation_supported(api))
            throw std::runtime_error("--dts-uhd-presentation requires libooa ABI 1.28 with DTS-UHD presentation selection");
        if (options.dts.source_index && !dts_source_index_supported(api, options.dts.source_index))
            throw std::runtime_error("manual --dts-source-index requires libooa ABI 1.26 with DTS-UHD source indexing");
        if (options.dts.new_points && !dts_new_points_supported(api, options.dts.new_points))
            throw std::runtime_error("explicit --dts-new-points requires libooa ABI 1.29 with DTS-UHD point registration");
        if (options.dts.bed_order && !dts_bed_order_supported(api))
            throw std::runtime_error("--dts-bed-order mask requires libooa ABI 1.31 with DTS-UHD bed ordering");
        if (options.dts.screen_mode != OOA_ADM_SCREEN_DEFAULT && api.abi_minor < 35)
            throw std::runtime_error("--dts-screen requires libooa ABI 1.35 with DTS-UHD point geometry");
        if (options.dts.scale && !dts_scale_supported(api, options.dts.scale))
            throw std::runtime_error("explicit --dts-scale mapping requires libooa ABI 1.27 with DTS-UHD presentation scales");
    }
    if (options.command == "render" && !supports(api, OOA_CAP_SCENE_RENDER))
        throw std::runtime_error("DTS rendering requires the scene renderer (OOA_LIBEAR_PREFIX)");
    if (options.dts.adapt_bed && !scene_adapt_bed_supported(api))
        throw std::runtime_error("--adapt-bed requires libooa ABI 1.22 with speaker bed adaptation");
    if (options.target == "binaural") {
        if (!supports(api, OOA_CAP_SCENE_BINAURAL))
            throw std::runtime_error("this libooa has no scene binaural renderer");
        require_binaural_filters(api, options.binaural_filters);
        if (options.binaural_filters.empty()) options.binaural_filters = "oar-ambient";
    }
    if (options.dts.exports_slices()) {
        const bool ears = options.target == "binaural";
        if (options.dts.hd && !dts_hd_seek_supported(api, ears, *options.dts.hd))
            throw std::runtime_error("DTS-HD ranges require a seekable reader and cloneable scene rendering");
        if (options.dts.ace &&
            (!supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE | OOA_SCENE_CLONEABLE) ||
             !supports(api, ears ? OOA_CAP_SCENE_BINAURAL : OOA_CAP_SCENE_RENDER, OOA_SCENE_CLONEABLE)))
            throw std::runtime_error("ACE ranges require cloneable decoding and scene rendering");
        if (!options.dts.hd && !options.dts.ace && !dts_seek_supported(api, ears))
            throw std::runtime_error("DTS-UHD ranges require libooa ABI 1.10 with cloneable scene rendering");
    }
    options.dts_scene = true;
    std::optional<DtsHdInput> hd;
    if (container) hd.emplace(options.input, options.stream, options.dts.exss_presentation, options.dts.hd->kind);
    const bool mix = options.dts.hd && options.dts.hd->kind == DtsHdKind::mix;
    if (mix && options.dts.start_at_xll && api.abi_minor < 45)
        throw std::runtime_error("--dts-start-at-xll with --dts-native-mix requires libooa ABI 1.45");
    if (!options.dts.hd_file && (options.dts.start_at_xll || (hd && hd->needs_xll_preroll(options.dts.hd->kind)))) {
        const auto stream = hd ? std::optional(hd->container().stream_index()) : std::nullopt;
        const auto start = first_xll_presentation(options.input, stream, options.dts.exss_presentation,
                                                  options.dts.hd->kind);
        if (options.dts.start_at_xll || hd->needs_xll_preroll(options.dts.hd->kind, &start)) {
            if (start.audible && !options.dts.start_at_xll)
                throw std::runtime_error("this presentation needs XLL preroll; use --dts-start-at-xll to omit the "
                                         "initial " + std::to_string(start.samples) + " samples");
            options.dts.xll_start = start;
        }
    }
    Consumer(api, options).run_dts_scene(track, movie ? movie->movie_timescale : 0, hd ? &*hd : nullptr);
    return 0;
}
#ifdef OOA_CLI_DTS
// Resolve the decoder and preroll independently for each AUPR-HDR. The
// physical AU sequence is shared, but its presentation clocks may differ.
DtsHdUnit prepare_hd_file(const fs::path &path, DtsOptions &dts, std::span<const uint8_t> first, bool catalogue) {
    auto unit = dts.select_hd_file(first);
    DtsXllStart start{};
    if (!dts.hd) {
        auto kind = unit.kind;
        if (kind == DtsHdKind::pending_core)
            kind = first_core_format(path, {}, dts.exss_presentation).kind;
        if (kind == DtsHdKind::pending_xll) {
            start = first_xll_presentation(path, {}, dts.exss_presentation, kind);
            kind = start.kind;
        }
        if (kind == DtsHdKind::dual_mono && !catalogue)
            throw po::error("select --dts-native-mono-a or --dts-native-mono-b");
        for (const auto &profile : dts_hd_profiles) {
            if (profile.kind == kind && profile.presentation >= OOA_DTS_NATIVE_CORE_V1) {
                dts.hd = &profile;
                break;
            }
        }
        if (!dts.hd) throw std::runtime_error("unsupported DTS-HD file presentation");
    }
    validate_dts_controls(dts);
    dts.prepare_hd_file(path, unit, dts.hd->kind, catalogue, start);
    return unit;
}

object describe_hd_file(const ooa_api_v1 &api, const fs::path &path, std::span<const uint8_t> first,
                        DtsOptions dts, unsigned id) {
    const auto &timing = dts.hd_file->presentations[id];
    object row{{"presentation", id}, {"sample_rate", timing.rate}, {"container_sample_rate", timing.rate},
               {"original_samples", timing.samples}, {"encoder_delay", timing.delay},
               {"channels", nullptr}, {"codec_supported", false}};
    if (timing.name) row["name"] = *timing.name;
    else row["name"] = nullptr;
    if (dts.hd_file->count > 1) dts.exss_presentation = id;
    try {
        const auto unit = prepare_hd_file(path, dts, first, true);
        if (unit.requires_presentation()) {
            row["asset_index"] = unit.asset_index;
            row["asset_mask"] = unit.asset_mask;
        }
        if (dts.hd->kind == DtsHdKind::express)
            probe_express(path, api, nullptr, dts, &row);
        else if (dts_hd_supported(api, *dts.hd)) {
            const auto probe = read_dts_scene(api, path, 1, nullptr, dts, {});
            describe_dts_probe(api, dts, unit, probe, row);
        }
    } catch (const std::runtime_error &error) {
        row["diagnostic"] = object{{"message", error.what()}};
    }
    return row;
}

// BRANCHPT of ATSC A/103 Annex E Table E.20, one row per entry and
// presentation. The table row tells an absent table from an empty one.
int hd_file_markers(const Options &options) {
    if (!fs::is_regular_file(options.input)) throw std::runtime_error("expected a local DTS-HD file");
    std::ifstream file(options.input, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + options.input);
    std::vector<ooa::dts::HdBranchPoint> points;
    const auto hd = ooa::dts::read_hd_file(file, &points);
    if (!hd) throw po::error("markers applies to .dtshd files");
    std::vector<unsigned> ids;
    if (options.presentation) {
        if (*options.presentation >= hd->count)
            throw po::error("--presentation is outside the DTS-HD file directory");
        ids.push_back(*options.presentation);
    } else if (options.presentation_name) {
        ids = ooa::dts::hd_file_presentations_named(*hd, *options.presentation_name);
        if (ids.empty()) throw po::error("no DTS-HD presentation named " + *options.presentation_name);
    } else {
        for (unsigned p = 0; p < hd->count; ++p) ids.push_back(p);
    }
    // Check the presentation directory against the first AU as in programmes.
    DtsRawInput(file, hd).next();
    // All presentation clocks increase with frame number. Order once, using
    // the table position to break ties, then project onto each selected clock.
    std::ranges::sort(points);
    std::size_t frames{};
    for (std::size_t i = 0; i < points.size(); ++i)
        if (!i || points[i - 1].frame != points[i].frame) ++frames;
    emit(std::cout, object{{"type", "marker_table"}, {"kind", "branch_point"}, {"present", hd->branch_table},
                           {"entries", points.size()}, {"frames", frames}});
    constexpr std::array placements{"leading_trim", "audio", "end", "trailing_trim"};
    for (const auto id : ids) {
        const auto &timing = hd->presentations[id];
        for (const auto &point : points) {
            const auto marker = ooa::dts::hd_file_marker(timing, point);
            if (marker.sample < options.from_sample) continue;
            if (marker.sample >= options.to_sample) break;
            object row{{"type", "marker"}, {"kind", "branch_point"}, {"presentation", id},
                       {"entry", marker.point.entry}, {"frame", marker.point.frame},
                       {"sample", marker.sample}, {"sample_rate", timing.rate},
                       {"placement", placements[static_cast<std::size_t>(marker.placement)]}};
            if (timing.name) row["name"] = *timing.name;
            else row["name"] = nullptr;
            emit(std::cout, std::move(row));
        }
    }
    return 0;
}

std::optional<int> dispatch_hd_file(const ooa_api_v1 &api, Options &options) {
    if (!fs::is_regular_file(options.input)) return {};
    std::ifstream file(options.input, std::ios::binary);
    if (!file) return {};
    auto &dts = options.dts;
    std::vector<ooa::dts::HdBranchPoint> points;
    dts.hd_file = ooa::dts::read_hd_file(file, dts.branch_path.empty() ? nullptr : &points);
    if (!dts.hd_file) return {};
    if (options.stream.value_or(0)) throw po::error("a .dtshd file has one track, --stream 0");
    const auto count = dts.hd_file->count;
    DtsRawInput raw(file, dts.hd_file);
    const auto first = raw.next();
    if (options.command != "tracks" && options.command != "programmes") {
        if (options.presentation) {
            if (dts.hd) throw po::error("DTS-HD --presentation requires a native decoder");
            dts.exss_presentation = *options.presentation;
            options.presentation.reset();
        }
        if (count > 1 && !dts.exss_presentation)
            throw po::error("select a DTS-HD programme with --presentation N");
        if (dts.exss_presentation.value_or(0) >= count)
            throw po::error("--presentation is outside the DTS-HD file directory");
        const bool automatic = !dts.hd;
        prepare_hd_file(options.input, dts, first.unit, false);
        if (automatic && dts.hd->kind == DtsHdKind::express) {
            if (const auto *profile = probe_express(options.input, api, nullptr, dts, nullptr))
                dts.hd = profile;
        }
        // Keep the table in entry order and out of decoder probe copies.
        dts.branch_points = std::move(points);
        return run_dts_scene(api, options);
    }

    object track{{"type", "track"}, {"stream", 0}, {"media_type", "audio"}, {"format", "dtshd"},
                 {"codec", "dts"}, {"default", true}};
    json::array entries;
    bool supported = false;
    for (unsigned id = 0; id < count; ++id) {
        auto row = describe_hd_file(api, options.input, first.unit, dts, id);
        if (options.command == "programmes") {
            row["type"] = "programme";
            row["stream"] = 0;
            emit(std::cout, std::move(row));
        } else if (count == 1) {
            track.insert(row.begin(), row.end());
        } else {
            supported |= row.at("codec_supported").as_bool();
            entries.push_back(std::move(row));
        }
    }
    if (options.command == "tracks") {
        if (count > 1) {
            track["channels"] = nullptr;
            track["sample_rate"] = nullptr;
            track["codec_supported"] = supported;
            track["dts_presentation_required"] = true;
            track["dts_presentations"] = std::move(entries);
        }
        emit(std::cout, std::move(track));
    }
    return 0;
}
#endif

// Both native readers use the order of tracks in moov. Reuse the entry
// directory for dispatch before asking any decoder to open the selected track.
std::optional<int> dispatch_native(const ooa_api_v1 &api, Options &options) {
#ifdef OOA_CLI_DTS
    if (options.dts.hd || !options.dts_scene)
        if (auto result = dispatch_hd_file(api, options)) return result;
#endif
    if (!options.dts.branch_path.empty()) throw po::error("--branch-path requires a .dtshd file");
    if (options.dts.hd) return run_dts_scene(api, options);
    if (const auto type = raw_dts_uhd(options.input)) {
        if (options.uhd_type == ooa::dts::UhdTrackType::automatic && *type == ooa::dts::UhdTrackType::ace)
            options.dts.ace.emplace();
        return run_dts_scene(api, options);
    }
    if (!options.dts_scene && is_iamf(options.input)) return run_iamf(options);
    const auto movie = dts_movie(options.input, options.uhd_type);
    if (options.dts.panner && !movie.uhd_entry_seen)
        throw po::error("--dts-panner requires a DTS-UHD input");
    if (options.dts_scene) return run_dts_scene(api, options, movie.uhd_entry_seen ? &movie : nullptr);
    if (movie.all_tracks.empty()) {
        if (movie.uhd_entry_seen) throw std::runtime_error(movie.message);
        if (is_iamf_mp4(options.input)) return run_iamf(options);
        return {};
    }
    const auto contains = [&](std::string_view entry) {
        return std::ranges::any_of(movie.all_tracks, [&](const auto &t) {
            return std::ranges::find(t.sample_entries, entry) != t.sample_entries.end();
        });
    };
    if (options.stream && *options.stream < movie.all_tracks.size() && movie.all_tracks[*options.stream].uhd)
        return run_dts_scene(api, options, &movie);
#ifdef OOA_CLI_IAMF
    if (contains("iamf")) {
        if (movie.uhd_entry_seen && options.command == "tracks") {
            dts_tracks(api, options.input, movie, iamf_tracks(options.input));
            return 0;
        }
        return run_iamf(options);
    }
#endif
    if (!movie.uhd_entry_seen || options.stream) return {};
    if (options.command == "tracks") {
        std::vector<object> other;
        // Keep the UHD directory even if the general reader cannot index
        // another track in this movie.
        try {
            other = tracks(options.input, api);
        } catch (const std::runtime_error &) {
        }
        dts_tracks(api, options.input, movie, other);
        return 0;
    }
    if (contains("ac-3") || contains("ec-3") || contains("mlpa")) return {};
    return run_dts_scene(api, options, &movie);
}

int run_truehd(const ooa_api_v1& api, const Options& options, TruehdSource source) {
    if (options.programme_text || options.presentation || !options.complementary.empty())
        throw po::error("TrueHD selects a track with --stream");
    if (options.base && options.command == "render")
        throw po::error("TrueHD render uses presentation 3; use decode --base for compatibility PCM");
    auto config = sized<ooa_truehd_config>();
    config.presentation = options.base ? OOA_TRUEHD_EIGHT : OOA_TRUEHD_FOURTH;
    if (options.command == "render") {
        if (options.custom_speakers.empty()) {
            config.layout = targets.at(options.target).first;
        } else {
            if (api.abi_minor < 107) throw std::runtime_error("TrueHD --layout-file requires libooa ABI 1.107");
            config.layout = OOA_TRUEHD_CUSTOM;
            config.speakers = polar_speakers(options.custom_speakers);
        }
        config.native_profile_known = options.native_profile.has_value();
        config.native_profile = options.native_profile.value_or(0);
        config.binaural_filters = options.binaural_filters.empty() ? nullptr : options.binaural_filters.c_str();
        config.assume_au_offset = options.assume_au_offset;
        config.required_flags = options.evolution_clock;
    }
    truehd_consume(api, {options.command, options.input, options.output, options.target, options.layout_file,
                         options.truehd_head_poses, options.truehd_sofa, options.stream, options.segment,
                         options.overwrite, config}, source);
    return 0;
}
int run_adm(const ooa_api_v1 &api, const Options &options) {
    if (options.presentation) throw po::error("--presentation selects an IAMF mix presentation; use --programme for ADM");
    if (options.stream) throw po::error("an ADM file has no container streams to select; use --programme for ADM");
    if (options.command == "decode") throw po::error("decode applies to E-AC-3; render or inspect an ADM file");
    if (options.base || options.native_profile)
        throw po::error("--base, --native-profile and --layout-file are incompatible with ADM input");
    if (options.adm_inputs.size() > 1 && !has_adm_multi_transport(api))
        throw std::runtime_error("--adm-input requires libooa ABI 1.53 with multi-transport ADM support");
    if ((options.command == "transports" || options.adm_inputs.size() == 1) && !has_adm_transports(api))
        throw std::runtime_error("transports and --adm-transport require libooa ABI 1.52 with adm_file_transports");
#ifdef OOA_CLI_ADM
    if (!supports(api, OOA_CAP_ADM_READ))
        throw std::runtime_error("this libooa has no ADM reader (configure with OOA_ADM_PREFIX and OOA_BW64_PREFIX)");
    if (!options.adm_object_controls.empty() && !has_adm_object_controls(api))
        throw std::runtime_error("--adm-control requires libooa ABI 1.117 with ADM object controls");
    if (options.adm_xml && api.abi_minor < 51)
        throw std::runtime_error("--adm-xml requires libooa ABI 1.51");
    if ((options.adm_matrix_controls.flags & OOA_ADM_MATRIX_FIR) && api.abi_minor < 59)
        throw std::runtime_error("--adm-matrix-fir requires libooa ABI 1.59");
    if (options.adm_matrix_controls.flags && api.abi_minor < 58)
        throw std::runtime_error("--adm-matrix-controls and --adm-matrix-var require libooa ABI 1.58");
    const auto &cartesian = options.adm_cartesian ? *options.adm_cartesian : adm_polar;
    if (api.abi_minor < cartesian.abi_minor)
        throw std::runtime_error(std::string("--adm-cartesian ") + cartesian.name + " requires libooa ABI 1." +
                                 std::to_string(cartesian.abi_minor));
    if (options.hoa_playback_distance_m && api.abi_minor < 54)
        throw std::runtime_error("--hoa-playback-distance requires libooa ABI 1.54");
    if (options.command == "render" && !supports(api, OOA_CAP_SCENE_RENDER))
        throw std::runtime_error("this libooa has no scene renderer for ADM content (configure with OOA_LIBEAR_PREFIX)");
    if (options.target == "binaural" && !supports(api, OOA_CAP_SCENE_BINAURAL))
        throw std::runtime_error("this libooa renders no ADM content binaurally (configure with OOA_OAR_PREFIX and "
                                 "OOA_IAMF_PREFIX)");
    require_binaural_filters(api, options.binaural_filters);
    AdmRequest request{options.command, options.output, options.target, options.adm_inputs, options.programme_text,
                       options.overwrite, options.complementary, options.binaural_filters, options.adm_xml,
                       options.hoa_playback_distance_m, cartesian, options.adm_matrix_controls, options.adm_object_controls};
    if (request.inputs.empty()) request.inputs.push_back({options.input, std::nullopt});
    if (options.command == "transports")
        adm_transports(api, request);
    else if (options.command == "tracks")
        adm_tracks(api, request);
    else if (options.command == "programmes")
        adm_programmes(api, request);
    else
        adm_consume(api, request);
    return 0;
#else
    throw std::runtime_error("this libooa has no ADM reader (configure with OOA_ADM_PREFIX and OOA_BW64_PREFIX)");
#endif
}
} // namespace cli
int ooa_files_main(int argc, char **argv) {
    using namespace cli;
    if (argc < 2 || std::string_view(argv[1]) == "--help" ||
        (argc == 3 && std::string_view(argv[2]) == "--help")) {
        if (argc == 3 && std::string_view(argv[1]) == "check") check_usage();
        else usage();
        return argc < 2 ? 2 : 0;
    }
    try {
        auto options = parse(argc, argv);
        if (options.command == "markers") {
#ifdef OOA_CLI_DTS
            return hd_file_markers(options);
#else
            throw std::runtime_error("this ooa was built without DTS file support");
#endif
        }
        const auto api = load_api();
        // Check only AC-3/E-AC-3 carriers. Use InputFile's track selection even in mixed-codec containers.
        if (options.command == "check") return run_eac3(api, options);
        if (api.abi_minor < 92 && (options.target == "7.1.6" || options.target == "9.1.4"))
            throw std::runtime_error("--target " + options.target + " requires libooa ABI 1.92");
        if (options.command == "transports") return run_adm(api, options);
        const bool adm_requested = options.adm_xml || options.hoa_playback_distance_m || options.adm_cartesian ||
                                   options.adm_matrix_controls.flags || !options.adm_object_controls.empty();
        if (options.iamf_movie) {
#ifdef OOA_CLI_IAMF
            if (adm_requested || options.dts_scene || !is_iamf_mp4(options.input))
                throw po::error("--timeline movie requires an IAMF track in MP4");
#endif
            return run_iamf(options);
        }
#ifdef OOA_CLI_IAMF
        // Keep OAR-only layouts out of the generic speaker target table.
        if (options.command == "render" && options.layout_file.empty() && !targets.contains(options.target)) {
            if (adm_requested || options.dts_scene || !(is_iamf(options.input) || is_iamf_mp4(options.input)))
                throw po::error("--target " + options.target + " requires IAMF input");
            return run_iamf(options);
        }
#endif
        if (!options.input.empty()) {
            if (adm_requested) {
                if (options.dts_scene || !adm_wave(options.input)) {
                    if (!options.adm_object_controls.empty()) throw po::error("--adm-control requires ADM input");
                    if (options.adm_matrix_controls.flags & OOA_ADM_MATRIX_FIR)
                        throw po::error("--adm-matrix-fir requires ADM input");
                    if (options.adm_matrix_controls.flags)
                        throw po::error("--adm-matrix-controls and --adm-matrix-var require ADM input");
                    if (options.adm_cartesian) throw po::error("--adm-cartesian requires ADM input");
                    if (options.hoa_playback_distance_m) throw po::error("--hoa-playback-distance requires ADM input");
                    throw po::error(options.adm_inputs.empty() ? "--adm-xml requires ADM input"
                                                               : "--adm-transport requires ADM input");
                }
            } else if (auto result = dispatch_native(api, options)) return *result;
            reject_dts_options(options.dts);
            const auto source = adm_requested ? TruehdSource::other
                : truehd_source(options.input, options.stream, options.command == "tracks",
                                supports(api, OOA_CAP_TRUEHD_DECODE));
            if (options.segment && source != TruehdSource::container)
                throw po::error("--segment applies to Matroska TrueHD tracks");
            if (source != TruehdSource::other) return run_truehd(api, options, source);
            reject_truehd_options(options);
        }
        if (adm_requested || (!options.input.empty() && adm_wave(options.input))) return run_adm(api, options);
        if (!options.complementary.empty()) throw po::error("--complementary applies to ADM input");
        if (options.presentation) throw po::error("--presentation selects a mix presentation of an IAMF file");
        if (options.command == "tracks") {
            for (auto &row : tracks(options.input, api)) emit(std::cout, std::move(row));
            return 0;
        }
        if (options.command == "programmes") {
            programmes(options);
            return 0;
        }
        if (options.command != "capabilities") return run_eac3(api, options);
        capabilities(api, options.library_path);
        return 0;
    } catch (const boost::program_options::error &e) {
        std::cerr << e.what() << '\n';
        return 2;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
