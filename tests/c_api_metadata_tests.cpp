// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include <ooa/oamd_renderer.hpp>
#include "../src/backends/eac3_decoder.hpp"
#include "fixtures/ffmpeg/dependent_frame.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

#define CHECK(expr)                                                                                            \
    do {                                                                                                       \
        if (!(expr)) {                                                                                         \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #expr);                                                 \
            std::abort();                                                                                      \
        }                                                                                                      \
    } while (false)

namespace {
using Bytes = std::vector<uint8_t>;
// One dynamic slot, two inactive object elements. Their block factors are
// [0,2] and [1,2], with a tie at sample 64 and zero-duration ramps.
constexpr uint8_t oamd[]{0x01, 0x08, 0x4c, 0x08, 0x00, 0x46, 0x80, 0x26, 0x04, 0x10, 0x23, 0x40};

const Bytes two_row_joc{0x00, 0x88, 0x00, 0x02, 0x02, 0x02, 0xb8, 0x0a, 0x80};

struct Bits {
    Bytes bytes;
    int count{};
    void put(unsigned value, int width) {
        bytes.resize((count + width + 7) / 8);
        eac3_fixture::write(bytes, count, width, value);
        count += width;
    }
    void append(std::span<const uint8_t> data) {
        for (auto byte : data) put(byte, 8);
    }
};

// TS 102 366 Annex H, explicit discard policy. Paired payloads share group 2.
Bytes container(uint32_t id, std::span<const uint8_t> payload, std::optional<uint32_t> onset,
                std::optional<uint32_t> duration, std::span<const uint8_t> joc = {}) {
    Bits bits{{0x58, 0x38, 0, 0}, 32};
    bits.put(0, 5);
    const auto emit = [&](unsigned type, std::span<const uint8_t> data) {
        bits.put(type, 5);
        bits.put(onset.has_value(), 1);
        if (onset) bits.put(*onset << 1, 12);
        bits.put(duration.has_value(), 1);
        if (duration) bits.put(*duration << 1, 12);
        bits.put(!joc.empty(), 1);
        if (!joc.empty()) bits.put(2 << 1, 3);
        bits.put(1, 2); // No codec data, discard_unknown.
        bits.put(data.size() << 1, 9);
        bits.append(data);
    };
    emit(id, payload);
    if (!joc.empty()) emit(14, joc);
    bits.put(0, 5);
    bits.put(1, 2);
    bits.put(0, 10); // Terminator, 8-bit primary protection.
    eac3_fixture::write(bits.bytes, 16, 16, bits.bytes.size() - 4);
    return bits.bytes;
}

Bytes access_unit(uint32_t id, std::span<const uint8_t> payload, std::optional<uint32_t> onset,
                  std::optional<uint32_t> duration) {
    const auto emdf = container(id, payload, onset, duration);
    const auto group = eac3_fixture::mono_frame(2, false, false).bytes;
    auto au = group;
    eac3_fixture::put_auxiliary_data(au, emdf);
    au.insert(au.end(), group.begin(), group.end());
    au.insert(au.end(), group.begin(), group.end());
    return au;
}

ooa_frame* inspect(const ooa_api_v1& a, const Bytes& au, uint32_t policy = OOA_CLIP_ENCODED_DOWNMIX) {
    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.clip_policy = policy;
    ooa_decoder* d{};
    CHECK(a.decoder_create(&cfg, &d) == OOA_OK);
    ooa_input input{};
    input.struct_size = sizeof(input);
    input.bytes = au.data();
    input.byte_count = au.size();
    input.offset_known = 1;
    input.source_byte_offset = 945;
    uint64_t used{};
    CHECK(a.decoder_push(d, &input, &used) == OOA_OK && used == au.size());
    ooa_frame* f{};
    CHECK(a.decoder_receive(d, &f) == OOA_CONFIG_CHANGED && !f);
    ooa_stream_config p{sizeof(p)};
    CHECK(a.decoder_pending_config(d, &p) == OOA_OK && a.decoder_accept_config(d, p.config_id, 0) == OOA_OK);
    CHECK(a.decoder_receive(d, &f) == OOA_OK && f);
    a.decoder_destroy(d);
    return f;
}

void encoded_source_marker(const ooa_api_v1& a, bool joc_supported) {
    const auto marked = eac3_fixture::mono_frame(6, false, false).bytes;
    const auto check_source = [&](const Bytes& bytes, bool type_a, bool with_metadata) {
        auto* f = inspect(a, bytes);
        ooa_frame_info info{sizeof(info)};
        CHECK(a.frame_info(f, &info) == OOA_OK && info.source_known && info.eac3_extension_type_a == type_a);
        CHECK(info.base_decoded && !info.signals_reconstructed && !info.scene_bound);
        CHECK(info.inspect_joc_source.known == with_metadata && info.inspect_oamd_source.known == with_metadata);
        CHECK(info.joc_decoded == (with_metadata && joc_supported) && info.oamd_decoded == with_metadata);
        CHECK(info.source_count == unsigned(with_metadata) && !info.filter_tail);
        CHECK(info.carrier_status == (with_metadata ? OOA_CARRIER_OK : OOA_CARRIER_MISSING_BOTH));
        a.frame_release(f);
    };
    const auto short_group = eac3_fixture::mono_frame(3, false, false).bytes;
    auto ordinary = short_group;
    ordinary.insert(ordinary.end(), short_group.begin(), short_group.end());
    check_source(ordinary, false, false);
    check_source(marked, true, false);
    check_source(eac3_fixture::mono_with_joc_oamd(), true, true);

    if (joc_supported) {
        ooa_decoder_config cfg{sizeof(cfg)};
        cfg.intent = OOA_COMPLETE_SCENE;
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_input input{sizeof(input)};
        input.bytes = marked.data();
        input.byte_count = marked.size();
        uint64_t used{};
        CHECK(a.decoder_push(decoder, &input, &used) == OOA_OK && used == marked.size());
        ooa_frame* frame{};
        CHECK(a.decoder_receive(decoder, &frame) == OOA_BINDING_UNRESOLVED && !frame);
        ooa_diagnostic diagnostic{sizeof(diagnostic)};
        CHECK(a.decoder_diagnostic(decoder, &diagnostic) == OOA_OK && diagnostic.stage == OOA_STAGE_CARRIER &&
              diagnostic.detail == OOA_CARRIER_MISSING_BOTH && diagnostic.au_known && diagnostic.access_unit == 0);
        a.decoder_destroy(decoder);
    }
}

void check_payload(const ooa_api_v1& a, const ooa_frame* frame, const ooa_payload_location& location,
                   const Bytes& au, std::span<const uint8_t> payload) {
    CHECK(location.known && location.source_byte_offset == 945 && location.bit_count == 8 * payload.size());
    ooa_blob_view blob{sizeof(blob)};
    CHECK(a.frame_blob(frame, location.blob_index, &blob) == OOA_OK && blob.source_byte_offset == 945);
    CHECK(location.source_bit_offset >= blob.source_bit_offset);
    const auto relative = location.source_bit_offset - blob.source_bit_offset;
    CHECK(relative + location.bit_count <= blob.bit_count);
    for (size_t i = 0; i < location.bit_count; ++i) {
        const auto source = location.source_bit_offset + i;
        const auto expected = (payload[i / 8] >> (7 - i % 8)) & 1;
        CHECK(((au[source / 8] >> (7 - source % 8)) & 1) == expected);
        CHECK(((blob.bytes[(relative + i) / 8] >> (7 - (relative + i) % 8)) & 1) == expected);
    }
}
void timed_updates(const ooa_api_v1& a, std::optional<uint32_t> offset, std::optional<uint32_t> duration,
                   std::optional<int64_t> expected_end) {
    auto au = access_unit(11, oamd, offset, duration);
    auto* f = inspect(a, au);
    ooa_frame_info info{sizeof(info)};
    CHECK(a.frame_info(f, &info) == OOA_OK && info.sample_count == 512 && info.oamd_decoded &&
          !info.joc_decoded && !info.inspect_joc_source.known && info.update_count == 4 &&
          info.source_count == 1);
    check_payload(a, f, info.inspect_oamd_source, au, oamd);
    ooa_source_view source{sizeof(source)};
    CHECK(a.frame_source(f, 0, &source) == OOA_OK && source.applies_at_known &&
          source.applies_at == offset.value_or(0) && source.coverage_end_known == expected_end.has_value());
    if (expected_end)
        CHECK(source.coverage_end == *expected_end);
    const unsigned starts[]{0, 32, 64, 64}, elements[]{0, 1, 0, 1}, updates[]{0, 0, 1, 1};
    for (unsigned i = 0; i < 4; ++i) {
        ooa_update_view u{sizeof(u)};
        CHECK(a.frame_update(f, i, &u) == OOA_OK && u.begin_sample == source.applies_at + starts[i] &&
              u.native_element_index == elements[i] && u.native_update_index == updates[i] && u.native_state &&
              !u.effective_state && !u.element_id);
    }
    a.frame_release(f);
}

// TS 103 420: one update at sample zero, all slots active at 0 dB.
// Programme bits include b_dyn_object_only and the content description.
Bytes metadata(unsigned slots, unsigned programme, unsigned width, const Bytes& trim = {0}, bool reserved = false) {
    Bits objects;
    objects.put(0, 14); // discard, offset, update count, block offset and ramp
    objects.put(!reserved, 1);
    if (reserved) objects.put(1, 5);
    for (unsigned i = 0; i < slots; ++i)
        objects.put(0b00010, 5); // active, unity gain, default priority, no extra data
    Bits body;
    body.put(0, 2);
    body.put(slots - 1, 5);
    body.put(programme, width);
    body.put(0, 1); // default presentation
    body.put(2, 4);
    body.put(1, 4);
    body.put((objects.bytes.size() - 1) << 1, 5);
    body.append(objects.bytes);
    body.put(2, 4);
    body.put((trim.size() - 1) << 1, 5);
    body.append(trim);
    return body.bytes;
}

bool seven_columns(unsigned config) { return config == 1 || config == 2 || config == 4; }

Bytes scene_emdf(const Bytes& native, unsigned sequence, unsigned config, unsigned rows) {
    Bits joc;
    joc.put(config, 3);
    joc.put(rows - 1, 6);
    joc.put(0, 3); // extension
    joc.put(4 << 5, 8); // unity clip gain
    joc.put(sequence, 10);
    for (unsigned i = 0; i < rows; ++i)
        joc.put(0x80, 8); // dense, one band and one point
    for (unsigned i = 0; i < rows; ++i) {
        joc.put(0, i);  // zero differences before the selected column
        joc.put(3, 2);  // coarse symbol +1 on this row's column
        joc.put(0, (seven_columns(config) ? 7 : 5) - i - 1);
    }
    return container(11, native, {}, {}, joc.bytes);
}

enum class Lfe { none, primary, second };

// Six blocks of 5.0 or 5.1, plus the dependent pair required by each seven-column
// downmix. Metadata belongs to the final syncframe of the selected programme.
Bytes scene_unit(const Bytes& native, unsigned sequence, unsigned config = 0, unsigned rows = 2,
                 Lfe lfe = Lfe::none, unsigned fscod = 0, bool half_rate = false) {
    const auto emdf = scene_emdf(native, sequence, config, rows);
    const std::array<std::optional<uint8_t>, 5> later{};
    const eac3_fixture::ChannelCoding coding{.later_dynrng = later, .dither_only = true, .fscod = fscod,
                                               .half_rate = half_rate};
    auto unit = eac3_fixture::channel_frame(7, lfe == Lfe::primary, 0, false, {}, {}, coding);
    const bool lfe2 = lfe == Lfe::second;
    if (seven_columns(config) || lfe2) {
        const auto map = lfe2 ? 0x0002 : config == 1 ? 0x0200 : 0x0010;
        auto dep = eac3_fixture::channel_frame(lfe2 ? 1 : 2, false, 0, true, map, {}, coding);
        eac3_fixture::put_auxiliary_data(dep, emdf);
        unit.insert(unit.end(), dep.begin(), dep.end());
    } else {
        eac3_fixture::put_auxiliary_data(unit, emdf);
    }
    return unit;
}

void push_scene(const ooa_api_v1& a, ooa_decoder* d, const Bytes& bytes, uint64_t epoch = 0) {
    ooa_input input{sizeof(input)};
    input.bytes = bytes.data();
    input.byte_count = bytes.size();
    input.epoch = epoch;
    uint64_t used{};
    CHECK(a.decoder_push(d, &input, &used) == OOA_OK && used == bytes.size());
}

ooa_frame* first_scene(const ooa_api_v1& a, ooa_decoder* d, const Bytes& bytes, ooa_stream_config& config,
                       uint64_t epoch = 0) {
    push_scene(a, d, bytes, epoch);
    ooa_frame* frame{};
    CHECK(a.decoder_receive(d, &frame) == OOA_CONFIG_CHANGED && !frame);
    CHECK(a.decoder_pending_config(d, &config) == OOA_OK && config.profile == OOA_OAMD_PROFILE);
    CHECK(a.decoder_accept_config(d, config.config_id, epoch) == OOA_OK);
    CHECK(a.decoder_receive(d, &frame) == OOA_OK && frame);
    return frame;
}

void access_unit_diagnostics(const ooa_api_v1& a, const ooa_decoder_config& cfg) {
    const auto reject = [&](const Bytes& bytes, unsigned mode, ooa_status status, unsigned stage, size_t offset) {
        auto config = cfg;
        config.input_mode = mode;
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&config, &decoder) == OOA_OK);
        push_scene(a, decoder, bytes);
        CHECK(a.decoder_finish(decoder) == OOA_OK);
        ooa_frame* frame{};
        CHECK(a.decoder_receive(decoder, &frame) == status && !frame);
        ooa_diagnostic diag{sizeof(diag)};
        CHECK(a.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == status && diag.stage == stage);
        CHECK(diag.au_known && !diag.access_unit && diag.byte_known && diag.source_byte_offset == offset);
        CHECK(diag.backend_known == (stage == OOA_STAGE_BASE));
        a.decoder_destroy(decoder);
    };
    const std::array<std::optional<uint8_t>, 5> later{};
    auto converted = eac3_fixture::channel_frame(2, false, 2048, false, {}, {},
        {.later_dynrng = later, .ac3_source = eac3_fixture::Ac3Source{36}});
    ooa_probe_input input{sizeof(input)};
    input.bytes = converted.data();
    input.byte_count = converted.size();
    input.at_end = 1;
    ooa_access_unit_info info{sizeof(info)};
    CHECK(a.access_unit_probe(&input, &info) == OOA_OK && info.programme_count == 1 &&
          info.programmes[0].stream_type == OOA_PROGRAMME_CONVERTED_FROM_AC3);
    auto* decoded = inspect(a, converted);
    ooa_frame_info frame{sizeof(frame)};
    CHECK(a.frame_info(decoded, &frame) == OOA_OK && frame.base_decoded && frame.signal_count == 2 &&
          frame.sample_count == 1536 && !frame.signals_reconstructed && !frame.scene_bound);
    for (unsigned ch = 0; ch < frame.signal_count; ++ch) {
        ooa_signal_view signal{sizeof(signal)};
        CHECK(a.frame_signal(decoded, ch, &signal) == OOA_OK && signal.sample_count == frame.sample_count &&
              signal.sample_stride == 1 && std::ranges::any_of(std::span(signal.samples, signal.sample_count),
                                                              [](float x) { return x != 0; }));
    }
    a.frame_release(decoded);
    reject(converted, OOA_ACCESS_UNIT, OOA_BINDING_UNRESOLVED, OOA_STAGE_CARRIER, 0);
    auto invalid = converted;
    eac3_fixture::write(invalid, 53, 6, 38); // First undefined AC-3 frmsizecod.
    eac3_fixture::update_crc(invalid);
    reject(invalid, OOA_ACCESS_UNIT, OOA_CORRUPT, OOA_STAGE_BASE, 0);
    const auto dep = eac3_fixture::mono_frame(6, false, false, true).bytes;
    const auto offset = converted.size();
    converted.insert(converted.end(), dep.begin(), dep.end());
    reject(converted, OOA_ACCESS_UNIT, OOA_CORRUPT, OOA_STAGE_BASE, offset);

    auto short_unit = eac3_fixture::mono_frame(6, false, false).bytes;
    short_unit.pop_back();
    reject(short_unit, OOA_ACCESS_UNIT, OOA_CORRUPT, OOA_STAGE_BASE, 0);
    reject(short_unit, OOA_BYTE_STREAM, OOA_TRUNCATED, OOA_STAGE_FRAMING, 0);
    const auto three_blocks = eac3_fixture::mono_frame(3, false, false).bytes;
    reject(three_blocks, OOA_ACCESS_UNIT, OOA_CORRUPT, OOA_STAGE_BASE, three_blocks.size());
    reject(three_blocks, OOA_BYTE_STREAM, OOA_TRUNCATED, OOA_STAGE_FRAMING, three_blocks.size());
}

void screen_recovery(const ooa_api_v1& a, const ooa_decoder_config& cfg) {
    // The single screen-relative slot from the OAMD spatial vectors.
    const Bytes screen{0x01, 0x0c, 0x60, 0x00, 0x18, 0x03, 0xc1, 0x64, 0xa7,
                       0x40, 0x9b, 0x00, 0x40, 0x02, 0x50, 0x00, 0x00};
    ooa_decoder* decoder{};
    CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
    ooa_stream_config config{sizeof(config)};
    auto* frame = first_scene(a, decoder, scene_unit(screen, 1, 0, 1), config);
    a.decoder_destroy(decoder);
    ooa_signal_view signal{sizeof(signal)};
    CHECK(a.frame_signal(frame, 0, &signal) == OOA_OK && signal.sample_count == 1536);

    ooa_render_config target{sizeof(target)};
    target.sample_rate = 48000;
    target.profile = OOA_OAMD_PROFILE;
    target.layout = OOA_5_1_2_TOP_SIDE;
    ooa_renderer* renderer{};
    CHECK(a.renderer_create(&target, &renderer) == OOA_OK);
    std::array<float*, 8> planes{};
    std::vector<float> pcm(planes.size() * signal.sample_count, 2.f);
    std::array<ooa_speaker, 8> speakers{};
    for (unsigned ch = 0; ch < planes.size(); ++ch) {
        planes[ch] = pcm.data() + ch * signal.sample_count;
        ooa_speaker_view view{sizeof(view)};
        CHECK(a.renderer_speaker(renderer, ch, &view) == OOA_OK);
        speakers[speakers.size() - ch - 1] = view.speaker;
    }
    const ooa_audio_buffer buffer{sizeof(buffer), 8, signal.sample_count, planes.data(), nullptr};
    ooa_render_result result{sizeof(result)};
    CHECK(a.renderer_process(renderer, frame, &buffer, &result) == OOA_UNSUPPORTED && !result.committed_frames);
    CHECK(std::ranges::all_of(pcm, [](float x) { return x == 2.f; }));
    ooa_diagnostic diag{sizeof(diag)};
    CHECK(a.renderer_diagnostic(renderer, &diag) == OOA_OK && diag.status == OOA_UNSUPPORTED);
    CHECK(diag.stage == OOA_STAGE_OAMD_RENDER && diag.detail == int(ooa::OamdRenderError::missing_screen));
    CHECK(diag.element_known && !diag.element_index && diag.slot_known && !diag.slot_index);
    CHECK(a.renderer_reset(renderer, 0) == OOA_OK);
    CHECK(a.renderer_diagnostic(renderer, &diag) == OOA_OK && diag.status == OOA_OK);
    a.renderer_destroy(renderer);

    // Retry the retained frame on the same layout wired in reverse order.
    target.layout = OOA_LAYOUT_CUSTOM;
    target.speakers = {speakers.data(), 8, sizeof(ooa_speaker)};
    target.screen_known = 1;
    target.screen_bottom_left = {.20, 0., -.45};
    target.screen_width = .50;
    target.screen_height = 1.10;
    const auto nominal = speakers.front().azimuth;
    speakers.front().azimuth = -110;
    CHECK(a.renderer_create(&target, &renderer) == OOA_UNSUPPORTED && !renderer);
    speakers.front().azimuth = nominal;
    CHECK(a.renderer_create(&target, &renderer) == OOA_OK);
    CHECK(a.renderer_process(renderer, frame, &buffer, &result) == OOA_OK);
    CHECK(result.committed_frames == signal.sample_count);
    constexpr std::array gains{.380663136, 0., .364954248, 0., .703003122, .282555946, .384516216, 0.};
    double peak{};
    double error{};
    for (unsigned i = 0; i < signal.sample_count; ++i) {
        const auto x = signal.samples[i * signal.sample_stride] * std::clamp((int(i) - 576) / 8., 0., 1.);
        peak = std::max(peak, std::abs(x));
        for (unsigned ch = 0; ch < planes.size(); ++ch) {
            const auto expected = x * gains[gains.size() - ch - 1];
            CHECK(std::isfinite(planes[ch][i]));
            error = std::max(error, std::abs(planes[ch][i] - expected));
        }
    }
    CHECK(peak > 0 && error < peak * 2e-6);
    a.renderer_destroy(renderer);
    a.frame_release(frame);
}

// A 5.0 downmix with energy only at bins 13 and 24. The reference
// independently codes both bins below a coupling start of 25. The other
// frame shares them at gains 2^-ch and 2^-(4-ch) (Table E.2.10).
Bytes coupled_bed(bool shared) {
    Bits b;
    b.put(0x0b77, 16);
    b.put(0, 16); // independent 0, fill in frame size below
    b.put(0x3e, 8); // 48 kHz, six blocks, acmod 7
    b.put(16, 5);
    b.put(31, 5);
    b.put(0, 4); // no compression, mixing, info or additional BSI
    b.put(2, 2); // per-block exponents, no AHT
    b.put(0, 10);
    b.put(0b100000, 6); // coupling in use, then reuse
    b.put(0xfff, 12); // D45 for all six coded channels
    for (int i = 1; i < 6; ++i) b.put(0, 12);
    b.put(0, 25); // converter exponents
    b.put(1023, 10); // 16-bit mantissas
    b.put(0, 1);
    const int first = shared ? 13 : 25;
    for (int block = 0; block < 6; ++block) {
        b.put(0, 2); // no dynrng or SPX
        if (!block) {
            b.put(0x3f, 6); // ECPL for all five full-band channels
            b.put(shared ? 0 : 1, 4);
            b.put(0, 5); // end at 73, default grouping
        }
        b.put(0, 1); // reserved
        for (int ch = 0; ch < 5; ++ch) {
            if (block) b.put(0, ch ? 2 : 1); // reuse amplitudes
            else {
                if (shared) {
                    b.put(4 * ch, 5);
                    b.put(4 * (4 - ch), 5);
                }
                b.put(0, 25); // five bands above bin 24
                if (ch)
                    for (int i = 0; i < (shared ? 6 : 4); ++i) b.put(0, 9);
            }
            if (ch) b.put(0, 1);
        }
        if (!block) {
            for (int i = 0; i < 6; ++i) {
                b.put(0, 4);
                const int bins = i ? first - 1 : 73 - first;
                for (int j = 0; j < bins / 12; ++j) b.put(62, 7);
                if (i) b.put(0, 2);
            }
        }
        b.put(0, 1); // no converter SNR
        b.put(0, block ? 1 : 6); // coupling leak
        for (int ch = 0; ch < 5; ++ch) {
            for (int bin = 0; bin < 13; ++bin) b.put(0, 16);
            if (!shared || !ch) {
                b.put(shared ? 4096 : 4096 >> ch, 16);
                for (int bin = 14; bin < 24; ++bin) b.put(0, 16);
                b.put(shared ? 2048 : 2048 >> (4 - ch), 16);
            }
            if (!ch)
                for (int bin = 25; bin < 73; ++bin) b.put(0, 16);
        }
    }
    const auto emdf = scene_emdf(metadata(5, 0b0'0001'00'01'0000001011, 19), 1, 0, 5);
    b.bytes.resize((b.bytes.size() + emdf.size() + 5) & ~size_t{1});
    eac3_fixture::write(b.bytes, 21, 11, b.bytes.size() / 2 - 1);
    eac3_fixture::put_auxiliary_data(b.bytes, emdf);
    return b.bytes;
}

void render_coupled_bed(const ooa_api_v1& a, const ooa_decoder_config& cfg) {
    const auto render = [&](bool shared) {
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_stream_config config{sizeof(config)};
        auto* frame = first_scene(a, decoder, coupled_bed(shared), config);
        CHECK(a.decoder_finish(decoder) == OOA_OK);
        ooa_render_config target{sizeof(target)};
        target.profile = OOA_OAMD_PROFILE;
        target.layout = OOA_5_1;
        target.sample_rate = 48000;
        ooa_renderer* renderer{};
        CHECK(a.renderer_create(&target, &renderer) == OOA_OK);
        std::array<std::vector<float>, 6> pcm;
        std::array<std::array<float, 1536>, 6> scratch{};
        std::array<float*, 6> planes{};
        for (unsigned ch = 0; ch < planes.size(); ++ch) planes[ch] = scratch[ch].data();
        const ooa_audio_buffer buffer{sizeof(buffer), 6, 1536, planes.data(), nullptr};
        while (frame) {
            ooa_frame_info info{sizeof(info)};
            CHECK(a.frame_info(frame, &info) == OOA_OK && info.scene_bound && info.signal_count == 5);
            ooa_render_result result{sizeof(result)};
            CHECK(a.renderer_process(renderer, frame, &buffer, &result) == OOA_OK &&
                  result.committed_frames == info.sample_count);
            for (unsigned ch = 0; ch < planes.size(); ++ch)
                pcm[ch].insert(pcm[ch].end(), planes[ch] + info.codec_valid.begin, planes[ch] + info.codec_valid.end);
            a.frame_release(frame);
            const auto status = a.decoder_receive(decoder, &frame);
            CHECK(status == (frame ? OOA_OK : OOA_END));
        }
        a.renderer_destroy(renderer);
        a.decoder_destroy(decoder);
        return pcm;
    };
    const auto direct = render(false);
    for (unsigned ch = 0; ch < direct.size(); ++ch) {
        CHECK(direct[ch].size() == 1536);
        CHECK(std::ranges::any_of(direct[ch], [](float x) { return x != 0; }) == (ch != 3));
    }
    CHECK(render(true) == direct);
}

void render_diagnostics(const ooa_api_v1& a, const ooa_decoder_config& cfg) {
    ooa_capability_query query{sizeof(query), OOA_CAP_OAMD_RENDER};
    ooa_capability_info cap{sizeof(cap)};
    CHECK(a.query_capability(&query, &cap) == OOA_OK);
    if (!cap.supported) return;

    screen_recovery(a, cfg);

    // Dynamic object: the last bits select explicit divergence or reuse with
    // no predecessor. Strict decoding rejects the unresolved update before a frame can be probed.
    for (bool reuse : {false, true}) {
        const Bytes native{0x01, 0x08, 0x54, 0x00, 0x04, 0x5b, 0x16, 0x01, 0x00, 0xa0,
                           static_cast<uint8_t>(reuse ? 0x68 : 0x66)};
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_stream_config config{sizeof(config)};
        const auto au = scene_unit(native, 1, 0, 1);
        if (reuse) {
            push_scene(a, decoder, au);
            ooa_frame* frame{};
            CHECK(a.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED && !frame);
            CHECK(a.decoder_pending_config(decoder, &config) == OOA_OK);
            CHECK(a.decoder_accept_config(decoder, config.config_id, 0) == OOA_OK);
            CHECK(a.decoder_receive(decoder, &frame) == OOA_BINDING_UNRESOLVED && !frame);
            ooa_diagnostic d{sizeof(d)};
            CHECK(a.decoder_diagnostic(decoder, &d) == OOA_OK && d.stage == OOA_STAGE_BINDING);
            a.decoder_destroy(decoder);
            continue;
        }
        auto* frame = first_scene(a, decoder, au, config);
        a.decoder_destroy(decoder);
        ooa_render_config target{sizeof(target)};
        target.profile = OOA_OAMD_PROFILE;
        target.layout = OOA_5_1;
        target.sample_rate = config.sample_rate;
        for (auto mode : {OOA_TRY_PROCESS, OOA_TRY_PREPARE}) {
            ooa_frame_render_query q{sizeof(q), static_cast<uint32_t>(mode), &target, nullptr};
            ooa_frame_render_info report{sizeof(report)};
            CHECK(a.query_frame_render(frame, &q, &report) == OOA_OK);
            CHECK(report.support == OOA_SUPPORT_YES && report.channel_count == 6);
        }
        a.frame_release(frame);
    }
    render_coupled_bed(a, cfg);

    // Stereo in R/L order qualifies. Change geometry and identity separately.
    ooa_speaker speakers[]{{sizeof(ooa_speaker), OOA_FRONT_RIGHT, 0, 1, -30, 0, 1},
                           {sizeof(ooa_speaker), OOA_FRONT_LEFT, 0, 1, 30, 0, 1}};
    ooa_render_config custom{sizeof(custom)};
    custom.profile = OOA_OAMD_PROFILE;
    custom.sample_rate = 48000;
    custom.layout = OOA_LAYOUT_CUSTOM;
    custom.speakers = {speakers, 2, sizeof(ooa_speaker)};
    ooa_renderer* reversed{};
    CHECK(a.renderer_create(&custom, &reversed) == OOA_OK);
    ooa_speaker_view first{sizeof(first)};
    CHECK(a.renderer_speaker(reversed, 0, &first) == OOA_OK && first.speaker.role == OOA_FRONT_RIGHT);
    a.renderer_destroy(reversed);
    speakers[0].azimuth = -45;
    CHECK(a.renderer_create(&custom, &reversed) == OOA_UNSUPPORTED && !reversed);
    speakers[0].azimuth = -30;
    speakers[0].role = OOA_SIDE_RIGHT;
    CHECK(a.renderer_create(&custom, &reversed) == OOA_UNSUPPORTED && !reversed);

    using Error = ooa::OamdRenderError;
    const auto reject = [&](unsigned layout, const Bytes& trim, Error reason) {
        // SR3.1.0.0: three middle and one upper ISF slots.
        const auto bytes = scene_unit(metadata(4, 0b0'0010'000, 8, trim), 1, 0, 4);
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_stream_config config{sizeof(config)};
        auto* frame = first_scene(a, decoder, bytes, config);
        a.decoder_destroy(decoder);

        ooa_render_config target{sizeof(target)};
        target.sample_rate = 48000;
        target.profile = OOA_OAMD_PROFILE;
        target.layout = layout;
        ooa_renderer* renderer{};
        CHECK(a.renderer_create(&target, &renderer) == OOA_OK);
        std::array<float*, 16> planes{};
        std::vector<float> pcm(planes.size() * 1536);
        for (size_t i = 0; i < planes.size(); ++i) planes[i] = pcm.data() + i * 1536;
        const auto channels = layout == OOA_5_1 ? 6u : layout == OOA_9_1_6 ? 16u : 14u;
        const ooa_audio_buffer buffer{sizeof(buffer), channels, 1536, planes.data(), nullptr};
        ooa_render_result result{sizeof(result)};
        CHECK(a.renderer_process(renderer, frame, &buffer, &result) == OOA_UNSUPPORTED && !result.committed_frames);
        CHECK(result.native_profile_known && result.native_profile == OOA_NATIVE_RENDER_S420_S448_V2);
        ooa_diagnostic diag{sizeof(diag)};
        CHECK(a.renderer_diagnostic(renderer, &diag) == OOA_OK && diag.status == OOA_UNSUPPORTED);
        CHECK(diag.stage == OOA_STAGE_OAMD_RENDER && diag.detail == int(reason));
        CHECK(diag.element_known && !diag.element_index && diag.slot_known && !diag.slot_index);
        CHECK(diag.au_known && !diag.access_unit && diag.bit_known && !diag.origin_known && !diag.issue_known);
        a.frame_release(frame);
        a.renderer_destroy(renderer);
    };

    for (const auto layout : {OOA_7_1_6, OOA_9_1_4, OOA_9_1_6})
        reject(layout, {0}, Error::missing_isf_matrix);
    reject(OOA_5_1, {0x20}, Error::unsupported_warp);
    Bits trim;
    trim.put(2, 7); // custom trim, warp off
    trim.put(0xff, 8); // configurations 0-7 use defaults
    trim.put(0b00'10000'1'0111, 12); // configuration 8: +0.5 listener balance
    trim.put(0, 1);
    reject(OOA_9_1_6, trim.bytes, Error::unsupported_balance);
}

constexpr auto lr = 0b0'0001'00'01'0000000001; // standard L/R

void programme_diagnostics(const ooa_api_v1& a) {
    using Issue = ooa::Eac3SubstreamIssue;
    using eac3_fixture::channel_frame;
    const std::array<std::optional<uint8_t>, 5> later{};
    const auto prefix = channel_frame(1, false, 1024, false, {}, {}, {.later_dynrng = later});
    const eac3_fixture::ChannelCoding selected{.later_dynrng = later, .dither_only = true, .substream_id = 1};
    const auto primary = channel_frame(7, false, 0, false, {}, {}, selected);
    const auto dual = channel_frame(0, false, 0, false, {}, {}, selected);
    const auto dep = [&](unsigned id, unsigned acmod, std::optional<uint16_t> map, bool last = true) {
        return channel_frame(acmod, false, 4096 + 512 * id, true, map, {},
                             {.later_dynrng = later, .substream_id = id, .last_dependent = last});
    };
    const auto join = [](std::initializer_list<Bytes> frames) {
        Bytes bytes;
        for (const auto& frame : frames) bytes.insert(bytes.end(), frame.begin(), frame.end());
        return bytes;
    };

    // One mapped dual mono and two separate dependents encode the same L/R
    // coefficients (4096, 4608). Only the final syncframe carries JOC/OAMD.
    const auto emdf = scene_emdf(metadata(2, lr, 19), 1, 0, 2);
    auto pair = dep(0, 0, 0xa000);
    const auto left = dep(0, 1, 0x8000, false);
    auto right = dep(1, 1, 0x2000);
    eac3_fixture::put_auxiliary_data(pair, emdf);
    eac3_fixture::put_auxiliary_data(right, emdf);
    const auto split = join({prefix, primary, left, right});

    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.intent = OOA_COMPLETE_SCENE;
    cfg.presentation_source_id = 8;
    ooa_decoder* decoder{};
    CHECK(a.decoder_create(&cfg, &decoder) == OOA_UNSUPPORTED && !decoder);
    cfg.presentation_source_id = 1;
    CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
    uint64_t epoch = cfg.epoch;
    const auto decode = [&](const Bytes& unit, size_t owner) {
        ooa_stream_config config{sizeof(config)};
        auto* frame = first_scene(a, decoder, unit, config, epoch);
        ooa_source_view source{sizeof(source)};
        CHECK(a.frame_source(frame, 0, &source) == OOA_OK && source.audio_owner && source.source_byte_offset == owner);
        CHECK(a.decoder_finish(decoder) == OOA_OK);
        std::array<std::vector<float>, 2> pcm;
        while (frame) {
            ooa_frame_info info{sizeof(info)};
            CHECK(a.frame_info(frame, &info) == OOA_OK && info.epoch == epoch && !info.access_unit);
            CHECK(info.scene_bound && info.signal_count == 2 && info.presentation_source_id == 1 &&
                  info.source_byte_offset == prefix.size());
            const auto valid = info.codec_valid;
            CHECK(valid.begin_known && valid.end_known && valid.begin <= valid.end && valid.end <= info.sample_count);
            CHECK(info.start_sample + valid.begin == int64_t(pcm[0].size()));
            for (unsigned i = 0; i < pcm.size(); ++i) {
                ooa_signal_view signal{sizeof(signal)};
                CHECK(a.frame_signal(frame, i, &signal) == OOA_OK && signal.sample_count == info.sample_count);
                for (unsigned n = valid.begin; n < valid.end; ++n)
                    pcm[i].push_back(signal.samples[n * signal.sample_stride]);
            }
            a.frame_release(frame);
            const auto status = a.decoder_receive(decoder, &frame);
            CHECK(status == (frame ? OOA_OK : OOA_END));
        }
        CHECK(pcm[0].size() == 1536);
        return pcm;
    };
    const auto reference = decode(join({prefix, primary, pair}), prefix.size() + primary.size());
    CHECK(reference[0] != reference[1]);
    for (const auto& plane : reference)
        CHECK(std::ranges::any_of(plane, [](float sample) { return sample != 0; }));

    // Swapping only the dependent maps must exchange both reconstructed rows.
    CHECK(a.decoder_reset(decoder, ++epoch) == OOA_OK);
    auto last_left = dep(1, 1, 0x8000);
    eac3_fixture::put_auxiliary_data(last_left, emdf);
    const auto swapped = join({prefix, primary, dep(0, 1, 0x2000, false), last_left});
    const auto reversed = decode(swapped, swapped.size() - last_left.size());
    CHECK(reversed[0] == reference[1] && reversed[1] == reference[0]);

    const auto reject = [&](Issue issue, const Bytes& before, const Bytes& offending, const Bytes& after = {}) {
        CHECK(a.decoder_reset(decoder, ++epoch) == OOA_OK);
        ooa_stream_config config{sizeof(config)};
        a.frame_release(first_scene(a, decoder, split, config, epoch));
        const auto bytes = join({before, offending, after});
        ooa_input input{sizeof(input)};
        input.epoch = epoch;
        input.bytes = bytes.data();
        input.byte_count = bytes.size();
        input.offset_known = 1;
        input.source_byte_offset = (uint64_t{1} << 32) + 93;
        uint64_t used{};
        CHECK(a.decoder_push(decoder, &input, &used) == OOA_OK && used == bytes.size());
        ooa_frame* frame{};
        CHECK(a.decoder_receive(decoder, &frame) == OOA_UNSUPPORTED && !frame);
        ooa_diagnostic diag{sizeof(diag)};
        CHECK(a.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == OOA_UNSUPPORTED &&
              diag.stage == OOA_STAGE_BASE && diag.epoch == epoch);
        CHECK(diag.au_known && diag.access_unit == 1 && diag.sample_known && diag.sample == 1536);
        CHECK(diag.byte_known && diag.source_byte_offset == input.source_byte_offset + before.size() && !diag.bit_known);
        CHECK(diag.written_size >= offsetof(ooa_diagnostic, backend_detail) + sizeof(diag.backend_detail));
        CHECK(diag.backend_known && diag.backend_stage == unsigned(ooa::Eac3DecodeStage::input) &&
              diag.backend_status == unsigned(ooa::Eac3DecodeStatus::unsupported_substream) &&
              diag.backend_detail == int(issue));
        CHECK(a.decoder_push(decoder, &input, &used) == OOA_INVALID_STATE && !used);
        CHECK(a.decoder_reset(decoder, ++epoch) == OOA_OK);
        CHECK(a.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == OOA_OK && !diag.backend_known);
        CHECK(decode(split, split.size() - right.size()) == reference);
    };
    reject(Issue::presentation_not_found, {}, prefix);
    reject(Issue::conflicting_dependent_channels, join({prefix, primary, left}), last_left);
    reject(Issue::dual_mono_with_dependent, join({prefix, dual}), dep(0, 1, 0x8000));
    reject(Issue::dual_mono_dependent_without_channel_map, join({prefix, primary}), dep(0, 0, {}));
    reject(Issue::dual_mono_with_multiple_dependents, prefix, dual, join({left, right}));
    reject(Issue::dual_mono_with_multiple_dependents, join({prefix, primary, left}), dep(1, 0, 0x6000));

    // The 5.1 primary and D0..D2 contribute 6 + 4 + 4 + 2 positions. D3 adds the seventeenth.
    const auto full = join({prefix, channel_frame(7, true, 0, false, {}, {}, selected),
                            dep(0, 6, 0x0380, false), dep(1, 6, 0x0050, false), dep(2, 2, 0x0004, false)});
    reject(Issue::channel_union_exceeds_limit, full, dep(3, 1, 0x0008));
    a.decoder_destroy(decoder);
}

void scene_diagnostics(const ooa_api_v1& a) {
    const auto stereo = metadata(2, lr, 19);
    const auto first = scene_unit(stereo, 1);
    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.intent = OOA_COMPLETE_SCENE;
    access_unit_diagnostics(a, cfg);
    render_diagnostics(a, cfg);
    const auto reject = [&](const Bytes& bytes, ooa_status status, unsigned stage, int detail, bool continued = false) {
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        if (continued) {
            ooa_stream_config config{sizeof(config)};
            a.frame_release(first_scene(a, decoder, first, config));
        }
        push_scene(a, decoder, bytes);
        ooa_frame* frame{};
        const auto got = a.decoder_receive(decoder, &frame);
        ooa_diagnostic diag{sizeof(diag)};
        CHECK(a.decoder_diagnostic(decoder, &diag) == OOA_OK);
        if (got != status || diag.stage != stage || diag.detail != detail)
            std::fprintf(stderr, "got %d stage %u detail %d (expected %d stage %u detail %d)\n",
                         got, diag.stage, diag.detail, status, stage, detail);
        CHECK(got == status && !frame && diag.status == status && diag.stage == stage && diag.detail == detail);
        CHECK(diag.au_known && diag.access_unit == unsigned(continued));
        CHECK(diag.sample_known && diag.sample == (continued ? 1536 : 0));
        CHECK(diag.byte_known && diag.source_byte_offset == (continued ? first.size() : 0));
        CHECK(!diag.backend_known && diag.bit_known == (stage == OOA_STAGE_BINDING || stage == OOA_STAGE_OAMD));
        a.decoder_destroy(decoder);
    };

    using Binding = ooa::JocBindingStatus;
    const auto two_lfes = metadata(4, 0b0'0001'01'000'01'0000000101'1, 23); // L/R/LFE, then LFE
    const auto second_lfe = metadata(3, 0b0'0001'00'01'1000000001, 19); // L/R/LFE2
    reject(scene_unit(second_lfe, 1, 0, 2, Lfe::second), OOA_UNSUPPORTED, OOA_STAGE_RECONSTRUCTION,
           int(ooa::JocSignalStatus::incompatible_base_layout));
    for (const auto& layout : {two_lfes, second_lfe})
        reject(scene_unit(layout, 1), OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::unsupported_lfe_assignment));

    const auto nonstandard = metadata(2, 0b0'0001'00'00'00000000000000011, 26); // same L/R slots
    const auto category = metadata(2, 0b0'1001'00'01'0000000001'0000'10000000, 31); // L/R plus reserved category
    const auto isf = metadata(2, 0b0'0010'111, 8); // reserved ISF format 7
    for (const auto& layout : {nonstandard, category, isf})
        reject(scene_unit(layout, 1), OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::unresolved_program));
    reject(scene_unit(nonstandard, 2), OOA_BINDING_UNRESOLVED, OOA_STAGE_OAMD, OOA_ISSUE_UNVERIFIED_NONSTANDARD_ORDER, true);
    reject(scene_unit(category, 2), OOA_BINDING_UNRESOLVED, OOA_STAGE_OAMD, OOA_ISSUE_RESERVED_PROGRAM_CATEGORY, true);
    // A reserved ISF format clears the slot map. A sequence restart also forces a boundary.
    for (const auto& next : {scene_unit(isf, 2), scene_unit(nonstandard, 0)})
        reject(next, OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::unresolved_program), true);

    reject(scene_unit(stereo, 1, 0, 1), OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::incompatible_rows));
    const auto lr_lfe = metadata(3, 0b0'0001'00'01'0000000101, 19);
    reject(scene_unit(lr_lfe, 1), OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::missing_lfe));
    reject(scene_unit(stereo, 1, 0, 2, Lfe::primary), OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING,
           int(Binding::unexpected_lfe));
    auto missing = first;
    // cfg0, two rows, sequence 1, both side_info_present flags clear.
    const Bytes absent_rows{0x00, 0x80, 0x00, 0x04};
    eac3_fixture::put_auxiliary_data(missing, container(11, stereo, {}, {}, absent_rows));
    reject(missing, OOA_UNSUPPORTED, OOA_STAGE_RECONSTRUCTION, int(ooa::JocSignalStatus::missing_matrix));

    auto version = stereo;
    eac3_fixture::write(version, 0, 2, 1);
    reject(scene_unit(version, 1), OOA_UNSUPPORTED, OOA_STAGE_OAMD, int(ooa::OamdError::unsupported_version));
    auto unknown = stereo;
    eac3_fixture::write(unknown, 31, 4, 3); // first element ID after the L/R programme
    reject(scene_unit(unknown, 1), OOA_UNSUPPORTED, OOA_STAGE_OAMD, OOA_ISSUE_UNKNOWN_ELEMENT);
    // Reserved fields remain binding errors, independent of the warp code.
    reject(scene_unit(metadata(2, lr, 19, {0}, true), 1),
           OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::unresolved_program));
    reject(scene_unit(metadata(2, lr, 19, {0x08}), 1),
           OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, int(Binding::unresolved_program));
    // Reserved warp and reserved global trim in the same element.
    reject(scene_unit(metadata(2, lr, 19, {0x66}), 1),
           OOA_BINDING_UNRESOLVED, OOA_STAGE_OAMD, OOA_ISSUE_RESERVED_TRIM);

    for (unsigned warp : {2u, 3u}) {
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_stream_config config{sizeof(config)};
        const auto native = metadata(2, lr, 19, {static_cast<uint8_t>(warp << 5)});
        auto* frame = first_scene(a, decoder, scene_unit(native, 1, 3), config);
        ooa_frame_info info{sizeof(info)};
        CHECK(a.frame_info(frame, &info) == OOA_OK && info.signals_reconstructed && info.scene_bound);
        ooa_control_view trim{sizeof(trim)};
        CHECK(a.frame_control(frame, 1, &trim) == OOA_OK && trim.trim_present && trim.warp_mode == warp);
        ooa_issue_view issue{sizeof(issue)};
        CHECK(a.frame_issue(frame, trim.source_index, 0, &issue) == OOA_OK &&
              issue.issue == OOA_ISSUE_RESERVED_WARP && issue.payload_bit == trim.body_bit_offset);
        a.frame_release(frame);
        a.decoder_destroy(decoder);
    }

    auto shifted_carrier = eac3_fixture::mono_frame(6, false, false).bytes;
    eac3_fixture::put_auxiliary_data(shifted_carrier, container(11, stereo, 1, {}, two_row_joc));
    reject(shifted_carrier, OOA_UNSUPPORTED, OOA_STAGE_CARRIER, OOA_CARRIER_SHIFTED_JOC);
    auto partial = eac3_fixture::mono_frame(6, false, false).bytes;
    eac3_fixture::put_auxiliary_data(partial, container(11, stereo, {}, 64, two_row_joc));
    reject(partial, OOA_UNSUPPORTED, OOA_STAGE_CARRIER, OOA_CARRIER_PARTIAL_JOC);
    auto short_group = eac3_fixture::mono_frame(3, false, false).bytes;
    eac3_fixture::put_auxiliary_data(short_group, container(11, stereo, {}, {}, two_row_joc));
    auto short_groups = short_group;
    short_groups.insert(short_groups.end(), short_group.begin(), short_group.end());
    reject(short_groups, OOA_UNSUPPORTED, OOA_STAGE_CARRIER, OOA_CARRIER_SHORT_FRAME);
}

void scene_timing(const ooa_api_v1& a, unsigned code, unsigned rate) {
    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.intent = OOA_COMPLETE_SCENE;
    const auto stereo = metadata(2, lr, 19);
    for (unsigned downmix = 0; downmix < 5; ++downmix) {
        const unsigned delay = downmix >= 3 ? 1217 : 577;
        const unsigned tail = downmix >= 3 ? 2432 : 1152;
        const unsigned profile = downmix < 3 ? OOA_SIGNAL_UNSHIFTED :
                                 rate == 48000 ? OOA_SIGNAL_PHASE_48K_V1 : OOA_SIGNAL_PHASE_HZ_V1;
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_stream_config config{sizeof(config)};
        const auto input = scene_unit(stereo, 1, downmix, 2, Lfe::none, code, rate <= 24000);
        auto* frame = first_scene(a, decoder, input, config);
        CHECK(config.sample_rate == rate);
        CHECK(config.downmix_known && config.downmix_config == downmix && config.signal_profile_known &&
              config.signal_profile == profile && config.delay_samples == delay && config.tail_samples == tail);
        CHECK(a.decoder_finish(decoder) == OOA_OK);
        int64_t start = -int64_t(delay);
        unsigned valid = 0;
        while (frame) {
            ooa_frame_info info{sizeof(info)};
            CHECK(a.frame_info(frame, &info) == OOA_OK && info.scene_bound && info.signal_profile == profile);
            CHECK(info.sample_rate == rate);
            CHECK(info.start_sample == start && info.delay_samples == delay && info.tail_samples == tail);
            CHECK(info.filter_tail == (start >= 0) && info.codec_valid.begin_known && info.codec_valid.end_known);
            // The final phase-shift tail block starts past the end of the source.
            CHECK(info.codec_valid.begin == (start < 0 ? delay : 0u));
            CHECK(info.codec_valid.end == (start < 0 ? 1536u : start < 1536 ? delay : 0u));
            valid += info.codec_valid.end - info.codec_valid.begin;
            start += info.sample_count;
            a.frame_release(frame);
            const auto status = a.decoder_receive(decoder, &frame);
            CHECK(status == (frame ? OOA_OK : OOA_END));
        }
        CHECK(valid == 1536 && start == 1536 + int64_t(tail) - delay);
        a.decoder_destroy(decoder);
    }
}

void continuous_scene_clock(const ooa_api_v1& a) {
    // Keep the JOC sequence continuous. Only the first AU has a 90 kHz
    // timestamp. All six PCM clocks and the PTS clock divide 70,560,000 Hz.
    constexpr int64_t clock = 70560000;
    constexpr ooa_time anchor{-3023, {1, 90000}, 1, 0};
    const auto check_time = [](ooa_time time, int64_t ticks) {
        CHECK(time.valid && time.ticks * time.time_base.num * clock == ticks * time.time_base.den);
    };
    struct Segment { unsigned rate, code, downmix; };
    constexpr Segment segments[]{{48000, 0, 4}, {22050, 1, 4}, {44100, 1, 4},
                                 {32000, 2, 0}, {16000, 2, 0}, {24000, 0, 4}};
    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.intent = OOA_COMPLETE_SCENE;
    ooa_decoder* decoder{};
    CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
    const auto stereo = metadata(2, lr, 19);
    int64_t start = anchor.ticks * (clock / anchor.time_base.den);
    unsigned accepted = 0;
    int64_t delivered = 0;
    for (unsigned i = 0; i < std::size(segments); ++i) {
        const auto [rate, code, downmix] = segments[i];
        const auto bytes = scene_unit(stereo, i + 1, downmix, 2, Lfe::none, code, rate <= 24000);
        ooa_input input{sizeof(input)};
        input.epoch = i ? i - 1 : 0;
        input.bytes = bytes.data();
        input.byte_count = bytes.size();
        if (!i) input.pts = anchor;
        uint64_t used{};
        CHECK(a.decoder_push(decoder, &input, &used) == OOA_OK && used == bytes.size());
        const bool last = i + 1 == std::size(segments);
        if (last) CHECK(a.decoder_finish(decoder) == OOA_OK);
        for (;;) {
            ooa_frame* frame{};
            const auto status = a.decoder_receive(decoder, &frame);
            if (status == (last ? OOA_END : OOA_NEED_INPUT)) break;
            if (status == OOA_CONFIG_CHANGED) {
                if (i) start += 1536 * (clock / segments[i - 1].rate);
                ooa_stream_config pending{sizeof(pending)};
                CHECK(a.decoder_pending_config(decoder, &pending) == OOA_OK);
                CHECK(accepted == i && pending.sample_rate == rate && pending.start_sample == delivered);
                check_time(pending.pts, start);
                CHECK(a.decoder_accept_config(decoder, pending.config_id, accepted) == OOA_OK);
                ++accepted;
                continue;
            }
            CHECK(status == OOA_OK && frame);
            ooa_frame_info info{sizeof(info)};
            CHECK(a.frame_info(frame, &info) == OOA_OK && accepted && info.epoch == accepted - 1);
            const int64_t offset = info.start_sample - 1536 * int64_t(info.epoch);
            check_time(info.pts, start + offset * (clock / segments[info.epoch].rate));
            CHECK(info.source_pts.valid == (info.epoch == 0));
            if (info.codec_valid.begin < info.codec_valid.end) {
                CHECK(info.start_sample + info.codec_valid.begin == delivered);
                delivered += info.codec_valid.end - info.codec_valid.begin;
            }
            a.frame_release(frame);
        }
    }
    CHECK(accepted == std::size(segments) && delivered == 1536 * int64_t(accepted));
    a.decoder_destroy(decoder);
}

} // namespace
int main() {
    ooa_api_v1 a{};
    CHECK(ooa_get_api(1, 0, sizeof(a), &a) == OOA_OK);
    ooa_capability_query q{sizeof(q), OOA_CAP_DECODE};
    ooa_capability_info cap{sizeof(cap)};
    CHECK(a.query_capability(&q, &cap) == OOA_OK);
    if (!cap.supported)
        return 0;
    timed_updates(a, {}, {}, 512);
    timed_updates(a, 27, 1200, 1227);
    timed_updates(a, 600, {}, {});
    auto joc = two_row_joc;
    eac3_fixture::write(joc, 12, 8, (5 << 5) | 17);
    auto au = access_unit(14, joc, {}, {});
    auto* frame = inspect(a, au, OOA_CLIP_ETSI_103420);
    ooa_frame_info info{sizeof(info)};
    q.feature = OOA_CAP_JOC;
    CHECK(a.query_capability(&q, &cap) == OOA_OK);
    encoded_source_marker(a, cap.supported);
    if (cap.supported) {
        programme_diagnostics(a);
        scene_diagnostics(a);
        if (a.abi_minor >= 125) {
            continuous_scene_clock(a);
            scene_timing(a, 0, 24000);
            scene_timing(a, 1, 22050);
            scene_timing(a, 2, 16000);
        }
        scene_timing(a, 0, 48000);
        if (a.abi_minor >= 116) {
            scene_timing(a, 1, 44100);
            scene_timing(a, 2, 32000);
        }
    }
    CHECK(a.frame_info(frame, &info) == OOA_OK && info.joc_decoded == cap.supported && !info.oamd_decoded &&
          !info.inspect_oamd_source.known && !info.inspect_joc_source.error_bit_known &&
          info.carrier_status == OOA_CARRIER_MISSING_OAMD);
    check_payload(a, frame, info.inspect_joc_source, au, joc);
    unsigned clip_records = 0;
    for (unsigned i = 0; i < info.gain_count; ++i) {
        ooa_gain_view gain{sizeof(gain)};
        CHECK(a.frame_gain(frame, i, &gain) == OOA_OK);
        if (gain.kind == OOA_GAIN_CLIP) {
            ++clip_records;
            CHECK(gain.raw_x == 5 && gain.raw_y == 17 && gain.policy == OOA_CLIP_ETSI_103420 &&
                  !gain.applied && !gain.ramp_known);
        }
    }
    CHECK(clip_records == cap.supported);
    a.frame_release(frame);
    const uint8_t bad[]{0xff, 0xff};
    for (unsigned id : {11u, 14u}) {
        auto au = access_unit(id, bad, {}, {});
        auto* f = inspect(a, au);
        ooa_frame_info info{sizeof(info)};
        CHECK(a.frame_info(f, &info) == OOA_OK);
        const auto& loc = id == 11 ? info.inspect_oamd_source : info.inspect_joc_source;
        check_payload(a, f, loc, au, bad);

        if (id == 11 || cap.supported)
            CHECK(loc.error_bit_known && loc.error_bit == loc.source_bit_offset);
        CHECK(id == 11 ? !info.inspect_joc_source.known : !info.inspect_oamd_source.known);
        a.frame_release(f);
    }
}
