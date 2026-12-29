// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_seek.hpp>
#include "fixtures/dts_xbr.hpp"
#include "fixtures/dts_xll_standalone.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)
using namespace dts_fixture;
using View = std::span<const std::uint8_t>;
ooa_api_v1 api{};
using Reader = std::unique_ptr<ooa_dts_reader, decltype(api.dts_destroy)>;
using Frame = std::unique_ptr<ooa_frame, decltype(api.frame_release)>;
constexpr std::uint64_t origin = UINT64_C(0x100000050);
constexpr std::int64_t start = -61;

bool supported(unsigned flags, unsigned feature = OOA_CAP_DTS_DECODE) {
    ooa_capability_query query{};
    query.struct_size = sizeof(query);
    query.feature = feature;
    query.required_flags = flags;
    ooa_capability_info info{};
    info.struct_size = sizeof(info);
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported;
}

ooa_dts_config config(unsigned presentation = OOA_DTS_NATIVE_AUTO_V1, unsigned mode = OOA_ACCESS_UNIT) {
    ooa_dts_config cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.presentation = presentation;
    cfg.input_mode = mode;
    cfg.epoch = 1;
    cfg.start_sample = start;
    cfg.source_byte_offset = origin;
    return cfg;
}

Reader create(ooa_dts_config cfg, ooa_status expected = OOA_OK) {
    ooa_dts_reader* out{};
    CHECK(api.dts_create(&cfg, &out) == expected && bool(out) == (expected == OOA_OK));
    return {out, api.dts_destroy};
}

Reader clone(const Reader& reader) {
    ooa_dts_reader* out{};
    CHECK(api.dts_clone(reader.get(), 2, &out) == OOA_OK && out);
    return {out, api.dts_destroy};
}

Frame packet(const Reader& reader, View data, ooa_status expected = OOA_OK) {
    ooa_frame* out{};
    uint32_t used{};
    CHECK(api.dts_push(reader.get(), data.data(), static_cast<uint32_t>(data.size()), &used, &out) == expected);
    CHECK(used == data.size() && bool(out) == (expected == OOA_OK));
    return {out, api.frame_release};
}

Frame next(const Reader& reader, View& data) {
    ooa_frame* out{};
    while (!data.empty()) {
        const auto n = static_cast<uint32_t>(std::min<size_t>(73, data.size()));
        uint32_t used{};
        const auto status = api.dts_push(reader.get(), data.data(), n, &used, &out);
        CHECK(used <= n);
        data = data.subspan(used);
        if (status == OOA_OK && out) return {out, api.frame_release};
        CHECK(status == OOA_NEED_INPUT && used == n && !out);
    }
    CHECK(api.dts_finish(reader.get(), &out) == OOA_OK && out);
    return {out, api.frame_release};
}

template<class T, class Fn, class... Args>
T view(const Frame& frame, Fn get, Args... args) {
    T result{};
    result.struct_size = sizeof(result);
    CHECK(get(frame.get(), args..., &result) == OOA_OK);
    return result;
}

bool compare(const Frame& automatic, const Frame& reference, uint64_t epoch, unsigned index,
             uint64_t offset, int64_t sample, size_t bytes = 0) {
    const auto info = view<ooa_frame_info>(automatic, api.frame_info);
    const auto ref = view<ooa_frame_info>(reference, api.frame_info);
    CHECK(info.epoch == epoch && info.access_unit == index && info.sequence == index);
    CHECK(info.source_known && info.source_byte_offset == offset && info.start_sample == sample);
    CHECK(info.sample_rate == ref.sample_rate && info.sample_count == ref.sample_count);
    CHECK(info.intent == OOA_BASE_AUDIO && info.element_count == 1 && info.signal_count == ref.signal_count);
    const auto dts = view<ooa_dts_info>(automatic, api.dts_frame_info);
    const auto meta = view<ooa_dts_info>(reference, api.dts_frame_info);
    CHECK(dts.profile == meta.profile && dts.standard_heights == meta.standard_heights);
    CHECK(dts.access_unit_bytes == (bytes ? bytes : meta.access_unit_bytes));
    CHECK(dts.compatibility_fallback == meta.compatibility_fallback && dts.hd_au_flags == meta.hd_au_flags);
    CHECK(info.base_decoded == !(dts.hd_au_flags & OOA_DTS_HD_XLL_MUTED));
    const auto roles = [](const Frame& frame) {
        const auto bed = view<ooa_element_view>(frame, api.frame_element, 0u);
        CHECK(bed.kind == OOA_DIRECT_SPEAKERS && bed.speakers.count == bed.signal_count);
        std::vector<unsigned> result;
        for (unsigned i = 0; i < bed.speakers.count; ++i) {
            auto row = static_cast<const uint8_t*>(bed.speakers.data) + bed.speakers.stride * i;
            result.push_back(reinterpret_cast<const ooa_speaker*>(row)->role);
        }
        return result;
    };
    CHECK(roles(automatic) == roles(reference));
    bool audible = false;
    for (unsigned i = 0; i < info.signal_count; ++i) {
        const auto a = view<ooa_signal_view>(automatic, api.frame_signal, i);
        const auto b = view<ooa_signal_view>(reference, api.frame_signal, i);
        CHECK(a.signal_id == b.signal_id && a.sample_count == info.sample_count && a.sample_count == b.sample_count);
        for (unsigned n = 0; n < a.sample_count; ++n) {
            const auto value = a.samples[n * a.sample_stride];
            CHECK(value == b.samples[n * b.sample_stride]);
            audible |= value != 0;
        }
    }
    return audible;
}

// A separate Core occupies bytes on the physical timeline, but an
// independent asset owns its waiting periods, fades and decoded channels.
void independent(const std::vector<Bytes>& units, unsigned mode, const Bytes& base) {
    auto reference = create(config(mode));
    auto automatic = create(config());
    auto selected = config();
    selected.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION;
    auto programme = create(selected);
    auto offset = origin;
    auto sample = start;
    unsigned index{};
    for (const auto& au : units) {
        auto joined = base;
        joined.insert(joined.end(), au.begin(), au.end());
        const auto ref = packet(reference, au);
        for (auto* reader : {&automatic, &programme})
            compare(packet(*reader, joined), ref, 1, index, offset, sample, joined.size());
        sample += view<ooa_frame_info>(ref, api.frame_info).sample_count;
        offset += joined.size();
        ++index;
    }
}

// Use the explicit reader's AU boundaries to drive an independently
// packetized reader alongside a fragmented raw stream and its checkpoint.
void exercise(const std::filesystem::path& path, unsigned mode, unsigned profile, bool select = false) {
    std::ifstream file(path, std::ios::binary);
    const Bytes input{std::istreambuf_iterator<char>(file), {}};
    CHECK(!input.empty());
    auto cfg = config(mode, OOA_BYTE_STREAM);
    if (select) cfg.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION;
    auto reference = create(cfg);
    cfg.presentation = OOA_DTS_NATIVE_AUTO_V1;
    auto stream = create(cfg);
    cfg.input_mode = OOA_ACCESS_UNIT;
    auto packets = create(cfg);
    View ref_bytes(input), bytes(input), remaining(input);
    bool audible = false;
    unsigned index{};
    auto sample = start;
    while (!remaining.empty()) {
        const auto ref = next(reference, ref_bytes);
        const auto dts = view<ooa_dts_info>(ref, api.dts_frame_info);
        CHECK(dts.access_unit_bytes && dts.access_unit_bytes <= remaining.size());
        CHECK(dts.profile == (dts.compatibility_fallback ? OOA_DTS_CORE : profile));
        const auto offset = origin + input.size() - remaining.size();
        auto current = packet(packets, remaining.first(dts.access_unit_bytes));
        const auto selected = view<ooa_dts_info>(current, api.dts_frame_info).exss;
        CHECK(selected.present == select && !selected.presentation && !selected.asset);
        audible |= compare(current, ref, 1, index, offset, sample);
        compare(next(stream, bytes), ref, index ? 2 : 1, index, offset, sample);
        remaining = remaining.subspan(dts.access_unit_bytes);
        if (!index && !remaining.empty()) stream = clone(stream);
        sample += view<ooa_frame_info>(ref, api.frame_info).sample_count;
        ++index;
    }
    CHECK(bytes.empty() && ref_bytes.empty() && audible);
    ooa_frame* out{};
    CHECK(api.dts_finish(stream.get(), &out) == OOA_END && !out);
    CHECK(api.dts_finish(packets.get(), &out) == OOA_END && !out);
}

void fixed_heights() {
    const auto base = core(192, true);
    const auto fixed = pbr::packet(base, xll(8, 24, Heights::original, {20, 4}));
    const auto plain = pbr::packet(base, xll(8, 24, Heights::none));
    const auto full = packet(create(config(OOA_DTS_NATIVE_FIXED_HEIGHTS_V1)), fixed);
    const auto bed = packet(create(config(OOA_DTS_NATIVE_XLL_CORE_V1)), fixed);
    CHECK(view<ooa_frame_info>(full, api.frame_info).signal_count == 12);
    CHECK(view<ooa_frame_info>(bed, api.frame_info).signal_count == 8);

    // The Core can play before the XLL tail is known. The next AU
    // completes the lossless frame without another sync or static map.
    const auto split = pbr::split(std::array{fixed, fixed}, 8, 4);
    auto stream = create(config());
    const auto waiting = packet(stream, split.front());
    const auto info = view<ooa_dts_info>(waiting, api.dts_frame_info);
    CHECK(info.compatibility_fallback && !info.standard_heights && info.profile == OOA_DTS_CORE);
    const auto delivered = packet(stream, split.back());
    const auto resolved = view<ooa_dts_info>(delivered, api.dts_frame_info);
    CHECK(resolved.standard_heights && !resolved.compatibility_fallback && resolved.profile == OOA_DTS_HD_MA);
    CHECK(compare(delivered, full, 1, 1, origin + split.front().size(), start + 512, split.back().size()));

    auto reader = create(config());
    CHECK(api.dts_preroll(reader.get(), split.front().data(), static_cast<uint32_t>(split.front().size())) == OOA_OK);
    auto checkpoint = clone(reader);
    auto damaged = split.back();
    damaged.back() ^= 1; // Non-zero height trailer, outside the coded bed.
    packet(reader, damaged, OOA_CORRUPT);
    ooa_diagnostic diagnostic{};
    diagnostic.struct_size = sizeof(diagnostic);
    CHECK(api.dts_diagnostic(reader.get(), &diagnostic) == OOA_OK);
    CHECK(diagnostic.stage == OOA_STAGE_RECONSTRUCTION && diagnostic.byte_known &&
          diagnostic.source_byte_offset == origin);
    CHECK(compare(packet(checkpoint, split.back()), full, 2, 0, origin, start, split.back().size()));

    // A valid folded bed can still be requested explicitly after a
    // damaged height extension. Auto must never silently discard it.
    damaged = fixed;
    damaged.back() ^= 1;
    packet(create(config()), damaged, OOA_CORRUPT);
    CHECK(compare(packet(create(config(OOA_DTS_NATIVE_XLL_CORE_V1)), damaged), bed, 1, 0, origin, start));
    // One primary set puts the rear speakers before the side speakers,
    // while the reference above encodes the side pair in its first set.
    Bytes body;
    append_sets(body, {{8, 0, 0x7a7}}, 24, true, {}, [](unsigned ch, unsigned i) {
        constexpr unsigned source[]{0, 1, 2, 3, 6, 7, 4, 5};
        return dts_fixture::sample(source[ch], i);
    });
    append_heights(body, 24, {20, 4});
    const auto standalone = pbr::packet({}, xll_frame(body, 1, true));
    CHECK(compare(packet(create(config()), standalone), full, 1, 0, origin, start, standalone.size()));
    const auto parts = pbr::split(std::array{standalone, standalone}, 8, 4);
    auto automatic = create(config());
    const auto mute = packet(automatic, parts.front());
    CHECK(!view<ooa_frame_info>(mute, api.frame_info).base_decoded);
    CHECK(view<ooa_dts_info>(mute, api.dts_frame_info).hd_au_flags & OOA_DTS_HD_XLL_MUTED);
    CHECK(compare(packet(automatic, parts.back()), full, 1, 1, origin + parts.front().size(), start + 512,
                  parts.back().size()));
    packet(automatic, pbr::packet({}, pbr::payload(standalone), {.id=1}), OOA_UNSUPPORTED);
    auto strict = create(config(OOA_DTS_NATIVE_FIXED_HEIGHTS_V1));
    packet(clone(strict), parts.front(), OOA_UNSUPPORTED);
    CHECK(api.dts_preroll(strict.get(), parts.front().data(), static_cast<uint32_t>(parts.front().size())) == OOA_OK);
    auto saved = clone(strict);
    auto broken = parts.back();
    broken.back() ^= 1;
    packet(strict, broken, OOA_CORRUPT);
    CHECK(api.dts_diagnostic(strict.get(), &diagnostic) == OOA_OK);
    CHECK(diagnostic.stage == OOA_STAGE_RECONSTRUCTION && diagnostic.source_byte_offset == origin);
    CHECK(compare(packet(saved, parts.back()), full, 2, 0, origin, start, parts.back().size()));
    packet(saved, fixed, OOA_UNSUPPORTED);
    // A physically adjacent Core belongs to a different programme.
    // It cannot restore a residual missing from this independent asset.
    auto unrelated = base;
    const auto residual = pbr::packet({}, xll(8, 24, Heights::residual_bed));
    unrelated.insert(unrelated.end(), residual.begin(), residual.end());
    packet(create(config()), unrelated, OOA_UNSUPPORTED);
    CHECK(compare(packet(create(config(OOA_DTS_NATIVE_XLL_V1)), standalone), bed, 1, 0, origin, start,
                  standalone.size()));

    // Once selected, both the height binding and XLL stream ID are stable.
    packet(clone(checkpoint), pbr::packet(base, pbr::payload(fixed), {.id = 1}), OOA_UNSUPPORTED);
    packet(checkpoint, plain, OOA_UNSUPPORTED);
    CHECK(api.dts_reset(checkpoint.get(), 3, start, origin) == OOA_OK);
    packet(checkpoint, plain);
    packet(checkpoint, fixed, OOA_UNSUPPORTED);
}

void transitions() {
    auto reader = create(config());
    const auto base = core();
    const auto ma = pbr::packet(base, standalone::waveform(2, 0), {.channels = 2});
    packet(reader, base);
    // The new AU still has the identical playable Core. A locked Core
    // reader must reject the new lossless presentation before decoding it.
    packet(reader, ma, OOA_UNSUPPORTED);
    ooa_diagnostic diagnostic{};
    diagnostic.struct_size = sizeof(diagnostic);
    CHECK(api.dts_diagnostic(reader.get(), &diagnostic) == OOA_OK && diagnostic.status == OOA_UNSUPPORTED);
    CHECK(diagnostic.au_known && diagnostic.access_unit == 1 && diagnostic.sample_known && diagnostic.sample == start + 512);
    CHECK(diagnostic.byte_known && diagnostic.source_byte_offset == origin + base.size());
    CHECK(api.dts_reset(reader.get(), 7, 11, 59) == OOA_OK);
    const auto fresh = packet(reader, ma);
    CHECK(view<ooa_dts_info>(fresh, api.dts_frame_info).profile == OOA_DTS_HD_MA);
    const auto info = view<ooa_frame_info>(fresh, api.frame_info);
    CHECK(info.epoch == 7 && info.start_sample == 11 && info.source_byte_offset == 59 && !info.sequence);
    packet(reader, base, OOA_UNSUPPORTED);
    packet(create(config()), dual_mono(16), OOA_UNSUPPORTED);

    // Preserve the entire Core but corrupt the advertised XLL sync.
    auto damaged = ma;
    damaged[damaged.size() - pbr::payload(damaged).size()] ^= 1;
    packet(create(config()), damaged, OOA_CORRUPT);
    auto selected = config();
    selected.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION;
    selected.exss_presentation = 1;
    packet(create(selected), ma, OOA_UNSUPPORTED);

    const auto delayed = standalone::delayed();
    reader = create(config());
    CHECK(api.dts_preroll(reader.get(), delayed[0].data(), static_cast<uint32_t>(delayed[0].size())) == OOA_OK);
    auto copy = clone(reader);
    CHECK(api.dts_reset(reader.get(), 3, start, origin) == OOA_OK);
    packet(reader, base);
    const auto recovered = packet(copy, delayed[1]);
    const auto output = view<ooa_frame_info>(recovered, api.frame_info);
    CHECK(output.base_decoded && output.epoch == 2 && output.start_sample == start && !output.access_unit);
    CHECK(output.source_byte_offset == origin && output.signal_count == 6);
    const auto left = view<ooa_signal_view>(recovered, api.frame_signal, 0u);
    for (unsigned i = 0; i < output.sample_count; ++i)
        CHECK(left.samples[i * left.sample_stride] * 0x1p23f == sample(1, 10000 + i));
    reader = create(config());
    const auto waiting = packet(reader, delayed.front());
    CHECK(!view<ooa_frame_info>(waiting, api.frame_info).base_decoded);
    ooa_frame* out{};
    CHECK(api.dts_finish(reader.get(), &out) == OOA_TRUNCATED && !out);
}

void seek() {
    ooa_render_config cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.profile = OOA_SCENE_PROFILE;
    cfg.layout = OOA_STEREO;
    cfg.sample_rate = 48000;
    ooa::DtsHdSeekIndex index(cfg, config(), 512, 3);
    const auto bytes = core();
    std::vector<float> all;
    for (unsigned i = 0; i < 3; ++i)
        index.append(i * bytes.size(), bytes, [&](auto&, auto pcm, unsigned, unsigned) {
            all.insert(all.end(), pcm.begin(), pcm.end());
        });
    index.finish();
    unsigned cursor = 723;
    const auto cost = index.read(cursor, 610, 3, [&](auto, auto target) {
        std::ranges::copy(bytes, target.begin());
    }, [&](auto&, auto pcm, unsigned first, unsigned n) {
        CHECK(std::ranges::equal(pcm.subspan(first * 2, n * 2), std::span(all).subspan(cursor * 2, n * 2)));
        cursor += n;
    });
    CHECK(cursor == 1333 && !cost.decoder_preroll_frames);
}
} // namespace

int main(int argc, char** argv) try {
    CHECK(ooa_get_api(1, 101, sizeof(api), &api) == OOA_OK);
    CHECK(supported(OOA_DTS_NATIVE_AUTO) == (argc == 2));
    CHECK(supported(OOA_DTS_NATIVE_AUTO | OOA_SCENE_CLONEABLE) == (argc == 2));
    if (argc == 1) {
        create(config(), OOA_UNSUPPORTED);
        return 0;
    }
    const std::filesystem::path root(argv[1]);
    exercise(root / "core-varying.dts", OOA_DTS_NATIVE_CORE_V1, OOA_DTS_CORE);
    exercise(root / "xch.dts", OOA_DTS_NATIVE_ES_V1, OOA_DTS_ES);
    exercise(root / "ma-stereo.dts", OOA_DTS_NATIVE_XLL_CORE_V1, OOA_DTS_HD_MA);
    exercise(root / "ma-split.dts", OOA_DTS_NATIVE_XLL_CORE_V1, OOA_DTS_HD_MA);
    exercise(root / "fixed.dts", OOA_DTS_NATIVE_FIXED_HEIGHTS_V1, OOA_DTS_HD_MA, true);
    exercise(root / "d1-position.dts", OOA_DTS_NATIVE_XLL_CORE_V1, OOA_DTS_HD_MA);
    fixed_heights();
    exercise(root / "xll-96.dts", OOA_DTS_NATIVE_XLL_V1, OOA_DTS_HD_MA, true);
    exercise(root / "xll-switch.dts", OOA_DTS_NATIVE_XLL_V1, OOA_DTS_HD_MA);
    independent(standalone::delayed(), OOA_DTS_NATIVE_XLL_V1, core());
    independent(standalone::switched(), OOA_DTS_NATIVE_XLL_V1, core());
    if (supported(OOA_DTS_NATIVE_EXPRESS)) {
        exercise(root / "express.dts", OOA_DTS_NATIVE_EXPRESS_V1, OOA_DTS_EXPRESS, true);
        std::ifstream file(root / "express.dts", std::ios::binary);
        Bytes au{std::istreambuf_iterator<char>(file), {}};
        au.resize(au.size() / 3); // Three repetitions of the same 4096-sample AU.
        independent({au, au}, OOA_DTS_NATIVE_EXPRESS_V1, core(1024, false, 16, 13, false, {128}));
    }
    if (supported(OOA_DTS_NATIVE_X96)) {
        exercise(root / "x96.dts", OOA_DTS_NATIVE_96_24_V1, OOA_DTS_96_24);
        exercise(root / "ma-x96.dts", OOA_DTS_NATIVE_XLL_CORE_V1, OOA_DTS_HD_MA);
    }
    if (supported(OOA_DTS_NATIVE_HRA)) {
        for (auto name : {"hra.dts", "xxch-3.dts", "xxch-13.dts"})
            exercise(root / name, OOA_DTS_NATIVE_HRA_V1, OOA_DTS_HD_HRA);
    } else {
        packet(create(config()), xbr(0), OOA_UNSUPPORTED);
    }
    transitions();
    if (supported(0, OOA_CAP_SCENE_RENDER)) seek();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
