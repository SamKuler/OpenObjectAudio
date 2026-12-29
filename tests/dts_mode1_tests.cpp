// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/hd_objects.hpp"
#include "../src/dts/hd_fold.hpp"
#include "../src/dts/spatial_codes.hpp"
#include "fixtures/dts_mode1.hpp"
#include <ooa/dts_access_unit.hpp>

#ifdef OOA_TEST_DTS
#include <ooa/dts_decoder.hpp>
#endif
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

auto parse(const Bytes& extension, bool small = false) {
    const auto data = mode1::packet(extension, false, sample, small);
    const auto unit = inspect_dts_access_unit(data, true);
    CHECK(unit.status == DtsProbeStatus::frame_ready);
    return dts::decode_hd_objects(unit.hd.assets[0].xll, std::span(data).subspan(unit.exss_offset));
}

void geometry() {
    for (unsigned count : {1, 2, 4}) {
        for (unsigned frame : {0, 1}) {
            const auto decoded = parse(mode1::tail(count, frame));
            CHECK(decoded.error.empty() && decoded.count == count);
            CHECK(decoded.points[0].auxiliary == (count == 1));
            CHECK(decoded.objects.segments == 4 && decoded.heights.segments == 2);
            const auto scale = count == 2 ? 16 : 1;
            for (unsigned c = 0; c < count + 4; ++c) {
                const auto& plane = c < count ? decoded.objects.pcm[c] : decoded.heights.pcm[c - count];
                for (unsigned i = 0; i < 512; ++i)
                    CHECK(plane[i] == scale * mode1::sample(c, i, frame));
            }
        }
    }
}

// One layer may change its precision and protection independently of
// both the bed and the other layer. Compare with the pre-split signals.
void layer_precision() {
    for (unsigned crc = 0; crc <= 3; ++crc) {
        const mode1::Packing variable{{0, 3, 9, 15, 4}, 0, crc};
        const mode1::Packing fixed{{7, 7, 7, 7, 7}, 7, 3 - crc, 2};
        for (bool swap : {false, true}) {
            const auto objects = swap ? fixed : variable;
            const auto heights = swap ? variable : fixed;
            const auto data = mode1::waveforms(mode1::metadata(5, 0, 58, mode1::Mapping::mixed),
                                               5, 0, false, objects, heights);
            const auto decoded = parse(data);
            CHECK(decoded.error.empty() && decoded.count == 5 && decoded.position_mask == 18);
            for (unsigned c = 0; c < 9; ++c) {
                const auto& plane = c < 5 ? decoded.objects.pcm[c] : decoded.heights.pcm[c - 5];
                const int step = 1 << (c < 5 ? objects.reduction : heights.reduction);
                for (unsigned t = 0; t < 512; ++t)
                    CHECK(plane[t] == mode1::sample(c, t, 0) / step * step);
            }
        }
    }

    constexpr mode1::Packing packed{{4, 4, 4, 4}, 4, 2};
    const auto prefix = mode1::metadata(2, 1);
    // A private layer carries its own precision. Scale each source only
    // once, after all low bits have been restored.
    auto mixed = prefix;
    mode1::append(mixed, mode1::layer(2, 0, 1, 16, false, packed));
    mode1::append(mixed, mode1::layer(4, 2, 1, 18, false, {{2, 0, 7, 5}, 0, 1}));
    while (mixed.size() % 4) mixed.push_back(0);
    const auto restored = parse(mixed);
    CHECK(restored.error.empty() && restored.objects.bits == 16 && restored.heights.bits == 18);
    for (unsigned t = 0; t < 512; ++t) {
        for (unsigned c = 0; c < 2; ++c)
            CHECK(restored.objects.pcm[c][t] == 256 * mode1::sample(c, t, 1));
        for (unsigned c = 0; c < 4; ++c)
            CHECK(restored.heights.pcm[c][t] == 64 * mode1::sample(2 + c, t, 1));
    }

    const auto valid = mode1::waveforms(prefix, 2, 1, false, packed, packed);
    const auto first = prefix.size();
    const auto second = first + mode1::layer(2, 0, 1, 20, false, packed).size();
    // Corrupt the last segment of each layer. Both layers are rejected
    // together, even when the first has already been reconstructed.
    for (bool object : {false, true}) {
        const auto end = object ? second : second + mode1::layer(4, 2, 1, 20, false, packed).size();
        const unsigned low_bytes = object ? 128 : 512;
        for (bool low : {false, true}) {
            auto bad = valid;
            bad.at(end - 8 - (low ? 0 : low_bytes + 2)) ^= 1;
            const auto rejected = parse(bad);
            CHECK(rejected.count == 0 && rejected.objects.bits == 0 && rejected.heights.bits == 0);
            CHECK(rejected.error == (low ? "dts_xll_lsb_crc" : "dts_xll_msb_crc"));
        }
    }
    auto inconsistent = packed;
    inconsistent.fixed = 5;
    CHECK(parse(mode1::waveforms(prefix, 2, 1, false, packed, inconsistent)).error
          == "invalid_dts_xll_lsb_width");
}

// Independent side-facet calibration and directions across
// the rear seam, virtual ring and coplanar cap.
void position_geometry() {
    constexpr auto position = mode1::Mapping::position;
    const auto indirect = parse(mode1::tail(2, 0, 58, position));
    CHECK(indirect.error.empty() && indirect.position_mask == 3 && indirect.points[0].azimuth == 97);
    const auto direct = parse(mode1::tail(2, 0, 58, position, 36));
    CHECK(direct.error.empty() && direct.points[0].direct);
    CHECK(std::abs(direct.points[0].gains[1] - 0.950391231611) < 1e-10);
    CHECK(direct.points[0].gains[0] == 0 && direct.points[0].gains[4] == 0);
    CHECK(!parse(mode1::tail(2, 0, 58, position, 33)).error.empty());
    CHECK(!parse(mode1::tail(1, 0, 58, mode1::Mapping::five_one)).error.empty()); // 7.1 carrier
    CHECK(!parse(mode1::tail(1, 0), true).error.empty()); // 5.1 carrier
    const auto small = parse(mode1::tail(1, 0, 58, mode1::Mapping::five_one), true);
    CHECK(small.error.empty() && small.count == 1 && !small.has_heights() && !small.position_mask);
    CHECK(small.heights.segments == 0 && small.points[0].gains[0] == 27571.0 / 32768);
    for (bool whole : {false, true}) {
        constexpr unsigned mirror[]{0, 2, 1, 3, 5, 4, 7, 6};
        for (int a = 0; a <= 120; ++a) {
            for (int e = 0; e <= 60; ++e) {
                const auto g = dts::position_fold(1.5 * a, 1.5 * e, whole);
                const auto opposite = dts::position_fold(-1.5 * a, -1.5 * e, whole);
                double energy = 0;
                for (unsigned c = 0; c < g.size(); ++c) {
                    CHECK(g[c] >= 0 && std::abs(g[c] - opposite[mirror[c]]) < 1e-10);
                    energy += g[c] * g[c];
                }
                CHECK(g[3] == 0 && std::abs(energy - 1) < 1e-12);
            }
        }
    }
    // Distinguish equal weight per containing triple from a single cap triangulation.
    CHECK(std::abs(dts::position_fold(0, 90, false)[0] - 0.27407208582) < 1e-10);
    // The rear chord intersection is inside three triangles and on the
    // boundary of ten others. Weight = 3 + 10/2 = 8. The -30 degree vertex
    // gets 1/6 from one interior triangle, the -90 vertex 5 * (1/3) / 2.
    const auto rear = dts::position_fold(-180, 60, true);
    CHECK(std::abs(rear[1] - std::sqrt(1. / 48)) < 1e-12);
    CHECK(std::abs(rear[6] - std::sqrt(5. / 48)) < 1e-12);
    // Every coded azimuth at the zenith and nadir names the same direction.
    for (bool whole : {false, true})
        for (unsigned e : {0u, 120u}) {
            const auto pole = dts::position_fold(dts::azimuth_degrees(0), dts::elevation_degrees(e), whole);
            for (unsigned a = 1; a < 240; ++a) {
                const auto g = dts::position_fold(dts::azimuth_degrees(a), dts::elevation_degrees(e), whole);
                for (unsigned c = 0; c < g.size(); ++c) CHECK(std::abs(g[c] - pole[c]) < 1e-12);
            }
        }
    CHECK(std::abs(dts::position_fold(-90, 63, false)[1] - 0.41378668) < 1e-7);
}

void boundaries() {
    const auto valid = mode1::tail(4, 0);
    const auto marker = mode1::metadata(4, 0).size();
    const auto second = marker + mode1::layer(4, 0, 0, 24).size();
    const auto damage = [&](std::size_t at) {
        auto packet = valid;
        packet.at(at) ^= 1;
        const auto result = parse(packet);
        CHECK(!result.error.empty() && result.count == 0);
    };
    damage(marker - 1);
    for (const auto start : {marker, second}) {
        const auto common = start + 1;
        const auto set = common + (start == marker ? 13 : 14);
        const auto navi = set + (start == marker ? 10 : 16);
        damage(start);
        damage(common);
        damage(set - 1);
        damage(navi - 1);
        damage(navi);
    }
    damage(second - 1); // Inside layer 1 after the last segment.
    damage(valid.size() - 1); // Outer padding.
    for (auto cut : {marker, second, second + 16, valid.size() - 4}) {
        Bytes truncated(valid.begin(), valid.begin() + cut);
        while (truncated.size() % 4) truncated.push_back(0);
        CHECK(!parse(truncated).error.empty());
    }
    auto mismatched = mode1::metadata(1, 0);
    mode1::append(mismatched, mode1::layer(2, 0, 0, 24));
    mode1::append(mismatched, mode1::layer(4, 2, 0, 24));
    while (mismatched.size() % 4) mismatched.push_back(0);
    CHECK(parse(mismatched).error == "unsupported_dts_hd_object_waveforms");
    for (unsigned code : {0, 62, 63}) {
        auto data = mode1::tail(1, 0, code);
        CHECK(parse(data).error == "unsupported_dts_mode1_fold_gain");
    }
}

#ifdef OOA_TEST_DTS
// Forward-mix four distinct overhead tracks and moving mono sources into a
// known 7.1 master. Work in coded order, independently of the decoder's map.
void recover_master(unsigned count) {
    DtsDecoder reader(DtsPresentation::hd_mode1_v1);
    DtsDecoder independent(DtsPresentation::hd_mode1_v1);
    for (unsigned frame : {0, 1}) {
        const auto signal = [&](unsigned c, unsigned t) {
            return mode1::sample(c, t, frame) * (count == 2 ? 16 : 1);
        };
        const auto mix = [&](unsigned c, unsigned t) {
            int value = sample(c, t);
            const auto add = [&](unsigned channel, unsigned source, double gain) {
                if (channel == c) value += static_cast<int>(std::floor(signal(source, t) * gain + 0.5));
            };
            if (frame) add(6, 0, 1);
            else {
                add(0, 0, 27571.0 / 32768);
                add(1, 0, 13818.0 / 32768);
                add(2, 0, 13818.0 / 32768);
            }
            if (count >= 2) add(frame ? 2 : 7, 1, 1);
            if (count == 4) {
                add(1, 2, 1);
                add(6, 3, frame ? 1642.0 / 32768 : 1);
                add(7, 3, frame ? 1 : 1843.0 / 32768);
            }
            constexpr unsigned pair[]{1, 2, 6, 7};
            for (unsigned i = 0; i < 4; ++i)
                add(pair[i], count + i, count == 1 ? 1 : 23170.0 / 32768);
            return value;
        };
        const auto layer = mode1::waveforms(mode1::metadata(count, frame), count, frame, false,
                                            {{5, 5, 5, 5}, 5, 2}, {{1, 4, 12, 0}, 0, 3});
        const auto packet = mode1::packet(layer, false, mix);
        const auto out = reader.decode(packet);
        CHECK(out && out.channels == 12 && out.objects.size() == count);

        // Construction 17, no Core or ExSS speaker mask. LR precede
        // two interchangeable centre signals. The unused version would
        // need a Core reference and has an unrelated waveform. Reorder
        // the two surround sets relative to the ordinary MA packet.
        Bytes body;
        append_sets(body, {{.channels=2, .first_channel=1, .mask=6, .primary=true},
                           {.channels=1, .first_channel=0, .mask=1, .residual=frame!=0,
                            .replacement=1, .active=frame==0},
                           {.channels=1, .first_channel=8, .mask=1, .residual=frame==0,
                            .primary=true, .replacement=1, .active=frame!=0},
                           {.channels=1, .first_channel=3, .mask=0x20, .primary=true},
                           {2, 6, 0x180}, {2, 4, 0x600}},
                    24, false, {}, [&](unsigned ch, unsigned i) {
                        return ch == 8 * frame ? mix(0, i) : ch == 0 || ch == 8 ? -sample(0, i) : mix(ch, i);
                    });
        while ((14 + body.size()) % 4) body.push_back(0);
        mode1::append(body, layer);
        const auto data = wrap_xll(xll_frame(body, 6), 8, 24, false, true, 512, true, std::nullopt);
        const auto repacked = independent.decode(data);
        CHECK(repacked && !repacked.hd_core_residual && !repacked.compatibility_fallback);
        CHECK(repacked.pcm == out.pcm && repacked.speakers == out.speakers && repacked.objects.size() == count);
        for (unsigned j = 0; j < count; ++j)
            CHECK(repacked.objects[j].index == j && repacked.objects[j].pcm == out.objects[j].pcm &&
                  repacked.objects[j].azimuth_degrees == out.objects[j].azimuth_degrees &&
                  repacked.objects[j].elevation_degrees == out.objects[j].elevation_degrees);
        constexpr unsigned coded[]{1, 2, 0, 3, 4, 5, 6, 7};
        for (unsigned i = 0; i < 512; ++i) {
            for (unsigned c = 0; c < 8; ++c)
                CHECK(out.pcm[12 * i + c] * 0x1p23 == sample(coded[c], i));
            for (unsigned c = 0; c < 4; ++c)
                CHECK(out.pcm[12 * i + c + 8] * 0x1p23 == signal(count + c, i));
            for (unsigned c = 0; c < count; ++c)
                CHECK(out.objects[c].pcm[i] * 0x1p23 == signal(c, i));
        }
    }
}

// Forward-mix a known D0 signal into C, L, R on a single 5.1 set. The
// six-channel mapping places LFE last in the stream and fourth in PCM.
void small_bed() {
    const auto mix = [](unsigned ch, unsigned t) {
        const double gain = ch == 0 ? 27571 : ch <= 2 ? 13818 : 0;
        return sample(ch, t) + int(std::floor(mode1::sample(0, t, 0) * gain / 32768 + 0.5));
    };
    const auto data = mode1::packet(mode1::tail(1, 0, 58, mode1::Mapping::five_one), false, mix, true);
    DtsDecoder reader(DtsPresentation::hd_objects_v1);
    const auto out = reader.decode(data);
    CHECK(out && out.channels == 6 && !out.standard_heights && out.hd_fold == DtsHdFold::explicit_rows);
    constexpr unsigned order[]{1, 2, 0, 5, 3, 4};
    for (unsigned t = 0; t < 512; ++t)
        for (unsigned ch = 0; ch < 6; ++ch)
            CHECK(out.pcm[t * 6 + ch] * 0x1p23 == sample(order[ch], t));
    Bytes split;
    append_sets(split, {{3, 0, 7}, {1, 5, 0x20}, {2, 3, 0x18}}, 24, false, {}, mix);
    while ((14 + split.size()) % 4) split.push_back(0);
    mode1::append(split, mode1::tail(1, 0, 58, mode1::Mapping::five_one));
    const auto repacked = DtsDecoder{DtsPresentation::hd_objects_v1}.decode(wrap_xll(xll_frame(split, 3), 6, 24));
    CHECK(repacked && repacked.speakers == out.speakers && repacked.pcm == out.pcm);
    CHECK(repacked.objects.size() == 1 && repacked.objects[0].pcm == out.objects[0].pcm);
    CHECK(!reader.decode(mode1::packet(mode1::tail(1, 0))));
    reader.reset();
    CHECK(reader.decode(mode1::packet(mode1::tail(1, 0))));
    CHECK(!reader.decode(data));
}

void reference_assignment() {
    // Recalculate the channel-set checksum after changing Ls/Rs into
    // Lss/Rss (or vice versa). The reference fold requires the coded roles.
    for (bool small : {false, true}) {
        const auto layout = small ? mode1::Mapping::five_one : mode1::Mapping::rows;
        const auto data = mode1::packet(mode1::tail(1, 0, 58, layout), false, sample, small);
        const auto unit = inspect_dts_access_unit(data, true);
        const auto& asset = unit.hd.assets[0];
        const auto offset = unit.exss_offset + asset.components[0].byte_offset + asset.components[0].header_bytes;
        Bits set;
        set.data.assign(data.begin() + offset, data.begin() + offset + 14);
        set.data[5] ^= 0x30; // Bits 42..52, mask xor 0x618.
        set.data[6] ^= 0xc0;
        set.crc();
        auto swapped = data;
        std::copy(set.data.begin(), set.data.end(), swapped.begin() + offset);
        const auto conflict = inspect_dts_access_unit(swapped, true);
        CHECK(conflict.status == DtsProbeStatus::frame_ready);
        CHECK(conflict.hd.assets[0].xll.direct_speaker_mask == (small ? 0x627u : 0x1bfu));
        DtsDecoder reader(DtsPresentation::hd_objects_v1);
        CHECK(reader.decode(data));
        const auto rejected = reader.decode(swapped);
        CHECK(!rejected && rejected.failure == DtsDecodeFailure::unsupported_heights);
        CHECK(rejected.pcm.empty() && rejected.objects.empty());
        reader.reset();
        CHECK(!reader.preroll(swapped));
    }
}

void position_history() {
    const auto ext = mode1::tail(2, 0, 58, mode1::Mapping::position);
    const auto first = mode1::packet(ext);
    const auto second = mode1::packet(mode1::tail(2, 1, 58, mode1::Mapping::position));
    DtsDecoder reader(DtsPresentation::hd_objects_v1);
    auto a = reader.decode(first);
    auto b = reader.decode(second);
    CHECK(a && b && a.hd_fold == DtsHdFold::position && b.hd_fold == DtsHdFold::position);
    constexpr double left[]{.915177954699, .130516743632, .130516743632, 0, .342959067018, 0, .103726317042, 0};
    constexpr unsigned mirror[]{1, 0, 2, 3, 5, 4, 7, 6};
    constexpr unsigned order[]{1, 2, 0, 3, 4, 5, 6, 7};
    constexpr int top[]{2, 3, -1, -1, -1, -1, 4, 5};
    for (unsigned t = 0; t < 512; ++t)
        for (unsigned ch = 0; ch < 8; ++ch) {
            const auto estimate = [&](unsigned frame, double blend) {
                const auto wave = [&](int n) { return 16 * mode1::sample(n, t, frame); };
                const double l = left[ch] * (1 - blend) + (ch == 0 ? blend : 0);
                const double r = left[mirror[ch]] * (1 - blend) + (ch == 1 ? blend : 0);
                const auto h = top[ch] < 0 ? 0 : std::floor(wave(top[ch]) * (23170. / 32768) + .5);
                return (sample(order[ch], t) - l * wave(0) - r * wave(1) - h) / 0x1p23;
            };
            CHECK(std::abs(a.pcm[t * 12 + ch] - estimate(0, 0)) < 1e-9);
            CHECK(std::abs(b.pcm[t * 12 + ch] - estimate(1, t / 512.)) < 1e-9);
        }
    reader.reset();
    const auto fresh = reader.decode(second);
    CHECK(fresh && fresh.pcm != b.pcm);
    for (bool residual : {false, true}) {
        reader.reset();
        CHECK(reader.preroll(mode1::packet(ext, residual)));
        CHECK(reader.decode(second).pcm == b.pcm);
    }
    // Coded and position-derived rows have independent histories.
    reader.reset();
    CHECK(reader.decode(first));
    CHECK(reader.decode(mode1::packet(mode1::tail(2, 0))).hd_fold == DtsHdFold::explicit_rows);
    CHECK(reader.decode(second).pcm == fresh.pcm);
}

// Two positional points move over consecutive AUs: one through the zenith
// from front to back, one across the rear seam at 60 degrees elevation,
// where it switches from the spread to the direct option at a fixed
// position. Each column of the master comes back within the rounding of
// the forward mix, with every gain ramping from the previous AU's target.
void position_trajectory() {
    struct Point { double azimuth, elevation; unsigned options; };
    constexpr Point path[][2]{
        {{0, 85.5, 32}, {175.5, 60, 32}}, {{0, 87, 32}, {177, 60, 32}},
        {{0, 88.5, 32}, {178.5, 60, 32}}, {{0, 90, 32}, {-180, 60, 32}},
        {{-180, 88.5, 32}, {-180, 60, 36}}, {{-180, 87, 32}, {-178.5, 60, 36}},
        {{-180, 85.5, 32}, {-177, 60, 36}}};
    constexpr unsigned coded[]{1, 2, 0, 3, 4, 5, 6, 7};  // Output order to coded channel.
    constexpr unsigned column[]{1, 2, 0, 3, 6, 7, 4, 5}; // Output order to reference column.
    constexpr int top[]{2, 3, -1, -1, -1, -1, 4, 5};
    DtsDecoder reader(DtsPresentation::hd_objects_v1);
    std::array<std::array<double, 8>, 2> previous{};
    for (unsigned frame = 0; frame < std::size(path); ++frame) {
        Bits b;
        b.put(8, 241); b.put(8, 64); b.put(12, 13); b.put(4, 1);
        b.put(4, 3); b.put(5, 0); b.put(3, 2); b.put(12, 0x84b); b.put(8, 0);
        for (unsigned i = 0; i < 2; ++i) { b.put(3, 7); b.put(3, i); b.put(2, 0); b.put(10, 0); }
        std::array<std::array<double, 8>, 2> target{};
        for (unsigned i = 0; i < 2; ++i) {
            const auto& p = path[frame][i];
            b.put(4, 1); b.put(7, p.options); b.put(2, 3);
            mode1::coordinates(b, static_cast<unsigned>((p.azimuth + 180) / 1.5),
                               static_cast<unsigned>((p.elevation + 90) / 1.5));
            target[i] = dts::position_fold(p.azimuth, p.elevation, p.options == 36);
        }
        if (!frame) previous = target;
        b.put(1, 0);
        b.put((8 - b.count % 8) % 8, 0);
        mode1::overhead(b, 55);
        const auto wave = [&](unsigned n, unsigned t) { return 16 * mode1::sample(n, t, frame); };
        const auto fold = [&](unsigned out, unsigned t) {
            double value = 0;
            for (unsigned i = 0; i < 2; ++i) {
                const auto begin = previous[i][column[out]];
                value += wave(i, t) * (begin + (target[i][column[out]] - begin) * t / 512);
            }
            return value;
        };
        const auto height = [&](unsigned out, unsigned t) {
            return top[out] < 0 ? 0 : std::floor(wave(top[out], t) * (23170. / 32768) + .5);
        };
        const auto mix = [&](unsigned c, unsigned t) {
            const auto out = static_cast<unsigned>(std::find(std::begin(coded), std::end(coded), c) - coded);
            return sample(c, t) + static_cast<int>(std::lround(fold(out, t)) + height(out, t));
        };
        const auto out = reader.decode(mode1::packet(mode1::waveforms(b.data, 2, frame), false, mix));
        CHECK(out && out.frames == 512 && out.channels == 12 && out.pcm.size() == 512 * 12);
        CHECK(out.hd_fold == DtsHdFold::position && out.objects.size() == 2);
        for (unsigned i = 0; i < 2; ++i) {
            const auto& point = out.objects[i];
            CHECK(point.azimuth_degrees == path[frame][i].azimuth);
            CHECK(point.elevation_degrees == path[frame][i].elevation);
            CHECK(point.index == i && point.pcm.size() == out.frames);
            for (unsigned t = 0; t < out.frames; ++t) CHECK(point.pcm[t] * 0x1p23 == wave(i, t));
        }
        for (unsigned t = 0; t < 512; ++t)
            for (unsigned c = 0; c < 8; ++c) {
                const auto exact = fold(c, t);
                const auto expected = sample(coded[c], t) + (std::lround(exact) - exact);
                CHECK(std::abs(out.pcm[t * 12 + c] * 0x1p23 - expected) < 1e-3);
            }
        previous = target;
    }
}

void preroll() {
    const auto first = mode1::packet(mode1::tail(2, 0), true);
    const auto next = mode1::packet(mode1::tail(2, 1), true);
    DtsDecoder reader(DtsPresentation::hd_mode1_v1);
    // The first bed set codes C as a difference from its Core reference.
    // The object fold and all other waveforms are the same as in the
    // independent set. Verify the cold start before discarding any AU.
    const auto base = DtsDecoder{}.decode(core(192, true));
    const auto independent = DtsDecoder(DtsPresentation::hd_mode1_v1).decode(mode1::packet(mode1::tail(2, 0)));
    const auto cold = reader.decode(first);
    CHECK(base && base.channels == 6 && independent && independent.channels == 12);
    CHECK(cold && cold.hd_core_residual && !cold.compatibility_fallback && cold.standard_heights);
    CHECK(cold.frames == 512 && cold.channels == 12 && cold.objects.size() == 2);
    for (unsigned i = 0; i < cold.frames; ++i) {
        for (unsigned c = 0; c < cold.channels; ++c) {
            const double reference = c == 2 ? base.pcm[6 * i + c] : 0;
            CHECK(cold.pcm[12 * i + c] == independent.pcm[12 * i + c] + reference);
        }
        for (unsigned c = 0; c < 2; ++c)
            CHECK(cold.objects[c].pcm[i] * 0x1p23 == 16 * mode1::sample(c, i, 0));
    }
    const auto warmed = reader.decode(next);
    CHECK(warmed && warmed.objects.size() == 2 && warmed.standard_heights);
    reader.reset();
    const auto prime = reader.preroll(first);
    CHECK(prime && prime.pcm == cold.pcm && !prime.compatibility_fallback);
    CHECK(reader.decode(next).pcm == warmed.pcm);
    reader.reset();
    CHECK(reader.decode(mode1::packet(mode1::tail(2, 0))));
    CHECK(reader.decode(next).pcm == warmed.pcm);
    auto bad = mode1::tail(2, 0);
    bad[mode1::metadata(2, 0).size() - 1] ^= 1;
    reader.reset();
    const auto corrupt = reader.preroll(mode1::packet(bad, true));
    CHECK(!corrupt && corrupt.failure == DtsDecodeFailure::heights && corrupt.pcm.empty());
    CHECK(DtsDecoder(DtsPresentation::compatibility_bed).decode(mode1::packet(bad)));
}
#endif
} // namespace

int main() {
    geometry();
    layer_precision();
    position_geometry();
    boundaries();
#ifdef OOA_TEST_DTS
    for (unsigned count : {1, 2, 4}) recover_master(count);
    small_bed();
    reference_assignment();
    position_history();
    position_trajectory();
    preroll();
#endif
}
