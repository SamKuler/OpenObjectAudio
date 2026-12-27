// SPDX-License-Identifier: Apache-2.0
#include "fixtures/ffmpeg/dependent_frame.hpp"
#include "fixtures/iamf_mp4.hpp"
#include "fixtures/iamf_scalable.hpp"
#include "../src/cli/metadata.hpp"
#ifdef OOA_TEST_ETSI_HEADER
#include <ooa/emdf.hpp>
#include <ooa/joc_decoder.hpp>
#include <ooa/oamd.hpp>
#include OOA_TEST_ETSI_HEADER
#endif
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string_view>
#include <variant>

static void write_frame(std::ostream &out, const std::vector<uint8_t> &bytes) {
    out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

static void set_programme(std::vector<uint8_t> &bytes, unsigned id) {
    eac3_fixture::write(bytes, 18, 3, id);
    eac3_fixture::update_crc(bytes);
}

static void write_programmes(std::ostream &out) {
    // Equal coding and timing, with a distinct first mantissa in each programme.
    constexpr std::array mantissas{2048u, 8192u, 9216u, 10240u, 11264u, 12288u, 13312u, 16384u};
    const std::array<std::optional<uint8_t>, 2> extra{};
    for (auto blocks : {1, 2, 3, 1, 2, 3}) {
        for (std::size_t i = 0; i < mantissas.size(); ++i) {
            auto frame = eac3_fixture::channel_frame(1, false, mantissas[i], false, {}, {},
                                                      {std::span(extra).first(blocks - 1)});
            set_programme(frame, i);
            write_frame(out, frame);
        }
    }
}

static void write_multi_dependent(std::ostream &out, std::optional<unsigned> donor = {}) {
    struct Source {
        unsigned acmod;
        bool lfe;
        uint16_t map;
        unsigned mantissa;
    };
    // I1, then D0…D7. The first two dependents replace L/R; the others add positions.
    constexpr std::array sources{
        Source{7, true, 0, 2048},     Source{1, false, 0x8000, 6144}, Source{1, false, 0x2000, 7168},
        Source{2, false, 0x0200, 8192}, Source{2, false, 0x0400, 9216}, Source{1, false, 0x0100, 10240},
        Source{1, false, 0x0080, 11264}, Source{2, false, 0x0010, 12288}, Source{2, false, 0x0004, 13312},
    };
    const std::array<std::optional<uint8_t>, 2> extra{};
    for (unsigned group = 0; group < 4; ++group) {
        const auto encode = [&](unsigned index, bool multiplexed) {
            const auto &s = sources.at(index);
            const bool dependent = multiplexed && index > 0;
            return eac3_fixture::channel_frame(
                s.acmod, s.lfe, s.mantissa + group * 64, dependent, s.map, {},
                {.later_dynrng = extra,
                 .substream_id = multiplexed ? (dependent ? index - 1 : 1u) : 0u,
                 .last_dependent = index + 1 == sources.size()});
        };
        if (donor) {
            write_frame(out, encode(*donor, false));
            continue;
        }
        write_frame(out, eac3_fixture::channel_frame(1, false, 4096, false, {}, {}, {.later_dynrng = extra}));
        for (unsigned index = 0; index < sources.size(); ++index)
            write_frame(out, encode(index, true));
    }
}

static void write_motion(std::ostream &output) {
    ooa_api_v1 api{};
    cli::require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
    const float pcm[]{1, -1};
    const ooa_plane_desc plane{sizeof(plane), 7, pcm, 1};
    const ooa_motion motion{sizeof(motion), OOA_PHYSICAL_LINEAR, 0, 1, {{-1, 1, 0}, 0.25}, {{1, 1, 0}, 0.75}};
    auto object = cli::sized<ooa_element_desc>();
    object.kind = OOA_OBJECT;
    object.element_id = 3;
    object.signal_count = 1;
    object.signal_ids = &plane.signal_id;
    object.motions = {&motion, 1, sizeof(motion)};
    auto desc = cli::sized<ooa_frame_desc>();
    desc.sample_rate = 48000;
    desc.sample_count = 2;
    desc.planes = {&plane, 1, sizeof(plane)};
    desc.elements = {&object, 1, sizeof(object)};
    ooa_frame *f{};
    cli::require(api.frame_create(&desc, &f), "frame_create");
    std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(f, api.frame_release);
    auto info = cli::sized<ooa_frame_info>();
    cli::require(api.frame_info(f, &info), "frame_info");
    std::vector<cli::Plane> planes;
    output << cli::json::serialize(cli::frame_metadata(api, f, info, planes));
}

static void write_marker_prefixes(std::ostream &output) {
    ooa_api_v1 api{};
    cli::require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
    auto config = cli::sized<ooa_decoder_config>();
    ooa_decoder *decoder{};
    cli::require(api.decoder_create(&config, &decoder), "decoder_create");
    std::unique_ptr<ooa_decoder, decltype(api.decoder_destroy)> session(decoder, api.decoder_destroy);
    const auto bytes = eac3_fixture::mono_frame(6, false, false).bytes;
    auto input = cli::sized<ooa_input>();
    input.bytes = bytes.data();
    input.byte_count = bytes.size();
    uint64_t consumed{};
    cli::require(api.decoder_push(decoder, &input, &consumed), "decoder_push");
    ooa_frame *f{};
    if (api.decoder_receive(decoder, &f) != OOA_CONFIG_CHANGED)
        throw std::runtime_error("missing initial decoder configuration");
    auto stream = cli::sized<ooa_stream_config>();
    cli::require(api.decoder_pending_config(decoder, &stream), "decoder_pending_config");
    cli::require(api.decoder_accept_config(decoder, stream.config_id, 0), "decoder_accept_config");
    cli::require(api.decoder_receive(decoder, &f), "decoder_receive");
    std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(f, api.frame_release);

    constexpr auto offset = offsetof(ooa_frame_info, eac3_extension_type_a);
    for (auto capacity : {offset, offset + sizeof(ooa_frame_info::eac3_extension_type_a)}) {
        auto info = cli::sized<ooa_frame_info>();
        info.struct_size = static_cast<uint32_t>(capacity);
        cli::require(api.frame_info(f, &info), "frame_info");
        std::vector<cli::Plane> planes;
        output << cli::json::serialize(cli::frame_metadata(api, f, info, planes)) << '\n';
    }
}

#ifdef OOA_TEST_ETSI_HEADER
namespace isf_scene {
using Bytes = std::vector<uint8_t>;

unsigned bit_at(const Bytes &bytes, std::size_t bit) { return bytes.at(bit / 8) >> (7 - bit % 8) & 1; }
unsigned field(const Bytes &bytes, std::size_t bit, unsigned width) {
    unsigned value = 0;
    for (unsigned i = 0; i < width; ++i) value = value << 1 | bit_at(bytes, bit + i);
    return value;
}

struct Bits {
    Bytes bytes;
    std::size_t count{};
    void put(unsigned width, uint64_t value) {
        for (unsigned i = 0; i < width; ++i, ++count) {
            if (count % 8 == 0) bytes.push_back(0);
            if (value >> (width - 1 - i) & 1) bytes.back() |= 0x80 >> (count % 8);
        }
    }
    void copy(const Bytes &source, std::size_t begin, std::size_t end) {
        for (auto bit = begin; bit < end; ++bit) put(1, bit_at(source, bit));
    }
    void align() { put((8 - count % 8) % 8, 0); }
    void append(const Bits &other) { copy(other.bytes, 0, other.count); }
};

ooa::JocCodebooks codebooks() {
    using namespace ooa::etsi_ts103420;
    return {joc_huff_code_coarse_generic,      joc_huff_code_fine_generic,
            joc_huff_code_coarse_coeff_sparse, joc_huff_code_fine_coeff_sparse,
            joc_huff_code_5ch_pos_index_sparse, joc_huff_code_7ch_pos_index_sparse};
}

// TS 103 420 OAMD: four ISF slots of SR3.1.0.0 (M1, M2, M3, U1), all active at 0 dB
// from sample zero, then a trim element. With a balance its nine configurations
// carry only that listener balance; without one the trim uses the defaults.
Bits oamd(std::optional<int> balance) {
    Bits objects, trim, payload;
    objects.put(1, 0); // b_discard_unknown_element
    objects.put(2, 0); // no sample offset
    objects.put(3, 0); // one block update
    objects.put(6, 0); // block offset factor
    objects.put(2, 0); // no ramp
    objects.put(1, 1); // no reserved timing bits
    for (int slot = 0; slot < 4; ++slot) {
        objects.put(1, 0); // active
        objects.put(2, 0); // gain 0 dB
        objects.put(1, 1); // default priority
        objects.put(1, 0); // no additional table data
    }
    objects.align();
    trim.put(1, 0);               // b_discard_unknown_element
    trim.put(4, 0);               // warp off, reserved
    trim.put(2, balance ? 2 : 0); // custom or default trim
    for (int config = 0; balance && config < 9; ++config) {
        trim.put(2, 0);       // transmitted, not disabled
        trim.put(5, 0b10000); // listener balance only
        trim.put(1, *balance > 0);
        trim.put(4, std::abs(*balance) - 1); // |balance| = (code + 1) / 16
    }
    trim.put(1, 0); // no per-slot exemptions
    trim.align();
    payload.put(2, 0);      // version
    payload.put(5, 3);      // four slots
    payload.put(1, 0);      // not dynamic-only
    payload.put(4, 0b0010); // content: ISF only
    payload.put(3, 0);      // SR3.1.0.0
    payload.put(1, 0);      // no alternate IDs
    payload.put(4, 2);      // two elements
    for (auto [id, element] : {std::pair{1u, &objects}, std::pair{2u, &trim}}) {
        payload.put(4, id);
        payload.put(4, element->bytes.size() - 1); // element size in bytes, one group
        payload.put(1, 0);
        payload.append(*element);
    }
    payload.align();
    return payload;
}

// Codeword of symbol zero, an unchanged quantized value, in a JOC Huffman tree.
std::vector<unsigned> zero_codeword(ooa::JocHuffmanTree tree) {
    std::vector<std::pair<int, std::vector<unsigned>>> pending{{0, {}}};
    while (!pending.empty()) {
        auto [node, path] = std::move(pending.back());
        pending.pop_back();
        for (unsigned branch = 0; branch < 2; ++branch) {
            auto next = path;
            next.push_back(branch);
            const int child = tree[static_cast<std::size_t>(node)][branch];
            if (child == -1) return next;
            if (child > 0) pending.emplace_back(child, std::move(next));
        }
    }
    throw std::runtime_error("no zero symbol");
}

// The source's two transmitted JOC rows followed by two rows whose dense one-band
// matrices stay at the zero level, so their reconstructed signals are silent.
Bits four_rows(const Bytes &frame, ooa::BitRange joc) {
    constexpr unsigned channels_for_config[]{5, 7, 7, 5, 7};
    auto decoder = ooa::JocDecoder::create(codebooks());
    auto source = decoder->decode(joc);
    if (source.error != ooa::JocDecodeError::none || source.frame.objects.size() != 2)
        throw std::runtime_error("the source needs two JOC rows");
    auto bit = joc.start_bit + 30; // downmix, object count, extension, clip gain, sequence
    for (int row = 0; row < 2; ++row) {
        if (!bit_at(frame, bit++)) continue;
        const bool steep = bit_at(frame, bit + 5);
        bit += 7 + (steep ? 5 * (bit_at(frame, bit + 6) + 1) : 0);
    }
    Bits rows;
    rows.copy(frame, joc.start_bit, joc.start_bit + 3);
    rows.put(6, 3); // four objects
    rows.copy(frame, joc.start_bit + 9, bit);
    for (int row = 0; row < 2; ++row) {
        rows.put(1, 1); // side information present
        rows.put(3, 0); // one parameter band
        rows.put(4, 0); // dense, 96 steps, smooth, one data point
    }
    rows.copy(frame, bit, joc.start_bit + joc.bit_count - source.frame.padding_bits);
    const auto zero = zero_codeword(ooa::etsi_ts103420::joc_huff_code_coarse_generic);
    for (unsigned n = 0; n < 2 * channels_for_config[field(frame, joc.start_bit, 3)]; ++n)
        for (auto b : zero) rows.put(1, b);
    rows.align();
    return rows;
}

ooa::EmdfParseResult container(const Bytes &frame) {
    const auto footer = frame.size() * 8 - 32; // auxdatal, auxdatae, crcrsv, crc2
    const auto bits = field(frame, footer, 14);
    return ooa::parse_emdf(frame, footer - bits, bits);
}

// Replace the OAMD and JOC payloads of a single E-AC-3 syncframe whose auxiliary
// data holds one EMDF container with exactly those two payloads. Audio blocks
// stay; the frame grows by whole words when the new container needs room.
Bytes build(const Bytes &source, std::optional<int> balance) {
    const auto parsed = container(source);
    if (parsed.error != ooa::EmdfError{} || parsed.container.payloads.size() != 2 ||
        parsed.container.payloads[0].id != 11 || parsed.container.payloads[1].id != 14)
        throw std::runtime_error("the source needs one OAMD and one JOC payload");
    const auto start = source.size() * 8 - 32 - parsed.consumed_bits;
    const auto &oamd_range = parsed.container.payloads[0].data;
    const auto &joc_range = parsed.container.payloads[1].data;
    if (oamd_range.bit_count >= 256 * 8 || joc_range.bit_count >= 256 * 8)
        throw std::runtime_error("payload sizes need one variable_bits(8) group");
    const auto new_oamd = oamd(balance);
    const auto new_joc = four_rows(source, joc_range);
    Bits body; // version, key, payload IDs, configurations and protection are kept
    body.copy(source, start + 32, oamd_range.start_bit - 9);
    body.put(9, new_oamd.bytes.size() << 1);
    body.append(new_oamd);
    body.copy(source, oamd_range.start_bit + oamd_range.bit_count, joc_range.start_bit - 9);
    body.put(9, new_joc.bytes.size() << 1);
    body.append(new_joc);
    body.copy(source, joc_range.start_bit + joc_range.bit_count,
              start + parsed.consumed_bits - parsed.container.padding_bits);
    body.align();
    Bits tail;
    tail.put(16, 0x5838);
    tail.put(16, body.bytes.size());
    tail.append(body);
    const auto aux_bits = tail.count;
    tail.put(14, aux_bits);
    tail.put(1, 1); // auxdatae

    const auto size = std::max(source.size(), 2 * ((start + tail.count + 17 + 15) / 16));
    Bytes frame(source.begin(), source.begin() + static_cast<std::ptrdiff_t>((start + 7) / 8));
    frame.resize(size);
    eac3_fixture::write(frame, static_cast<int>(start), static_cast<int>((8 - start % 8) % 8), 0);
    const auto new_start = size * 8 - 17 - tail.count;
    for (std::size_t i = 0; i < tail.count; ++i)
        eac3_fixture::write(frame, static_cast<int>(new_start + i), 1, bit_at(tail.bytes, i));
    eac3_fixture::write(frame, 21, 11, static_cast<unsigned>(size / 2 - 1)); // frmsiz
    eac3_fixture::update_crc(frame);

    // Check the result with the library's own EMDF, OAMD and JOC parsers.
    const auto check = container(frame);
    if (check.error != ooa::EmdfError{} || check.container.payloads.size() != 2)
        throw std::runtime_error("rebuilt EMDF");
    auto decoded = ooa::OamdDecoder{}.decode(check.container.payloads[0].data);
    if (decoded.error != ooa::OamdError::none || decoded.frame.program.slots.size() != 4 ||
        !std::holds_alternative<ooa::OamdIsfSlot>(decoded.frame.program.slots[0]))
        throw std::runtime_error("rebuilt OAMD");
    auto rows = ooa::JocDecoder::create(codebooks())->decode(check.container.payloads[1].data);
    if (rows.error != ooa::JocDecodeError::none || rows.frame.objects.size() != 4)
        throw std::runtime_error("rebuilt JOC");
    return frame;
}
} // namespace isf_scene

// Keep c_api_room's two active top-back bed feeds. Each JOC row selects one
// phase-compensated surround using a dense one-band matrix (TS 103 420 §6).
static void write_phase_scene(std::ostream &out, const std::vector<uint8_t> &room, unsigned config, unsigned fscod) {
    const auto parsed = isf_scene::container(room);
    const auto &joc = parsed.container.payloads.at(1).data;
    const auto start = room.size() * 8 - 32 - parsed.consumed_bits;
    std::vector<uint8_t> aux(room.begin() + start / 8, room.end() - 4);
    const int offset = static_cast<int>(joc.start_bit - start);
    eac3_fixture::write(aux, offset, 3, config);
    constexpr int header = 30 + 2 * 8; // header and two one-point row descriptors
    int matrix = offset + header;
    eac3_fixture::write(aux, matrix, 72 - header, 0); // coarse zeros and padding in the nine-byte JOC
    for (int column : {3, 4}) {
        eac3_fixture::write(aux, matrix + column, 7, 0b1010100); // coarse +3
        matrix += (config == 3 ? 5 : 7) + 6;
    }

    // I0 carries L/C/R. D0 adds Ls/Rs and, for configuration 4, Tfl/Tfr.
    // Split the full-precision mantissas across two legal six-block syncframes.
    const std::array<std::optional<uint8_t>, 5> extra{};
    for (unsigned seq = 1; seq <= 4; ++seq) {
        eac3_fixture::write(aux, offset + 20, 10, seq);
        const eac3_fixture::ChannelCoding coding{
            .later_dynrng = extra, .second_mantissa = static_cast<uint16_t>(seq * 960), .fscod = fscod};
        write_frame(out, eac3_fixture::channel_frame(3, false, 4800, false, {}, {}, coding));
        auto dep = eac3_fixture::channel_frame(config == 3 ? 2 : 6, false, seq * 1500, true,
                                                config == 3 ? 0x1800 : 0x1810, {}, coding);
        eac3_fixture::put_auxiliary_data(dep, aux);
        write_frame(out, dep);
    }
}
#endif

// The C API's answer for every native render profile ID 0…255, one supported ID per line.
static void write_native_profiles(std::ostream &output) {
    ooa_api_v1 api{};
    cli::require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
    for (uint32_t id = 0; id < 256; ++id) {
        auto query = cli::sized<ooa_capability_query>();
        query.feature = OOA_CAP_OAMD_RENDER;
        query.native_profile_known = 1;
        query.native_profile = id;
        auto info = cli::sized<ooa_capability_info>();
        cli::require(api.query_capability(&query, &info), "query_capability");
        if (info.supported) output << id << '\n';
    }
}


int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const auto mode = std::string_view(argv[1]);
    if (mode == "iamf-mixed") {
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, iamf_fixture::mixed_presentations().bytes);
        return out ? 0 : 1;
    }
    if (mode == "iamf-scalable") {
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, iamf_scalable::chain({.stereo_gain_q78 = 3 * 256, .top_gain_q78 = 2 * 256}).bytes);
        return out ? 0 : 1;
    }
    if (mode == "iamf-rate") {
        // iamf-rate OUT RATE: the stereo LPCM bed of rate_stream() alone, three units at RATE.
        if (argc != 4) return 2;
        const auto bytes = iamf_fixture::rate_stream(static_cast<std::uint32_t>(std::stoul(argv[3])), 3, 16, false).bytes;
        std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()),
                                                        static_cast<std::streamsize>(bytes.size()));
        return 0;
    }
    if (mode == "iamf-expanded") {
        // iamf-expanded OUT CODE SUBSTREAMS COUPLED: one element of IAMF's expanded loudspeaker layout
        // CODE, each coded channel an impulse of its own time, size and sign (expanded_layout_stream).
        if (argc != 6) return 2;
        const auto bytes = iamf_fixture::expanded_layout_stream(static_cast<unsigned>(std::stoul(argv[3])),
                                                                static_cast<unsigned>(std::stoul(argv[4])),
                                                                static_cast<unsigned>(std::stoul(argv[5])));
        std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()),
                                                        static_cast<std::streamsize>(bytes.size()));
        return 0;
    }
    if (mode == "iamf-presentations") {
        // iamf-presentations OUT [mp4 | fragmented | leading | tracks | stz2 | entries | entries-bed]:
        // the raw IA sequence, or the same descriptors and units as an IAMF track; leading puts a
        // non-IAMF track first; tracks holds a non-IAMF audio track, a video track with composition
        // offsets, two IAMF tracks and one whose iacb version 2 is unsupported; stz2 gives the sample
        // sizes in 16-bit 'stz2' fields; entries continues the track in a second sample entry with the
        // bed at -6 dB, entries-bed with the bed alone.
        const auto sequence = iamf_mp4_fixture::presentations();
        const std::string_view layout = argc > 3 ? argv[3] : "";
        iamf_fixture::Bytes bytes;
        if (layout.empty())
            bytes = sequence.raw();
        else if (layout == "mp4" || layout == "fragmented" || layout == "leading")
            bytes = iamf_mp4_fixture::write(sequence, {.fragmented = layout == "fragmented",
                                                       .leading_track = layout == "leading"});
        else if (layout == "stz2")
            bytes = iamf_mp4_fixture::write(sequence, {.stz2 = 16});
        else if (layout == "entries")
            bytes = iamf_mp4_fixture::write(sequence, {.then = {iamf_mp4_fixture::presentations(-6 * 256)}});
        else if (layout == "entries-bed")
            bytes = iamf_mp4_fixture::write(sequence, {.then = {iamf_mp4_fixture::bed_alone()}});
        else if (layout == "entries-bed-priming") {
            // A final sequence containing only codec priming.
            using namespace iamf_fixture;
            iamf_mp4_fixture::Sequence priming;
            priming.units = {lpcm_frame(0, std::vector<std::int16_t>(480, 1296), 0, 480)};
            append(priming.units.back(), lpcm_frame(1, std::vector<std::int16_t>(960, -1296), 0, 480));
            priming.durations = {480};
            bytes = iamf_mp4_fixture::write(sequence, {.then = {iamf_mp4_fixture::bed_alone(), priming},
                                                         .then_entry = {0, 1}, .edits = {{3280, 0}}});
        } else if (layout == "split" || layout == "unselected" || layout == "double" ||
                   layout == "delimiter" || layout == "reserved" || layout == "reserved-tail") {
            using namespace iamf_fixture;
            auto track = sequence;
            if (layout == "split") {
                // The concatenated OBU stream stays byte-identical.
                track.units[1].insert(track.units[1].begin(), track.units[0].back());
                track.units[0].pop_back();
            } else if (layout == "double") {
                append(track.units.front(), track.units[1]);
            } else if (layout == "unselected") {
                // Only the bed remains, outside presentation 2.
                track.units.back() = lpcm_frame(1, std::vector<std::int16_t>(960, 1024), 80);
            } else if (layout == "reserved-tail") {
                append(track.units[0], obu(25, {7, 8, 9}));
            } else {
                const auto prefix = layout == "delimiter" ? obu(temporal_delimiter, {}) : obu(25, {7, 8, 9});
                track.units[0].insert(track.units[0].begin(), prefix.begin(), prefix.end());
            }
            bytes = iamf_mp4_fixture::write(track);
        } else if (layout == "tracks")
            bytes = iamf_mp4_fixture::write(sequence, {.leading_track = true,
                                                       .video = iamf_mp4_fixture::Video{true, 3000},
                                                       .iacb_versions = {1, 1, 2}});
        else
            return 2;
        std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()),
                                                        static_cast<std::streamsize>(bytes.size()));
        return 0;
    }
    if (mode == "iamf-movie") {
        // Two IA sequences with distinct amplitudes, eight leading and
        // eight trailing trim samples each, one coupled pair per TU.
        if (argc < 6 || argc % 2) return 2;
        using namespace iamf_fixture;
        iamf_mp4_fixture::Options options{.fragmented = std::string_view(argv[3]) == "fragmented"};
        options.timescale = static_cast<unsigned>(std::stoul(argv[4]));
        for (int i = 6; i < argc; i += 2) options.edits.emplace_back(std::stoull(argv[i]), std::stoll(argv[i + 1]));
        auto sequence = [&](unsigned first) {
            iamf_mp4_fixture::Sequence s;
            s.descriptors = ia_sequence_header();
            append(s.descriptors, lpcm_codec_config(1, 64));
            append(s.descriptors, channel_element(20, 1, {0}, 9, 1));
            append(s.descriptors, mix_presentation_obu(27, 48000, {{20, 31, 0, {}, {}}}, 32));
            for (unsigned i = 0; i < 4; ++i) {
                std::vector<int16_t> pcm(128);
                for (unsigned j = 0; j < 64; ++j) {
                    pcm[2 * j] = static_cast<int16_t>((first + i) * 64 + j + 1);
                    pcm[2 * j + 1] = -pcm[2 * j];
                }
                s.units.push_back(lpcm_frame(0, pcm, i == 3 ? 8 : 0, i ? 0 : 8));
                const auto ticks = [&](unsigned point) { return (point * options.timescale + 24000) / 48000; };
                const auto start = first / 4 * 248 + i * 64;
                s.durations.push_back(ticks(start + (i == 3 ? 56 : 64)) - ticks(start));
            }
            return s;
        };
        const std::string_view scenario = argv[5];
        auto source = sequence(0);
        if (scenario == "objects") source = iamf_mp4_fixture::presentations();
        else if (scenario == "offset") options.fragment_times = {317};
        else if (scenario == "gap") {
            source = iamf_mp4_fixture::bed_alone(2);
            options.fragments = 2;
            options.fragment_times = {0, 960};
        } else if (scenario == "impulse" || scenario == "empty-end" || scenario == "empty-middle") {
            source.descriptors = ia_sequence_header();
            append(source.descriptors, lpcm_codec_config(1, 64));
            append(source.descriptors, object_element(10, 1, {0}));
            append(source.descriptors, mix_presentation_obu(1, 48000, {{10, 30, 0, 40, {{30, 0, 127}}}}, 34));
            std::vector<std::int16_t> pcm(64);
            pcm.back() = 12345;
            source.units = {lpcm_frame(0, pcm)};
            source.durations = {64};
            if (scenario != "impulse") {
                auto empty = source;
                empty.units[0] = gain_block(34, {{64, 0, -6 * 256}});
                append(empty.units[0], lpcm_frame(0, pcm, 64));
                empty.durations[0] = 0;
                options.then = {empty};
                if (scenario == "empty-middle") {
                    options.then.push_back(source);
                    options.then_entry = {0, 1};
                }
            }
        } else if (scenario == "switch" || scenario == "rate-change" || scenario == "surround") {
            // A 5.1 bed with distinct signals in L R | Ls Rs | C | LFE order.
            // Both presentation IDs survive the switch, in the opposite order.
            using namespace iamf_mp4_fixture;
            Sequence bed;
            const auto rate = scenario == "rate-change" ? 44100u : 48000u;
            bed.descriptors = ia_sequence_header();
            append(bed.descriptors, lpcm_codec_config(1, 64, 16, rate));
            append(bed.descriptors, channel_element(20, 1, {0, 1, 2, 3}, 2, 2));
            append(bed.descriptors, mix_presentation_obu(2, rate, {{20, 33, -6 * 256, {}, {}}}, 34));
            append(bed.descriptors, mix_presentation_obu(1, rate, {{20, 31, 0, {}, {}}}, 32));
            for (unsigned u = 0; u < 4; ++u) {
                Bytes unit;
                for (unsigned s = 0, channel = 0; s < 4; ++s) {
                    const auto width = s < 2 ? 2u : 1u;
                    std::vector<std::int16_t> pcm;
                    for (unsigned n = 0; n < 64; ++n)
                        for (unsigned c = 0; c < width; ++c)
                            pcm.push_back(tone(3 + channel + c, u * 64 + n));
                    append(unit, lpcm_frame(s, pcm, u == 3 ? 8 : 0, u ? 0 : 8));
                    channel += width;
                }
                bed.units.push_back(std::move(unit));
                bed.durations.push_back(u == 3 ? 56 : 64);
            }
            if (scenario == "surround") {
                std::ofstream out(argv[2], std::ios::binary);
                write_frame(out, bed.raw());
                return !out;
            }
            source = presentations();
            options.then = {bed, source};
            options.then_entry = {0, 1};
            options.fragment_times = {317, 317 + 1840, 317 + 1840 + 248};
        } else {
            options.then = {sequence(4)};
            if (scenario == "drift") ++source.durations[1];
        }
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, iamf_mp4_fixture::write(source, options));
        return !out;
    }
    if (mode == "iamf-initial-entry") {
        if (argc != 5) return 2;
        const std::string_view container = argv[3], scenario = argv[4];
        if (container != "mp4" && container != "fragmented") return 2;
        using namespace iamf_fixture;
        iamf_mp4_fixture::Sequence unused;
        append(unused.descriptors, ia_sequence_header());
        append(unused.descriptors, lpcm_codec_config(1, 441, 16, 44100));
        append(unused.descriptors, channel_element(20, 1, {1}, 1, 1));
        append(unused.descriptors, mix_presentation_obu(9, 44100, {{20, 31, 0, {}, {}}}, 32));

        iamf_mp4_fixture::Options options{.fragmented = container == "fragmented"};
        if (scenario == "samples" || scenario == "switch" || scenario == "empty") {
            auto active = iamf_mp4_fixture::presentations();
            if (scenario == "switch") {
                options.then = {active, iamf_mp4_fixture::presentations(-6 * 256), active};
                options.then_entry = {0, 0, 2};
            } else {
                if (scenario == "empty") {
                    active.units.clear();
                    active.durations.clear();
                }
                options.then.push_back(std::move(active));
            }
        } else if (scenario == "refused" || scenario == "invalid" || scenario == "no-presentation") {
            auto active = iamf_mp4_fixture::bed_alone(1);
            if (scenario == "invalid") {
                // Preserve the OBU framing but corrupt the sequence's four-byte code.
                active.descriptors[2] = '!';
            } else {
                active.descriptors = ia_sequence_header();
                append(active.descriptors, lpcm_codec_config(1, 480));
                append(active.descriptors, channel_element(20, 1, {1}, 1, 1));
                if (scenario == "refused")
                    append(active.descriptors, mix_presentation_obu(
                        1, 48000, {{{20, 31, 0, {}, {}}}, {{20, 32, 0, {}, {}}}, {{20, 33, 0, {}, {}}}},
                        {34, 35, 36}));
            }
            options.then.push_back(std::move(active));
        } else {
            return 2;
        }
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, iamf_mp4_fixture::write(unused, options));
        return out ? 0 : 1;
    }
    if (mode == "programme-scene") {
        if (argc != 4) return 2;
        std::ifstream source(argv[3], std::ios::binary);
        std::vector<uint8_t> scene{std::istreambuf_iterator<char>(source), {}};
        if (scene.empty()) return 1;
        set_programme(scene, 1);
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, scene);
        return out ? 0 : 1;
    }
    if (mode == "multi-dependent-donor") {
        if (argc != 4 || std::string_view(argv[3]).size() != 1 || argv[3][0] < '0' || argv[3][0] > '8') return 2;
        std::ofstream out(argv[2], std::ios::binary);
        write_multi_dependent(out, static_cast<unsigned>(argv[3][0] - '0'));
        return out ? 0 : 1;
    }
#ifdef OOA_TEST_ETSI_HEADER
    if (mode == "phase-scene") {
        // phase-scene OUT c_api_room.ec3 DOWNMIX FSCOD
        if (argc != 6) return 2;
        const auto config = std::stoul(argv[4]);
        const auto fscod = std::stoul(argv[5]);
        if ((config != 3 && config != 4) || fscod > 2) return 2;
        std::ifstream source(argv[3], std::ios::binary);
        std::ofstream out(argv[2], std::ios::binary);
        write_phase_scene(out, {std::istreambuf_iterator<char>(source), {}}, config, fscod);
        return out ? 0 : 1;
    }
#endif
    if (mode == "isf-scene") {
#ifdef OOA_TEST_ETSI_HEADER
        // isf-scene OUT SOURCE {neutral | BALANCE}: BALANCE is ±1…16, in sixteenths.
        if (argc != 5) return 2;
        std::optional<int> balance;
        if (std::string_view(argv[4]) != "neutral") {
            balance = std::stoi(argv[4]);
            if (*balance == 0 || std::abs(*balance) > 16) return 2;
        }
        std::ifstream source(argv[3], std::ios::binary);
        const auto scene = isf_scene::build({std::istreambuf_iterator<char>(source), {}}, balance);
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, scene);
        return out ? 0 : 1;
#else
        return 2;
#endif
    }
    if (argc != 3) return 2;
    if (mode.starts_with("signed-")) {
        const int channels = std::stoi(std::string(mode.substr(7)));
        std::vector<std::vector<float>> samples(channels, std::vector<float>(11));
        std::vector<cli::Plane> planes;
        for (int i = 0; i < channels; ++i) {
            for (int n = 0; n < 11; ++n)
                samples[i][n] = (i % 2 ? -1 : 1) * (32 * i + n + 1);
            planes.push_back({samples[i].data(), 1});
        }
        const auto mask = channels == 2 ? cli::ordered_mask({OOA_FRONT_LEFT, OOA_FRONT_RIGHT})
                        : channels == 6 ? cli::ordered_mask({OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE,
                                                            OOA_LFE, OOA_SIDE_LEFT, OOA_SIDE_RIGHT})
                                        : 0;
        cli::WaveFile wave(argv[2], 48000, channels, mask);
        wave.append(planes, 0, 11);
        wave.close();
        return 0;
    }
    std::ofstream out(argv[2], std::ios::binary);
    if (mode == "motion") {
        write_motion(out);
    } else if (mode == "marker-prefixes") {
        write_marker_prefixes(out);
    } else if (mode == "programmes") {
        write_programmes(out);
    } else if (mode == "native-profiles") {
        write_native_profiles(out);
    } else if (mode == "multi-dependent") {
        write_multi_dependent(out);
    } else if (mode == "native") {
        auto paired = eac3_fixture::mono_with_joc_oamd();
        eac3_fixture::write(paired, 6013 + 12, 8, (5 << 5) | 17);
        eac3_fixture::update_crc(paired);
        out.write(reinterpret_cast<const char *>(paired.data()), paired.size());

        // In the next AU, replace the OAMD ID and signal a reserved JOC downmix.
        auto joc = paired;
        eac3_fixture::write(joc, 5813, 5, 13);
        eac3_fixture::write(joc, 6013, 3, 7);
        eac3_fixture::update_crc(joc);
        for (size_t i = 0; i < joc.size(); i += 2) std::swap(joc[i], joc[i + 1]);
        out.write(reinterpret_cast<const char *>(joc.data()), joc.size());

        // Keep the OAMD payload, signal version 2 and replace the JOC ID.
        auto oamd = paired;
        eac3_fixture::write(oamd, 5853, 2, 2);
        eac3_fixture::write(oamd, 5973, 5, 13);
        eac3_fixture::update_crc(oamd);
        out.write(reinterpret_cast<const char *>(oamd.data()), oamd.size());

        eac3_fixture::write(paired, 5813, 5, 13); // Valid standalone JOC.
        eac3_fixture::update_crc(paired);
        out.write(reinterpret_cast<const char *>(paired.data()), paired.size());
    } else if (mode == "ac3" || mode == "dependent" || mode == "donor") {
        const auto core = eac3_fixture::ac3_mono();
        auto tone = eac3_fixture::mono_frame(6, false, false, mode == "dependent");
        eac3_fixture::write(tone.bytes, tone.gaq_group_offset + 5, 9, 112);
        if (mode == "dependent") eac3_fixture::write(tone.bytes, 52, 16, 0x1000);
        eac3_fixture::update_crc(tone.bytes);
        for (int i = 0; i < 4; ++i) {
            if (mode != "donor") out.write(reinterpret_cast<const char *>(core.data()), core.size());
            if (mode != "ac3") out.write(reinterpret_cast<const char *>(tone.bytes.data()), tone.bytes.size());
        }
    } else if (mode == "short" || mode == "complete") {
        for (auto blocks : (mode == "short" ? std::vector{1, 2, 3, 1, 2, 3} : std::vector{3, 3, 3, 3})) {
            std::array<std::optional<uint8_t>, 2> extra{};
            auto frame = eac3_fixture::channel_frame(1, false, 8000, false, {}, {},
                                                     {std::span(extra).first(blocks - 1)});
            out.write(reinterpret_cast<const char *>(frame.data()), frame.size());
        }
    } else
        return 2;
    return out ? 0 : 1;
}
