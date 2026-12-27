// SPDX-License-Identifier: Apache-2.0
// C++20 host using only the installed header and the libooa function table.
#include <ooa/truehd_seek.hpp>

#include <cmath>
#include <fstream>
#include <initializer_list>
#include <iostream>

namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("TrueHD seek host mismatch");
}
#if OOA_ABI_MINOR >= 106
std::vector<std::uint8_t> file(const char* name) {
    std::ifstream input(name, std::ios::binary);
    std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{input}, {});
    require(!data.empty());
    return data;
}

ooa_head_pose turn(std::int64_t sample, double yaw, double pitch) {
    return {sizeof(ooa_head_pose), 0, sample, std::cos(yaw / 2) * std::cos(pitch / 2),
            std::cos(yaw / 2) * std::sin(pitch / 2), std::sin(yaw / 2) * std::sin(pitch / 2),
            std::sin(yaw / 2) * std::cos(pitch / 2)};
}

// Left ear, then right, for every delivered frame.
struct Ears {
    std::vector<float> pcm;
    std::int64_t first{};
    void add(const ooa_truehd_block& b, unsigned rate, unsigned delay) {
        require(b.channels == 2 && b.sample_rate == rate && b.delay_samples == delay);
        if (pcm.empty()) first = b.output_sample;
        require(b.output_sample == first + static_cast<std::int64_t>(pcm.size() / 2));
        for (unsigned i = 0; i < b.frames; ++i) pcm.insert(pcm.end(), {b.planes[0][i], b.planes[1][i]});
    }
};

// Index frames f carry the poses for the bed sample origin + f, where the
// origin is the first AU's restart time at the FIR rate. A C reader on that clock
// gives the reference; checkpoints every 1000 frames restore the rotations.
int head_motion(std::uint32_t rate_flag = 0) {
    const auto data = file(rate_flag ? "history96.thd" : "history.thd");
    ooa_api_v1 api{};
    require(ooa_get_api(1, 106, sizeof(api), &api) == OOA_OK);
    ooa_truehd_config config{};
    config.struct_size = sizeof(config);
    config.presentation = OOA_TRUEHD_FOURTH;
    config.layout = OOA_BINAURAL;
    config.binaural_filters = "oar-reverberant";
    config.required_flags = rate_flag;
    config.epoch = 4;
    unsigned rate = 48000, taps = 8192;
#if OOA_ABI_MINOR >= 134
    std::vector<float> left, right;
    if (rate_flag == OOA_TRUEHD_EXTERNAL_FILTERS) {
        rate = 96000;
        taps = 773;
        left.resize(16 * taps);
        right.resize(16 * taps);
        left[taps + 50] = right[3 * taps + 31] = 0.5f;
        left[8 * taps - 1] = right[3 * taps - 1] = -0.25f;
        config.binaural_filters = nullptr;
        config.binaural_left_acn = left.data();
        config.binaural_right_acn = right.data();
        config.binaural_values_per_ear = 16 * taps;
        config.binaural_sample_rate = rate;
    }
#endif
    const auto frames = rate == 96000 ? 17679u : 8840u;
    const auto ratio = (rate_flag ? 96000u : 48000u) / rate;
    const auto delay = ratio == 2 ? 295u : 255u;
    const auto keyframes = [&](auto&& add, std::int64_t origin) {
        // Yaw and pitch at 150 Hz keyframes, with the last pose beyond the stream.
        for (unsigned f = 0; f <= 9600; f += 320)
            add(turn(origin + f * (rate / 48000), 1.3 * std::sin(f * 3e-4), 0.4 * std::sin(f * 7e-4)));
    };
    const auto sequential = [&](ooa_truehd_config c, bool poses, std::int64_t origin) {
        ooa_truehd_reader* raw{};
        require(api.truehd_create(&c, &raw) == OOA_OK);
        std::unique_ptr<ooa_truehd_reader, decltype(api.truehd_destroy)> reader(raw, api.truehd_destroy);
        if (poses) keyframes([&](const ooa_head_pose& p) { require(api.truehd_add_head_pose(raw, &p) == OOA_OK); }, origin);
        Ears out;
        ooa_truehd_block b{};
        b.struct_size = sizeof(b);
        for (std::size_t pos = 0; pos < data.size();) {
            std::uint32_t used{};
            const auto status = api.truehd_push(raw, data.data() + pos, static_cast<std::uint32_t>(data.size() - pos), &used, &b);
            require(status == OOA_OK || status == OOA_NEED_INPUT);
            pos += used;
            if (status == OOA_OK) {
#if OOA_ABI_MINOR >= 114
                if (rate_flag) {
                    const auto offset = ratio * (b.output_sample - 65531 / ratio);
                    require(b.source_sample_rate == 96000 && b.source_sample == 65531 + offset);
                    require(b.source_frames == (offset == 17600 ? 79u : 80u));
                    require(b.frames == (b.source_frames + ratio - 1) / ratio);
                }
#endif
                out.add(b, rate, delay);
            }
        }
        for (ooa_status status; (status = api.truehd_finish(raw, &b)) != OOA_END;) {
            require(status == OOA_OK && b.filter_tail);
#if OOA_ABI_MINOR >= 114
            if (rate_flag) require(!b.source_sample_rate && !b.source_frames && !b.source_sample);
#endif
            require(b.frames == delay + taps - 1);
            out.add(b, rate, delay);
        }
        return out;
    };
    const auto fixed = sequential(config, false, 0);
    if (rate_flag) require(fixed.first == 65531 / ratio);
    require(fixed.pcm.size() == 2 * (frames + delay + taps - 1));
    config.required_flags |= OOA_TRUEHD_CLONE_HEAD_POSES;
    const auto expected = sequential(config, true, fixed.first);
    require(expected.pcm.size() == fixed.pcm.size() && expected.pcm != fixed.pcm);

    const auto build = [&](ooa_truehd_config c, bool poses, std::size_t limit) {
        auto index = std::make_unique<ooa::TruehdSeekIndex>(c, 1000, limit);
        if (poses) keyframes([&](const ooa_head_pose& p) { index->add_head_pose(p); }, 0);
        Ears out;
        const auto collect = [&](const ooa_truehd_block& b) { out.add(b, rate, delay); };
        // Byte by byte through the first AUs, which the index holds back
        // until its probe has the clock, then in 4 KiB chunks.
        std::size_t pos = 0;
        for (; pos < 3000; ++pos) index->append({data.data() + pos, 1}, collect);
        for (; pos < data.size(); pos += 4096)
            index->append(std::span(data).subspan(pos, std::min<std::size_t>(4096, data.size() - pos)), collect);
        require(index->decoded_frames() == frames && index->frames() == frames - delay);
        index->finish(collect);
        require(index->frames() == frames && index->sample_rate() == rate);
        return std::pair{std::move(index), out};
    };
    const auto load = [&](std::uint64_t offset, std::span<std::uint8_t> dst) {
        require(offset <= data.size() && dst.size() <= data.size() - offset);
        std::copy_n(data.data() + offset, dst.size(), dst.begin());
    };
    const auto check = [&](const ooa::TruehdSeekIndex& index, const Ears& reference, std::uint64_t start,
                           std::uint64_t count, std::uint64_t epoch) {
        auto at = start;
        index.read(start, count, epoch, load, [&](const ooa_truehd_block& b, unsigned skip, unsigned n) {
            require(b.epoch == epoch && b.output_sample - b.delay_samples + skip ==
                    reference.first + static_cast<std::int64_t>(at));
            for (unsigned i = 0; i < n; ++i, ++at)
                for (unsigned ear = 0; ear < 2; ++ear)
                    require(b.planes[ear][skip + i] == reference.pcm.at(2 * (delay + at) + ear));
        });
        require(at == start + count);
    };
    for (const std::size_t limit : {3u, 12u}) {
        auto [index, out] = build(config, true, limit);
        require(out.first == fixed.first && out.pcm == expected.pcm);
        require(index->checkpoints() > 1 && index->checkpoints() <= limit);
        // Forward and backward jumps across snapshots, between keyframes
        // and past the last keyframe into the filter tail.
        std::uint64_t epoch = 40;
        for (const auto& [start, count] : std::initializer_list<std::pair<std::uint64_t, std::uint64_t>>{
                 {frames-1, 1}, {4999, 700}, {1000, 1}, {319, 642}, {0, frames}, {frames-841, 841},
                 {2560, 257}, {4999, 700}})
            check(*index, expected, start, count, ++epoch);
        try {
            index->add_head_pose(turn(0, 0, 0));
            return 1;
        } catch (const std::logic_error&) {}
    }

    // On-demand decoding takes the first AU from the source for the clock
    // and builds checkpoints as the cursor passes them.
    {
        ooa::TruehdSeekIndex lazy(config, 1000, 6);
        keyframes([&](const ooa_head_pose& p) { lazy.add_head_pose(p); }, 0);
        // Cancellation closes scheduling, but leaves the trajectory available
        // for the next attempt on the same source.
        struct Cancelled {};
        ooa::TruehdSeekIndex::Cursor cancelled;
        try {
            lazy.read_next(cancelled, 0, 1, 1, data.size(), load,
                           [](const auto&, unsigned, unsigned) { require(false); }, [] { throw Cancelled{}; });
            return 1;
        } catch (const Cancelled&) {}
        try {
            lazy.add_head_pose(turn(10000, 0, 0));
            return 1;
        } catch (const std::logic_error&) {}
        std::uint64_t epoch = 70;
        for (const auto& [start, count] : std::initializer_list<std::pair<std::uint64_t, std::uint64_t>>{
                 {0, 2000}, {4999, 700}, {1000, 1}, {frames-841, 841}, {319, 642}}) {
            ooa::TruehdSeekIndex::Cursor cursor;
            auto at = start;
            ++epoch;
            const auto n = lazy.read_next(cursor, start, count, epoch, data.size(), load,
                [&](const ooa_truehd_block& b, unsigned skip, unsigned take) {
                    require(b.epoch == epoch && b.output_sample - b.delay_samples + skip ==
                            expected.first + static_cast<std::int64_t>(at));
                    for (unsigned i = 0; i < take; ++i, ++at)
                        for (unsigned ear = 0; ear < 2; ++ear)
                            require(b.planes[ear][skip + i] == expected.pcm.at(2 * (delay + at) + ear));
                }, [] {});
            require(n == count && at == start + count);
        }
        require(lazy.checkpoints() > 1 && lazy.frames() == frames && lazy.sample_rate() == rate);
        try {
            lazy.add_head_pose(turn(0, 0, 0));
            return 1;
        } catch (const std::logic_error&) {}
    }

    // A failed clock conversion must not publish a prefix of the trajectory.
    // Retrying the same immutable source with a fresh cursor must fail again.
    {
        ooa::TruehdSeekIndex lazy(config);
        lazy.add_head_pose(turn(0, 0.4, 0));
        lazy.add_head_pose(turn(INT64_MAX, 0.7, 0));
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            ooa::TruehdSeekIndex::Cursor cursor;
            try {
                lazy.read_next(cursor, 0, 1, 1, data.size(), load,
                               [](const auto&, unsigned, unsigned) { require(false); }, [] {});
                return 1;
            } catch (const std::out_of_range&) {}
        }
    }

    // Without poses the opt-in leaves the fixed-head output unchanged.
    auto [still, level] = build(config, false, 12);
    require(level.pcm == fixed.pcm);
    check(*still, fixed, 4999, 700, 60);
    try {
        still->add_head_pose(turn(0, 0, 0));
        return 1;
    } catch (const std::logic_error&) {}

    ooa::TruehdSeekIndex invalid(config, 1000, 4);
    auto bent = turn(0, 0.2, 0);
    bent.w = 0.5;
    try {
        invalid.add_head_pose(bent);
        return 1;
    } catch (const std::invalid_argument&) {}
    invalid.add_head_pose(turn(10, 0.2, 0));
    try {
        invalid.add_head_pose(turn(9, 0.2, 0));
        return 1;
    } catch (const std::invalid_argument&) {}
    config.required_flags = rate_flag;
    ooa::TruehdSeekIndex untracked(config, 1000, 4);
    try {
        untracked.add_head_pose(turn(0, 0, 0));
        return 1;
    } catch (const std::logic_error&) {}
    return 0;
}
#endif

#if OOA_ABI_MINOR >= 110
template<class Check>
void read_96k(const ooa_api_v1& api, ooa_truehd_config config, const char* name, Check check) {
    const auto data = file(name);
    const auto load = [&](std::uint64_t offset, std::span<std::uint8_t> dst) {
        require(offset <= data.size() && dst.size() <= data.size() - offset);
        std::copy_n(data.data() + offset, dst.size(), dst.begin());
    };
    // Start in the short last AU, then restore earlier checkpoints. The
    // second AU has no update, so its checkpoint must retain the first route.
    ooa::TruehdSeekIndex index(api, config, 80, 3);
    ooa::TruehdSeekIndex::Cursor cursor;
    for (unsigned start : {176u, 95u, 79u, 160u, 0u}) {
        unsigned at = start;
        const auto n = index.read_next(cursor, start, 177, 99, data.size(), load,
            [&](const ooa_truehd_block& b, unsigned first, unsigned count) {
                const auto au = at / 80;
                require(b.epoch == 99 && b.output_sample + first == 65520 + at);
                require(b.frames == (au == 2 ? 17u : 80u) && b.sample_rate == 96000);
                check(b, au, first, count);
                at += count;
            }, [] {});
        require(n == 177 - start && at == 177);
        require(cursor.last_preroll() == (start == 176 ? start : start % 80));
    }
    require(index.frames() == 177 && index.sample_rate() == 96000 && index.checkpoints() == 3);
}

void fourth_96k(const ooa_api_v1& api, ooa_truehd_config config) {
    ooa_capability_query query{};
    query.struct_size = sizeof(query);
    query.feature = OOA_CAP_TRUEHD_DECODE;
    query.required_flags = OOA_TRUEHD_FOURTH_96K;
    ooa_capability_info info{};
    info.struct_size = sizeof(info);
    require(api.query_capability(&query, &info) == OOA_OK && info.supported);
    config.required_flags = query.required_flags;
    read_96k(api, config, "fourth96.thd", [](const auto& b, unsigned au, unsigned first, unsigned count) {
        require(b.channels == 3 && b.slots);
        require(b.slots[0].kind == OOA_OAMD_BED && b.slots[0].bed_role == OOA_BED_LFE);
        require((b.oamd_bytes != 0) == (au != 1));
        if (au != 1) require(b.offset_known && b.sample_offset == (au == 0 ? 61u : 11u));
        for (unsigned i = first; i < first + count; ++i) {
            require(b.planes[0][i] == (32 + au) / 512.f);
            require(b.planes[1][i] == 64 / 512.f && b.planes[2][i] == -96 / 512.f);
        }
    });

#if OOA_ABI_MINOR >= 111
    if (api.abi_minor < 111) return;
    query.feature = OOA_CAP_TRUEHD_RENDER;
    query.required_flags = OOA_TRUEHD_RENDER_96K;
    require(api.query_capability(&query, &info) == OOA_OK);
    if (!info.supported) return;
    config.required_flags = query.required_flags;
    config.layout = OOA_5_1;
    read_96k(api, config, "speaker96.thd", [](const auto& b, unsigned au, unsigned first, unsigned count) {
        require(b.channels == 6 && b.speaker_roles && b.speaker_roles[3] == OOA_LFE);
        const float first_object = (-96.f + au) / 512, second_object = (32.f + 2 * au) / 512;
        for (unsigned i = first; i < first + count; ++i) {
            require(b.planes[0][i] == (au == 2 ? second_object : first_object));
            require(b.planes[1][i] == (au == 2 ? first_object : second_object));
            require(b.planes[3][i] == 64 / 512.f);
        }
    });
#endif
}
#endif
} // namespace

int main() try {
    std::ifstream input("timeline.thd", std::ios::binary);
    std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{input}, {});
    require(!data.empty());
    ooa_truehd_config config{};
    config.struct_size = sizeof(config);
    config.presentation = OOA_TRUEHD_FOURTH;
    config.epoch = 10;
    ooa::TruehdSeekIndex index(config, 39, 4);
    std::size_t supplied = 0;
    auto load = [&](std::uint64_t offset, std::span<std::uint8_t> destination) {
        require(offset <= supplied && destination.size() <= supplied - offset);
        std::copy_n(data.data() + offset, destination.size(), destination.begin());
    };
    const auto verify = [](const ooa_truehd_block& b, unsigned start, unsigned first, unsigned count) {
        require(b.channels == 3 && b.slots && !b.speaker_roles);
        require(b.output_sample + first == 65520 + start);
        require((b.oamd_bytes != 0) == (start < 40 || start / 40 == 2));
        for (unsigned i = 0; i < count; ++i)
            require(b.planes[2][first + i] == (32 + (start + i) / 40) / 512.f);
    };
    const auto read = [&](unsigned start, unsigned count) {
        unsigned n = 0;
        auto cost = index.read(start, count, 77, load,
            [&](const ooa_truehd_block& b, unsigned first, unsigned take) {
                require(b.epoch == 77);
                verify(b, start + n, first, take);
                n += take;
            });
        require(n == count && cost.bytes_read <= supplied);
    };
    unsigned delivered = 0;
    for (auto byte : data) {
        ++supplied;
        index.append({&byte, 1}, [&](const ooa_truehd_block& b) {
            require(b.epoch == 10);
            verify(b, delivered, 0, b.frames);
            delivered += b.frames;
        });
        // The playback cursor is inside the next AU while a second
        // worker replays the already available prefix on its own epoch.
        if (supplied == data.size() - 1) {
            require(index.frames() == 320);
            read(79, 241);
            try {
                read(320, 1);
                return 1;
            } catch (const std::out_of_range&) {}
        }
    }
    index.finish();
    require(delivered == 353 && index.frames() == delivered && index.checkpoints() <= 4);
    try {
        index.read(40, 1, 42, [](auto, auto) { throw std::ios_base::failure("read cancelled"); },
                   [](auto&, auto, auto) {});
        return 1;
    } catch (const std::ios_base::failure&) {}
    read(352, 1);
    read(0, 353);

    ooa_api_v1 api{};
    require(ooa_get_api(1, 7, sizeof(api), &api) == OOA_OK);
#if OOA_ABI_MINOR >= 110
    if (api.abi_minor >= 110) fourth_96k(api, config);
#endif
    ooa_capability_query query{};
    query.struct_size = sizeof(query);
#if OOA_ABI_MINOR >= 107
    query.feature = OOA_CAP_TRUEHD_RENDER;
    query.native_profile_known = 1;
    query.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    ooa_capability_info polar{};
    polar.struct_size = sizeof(polar);
    if (api.abi_minor >= 107 && api.query_capability(&query, &polar) == OOA_OK && polar.supported) {
        auto array_config = config;
        array_config.layout = OOA_TRUEHD_CUSTOM;
        array_config.native_profile_known = 1;
        array_config.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
        std::array<ooa_speaker, 64> speakers{};
        for (unsigned i = 0; i < speakers.size(); ++i)
            speakers[i] = {sizeof(ooa_speaker), OOA_CUSTOM, 100 + i, 1, 360. * i / 64 - 180, 0, 1};
        speakers.back() = {sizeof(ooa_speaker), OOA_LFE};
        array_config.speakers = {speakers.data(), 64, sizeof(ooa_speaker)};
        ooa::TruehdSeekIndex room(api, array_config, 40, 3);
        // No borrowed layout may be needed to build or restore a checkpoint.
        speakers.fill({});
        std::vector<float> expected;
        room.append(data, [&](const ooa_truehd_block& block) {
            require(block.channels == 64 && block.speaker_roles[63] == OOA_LFE);
            for (unsigned n = 0; n < block.frames; ++n)
                for (unsigned ch = 0; ch < 64; ++ch) expected.push_back(block.planes[ch][n]);
        });
        room.finish();
        require(expected.size() == 353 * 64);
        // The first ramp reaches step 32 at frame 86. The following
        // update fades out LFE, so the final frame contains only mains.
        require(std::abs(expected[86 * 64 + 63] - 64. * 32 / (512 * 65)) < 1e-7);
        require(expected.back() == 0);
        for (unsigned start : {319u, 0u, 136u, 39u}) {
            unsigned at = start;
            room.read(start, 34, 83, load, [&](const ooa_truehd_block& block, unsigned skip, unsigned n) {
                require(block.channels == 64 && block.epoch == 83 && block.layout == OOA_TRUEHD_CUSTOM);
                for (unsigned i = 0; i < n; ++i, ++at)
                    for (unsigned ch = 0; ch < 64; ++ch)
                        require(block.planes[ch][skip + i] == expected[64 * at + ch]);
            });
            require(at == start + 34);
        }
    }
    query.native_profile_known = query.native_profile = 0;
#endif
    query.feature = OOA_CAP_TRUEHD_BINAURAL;
    query.required_flags = OOA_TRUEHD_CLONEABLE;
    ooa_capability_info info{};
    info.struct_size = sizeof(info);
    require(api.query_capability(&query, &info) == OOA_OK);
    if (!info.supported) return 0;

    config.layout = OOA_BINAURAL;
    ooa::TruehdSeekIndex ears(config, 40, 12);
    std::vector<float> continuous;
    const auto collect = [&](const ooa_truehd_block& b) {
        require(b.delay_samples == 255 && b.channels == 2);
        for (unsigned i = 0; i < b.frames; ++i) continuous.push_back(b.planes[0][i]);
    };
    ears.append(data, collect);
    require(ears.decoded_frames() == 353 && ears.frames() == 98 && continuous.size() == 353);
    const auto replay = [&](unsigned first, unsigned count) {
        unsigned at = first;
        ears.read(first, count, 83, load, [&](const ooa_truehd_block& b, unsigned skip, unsigned n) {
            require(b.epoch == 83 && b.output_sample - b.delay_samples + skip == 65520 + at);
            for (unsigned i = 0; i < n; ++i, ++at)
                require(b.planes[0][skip + i] == continuous.at(255 + at));
        });
        require(at == first + count);
    };
    replay(40, 58);
    try {
        replay(98, 1);
        return 1;
    } catch (const std::out_of_range&) {}
    ears.finish(collect);
    require(ears.frames() == 353);
    replay(97, 256);
    replay(352, 1);
#if OOA_ABI_MINOR >= 106
    if (api.abi_minor < 106) return 0;
    query.required_flags = OOA_TRUEHD_CLONE_HEAD_POSES;
    require(api.query_capability(&query, &info) == OOA_OK && info.supported);
#if OOA_ABI_MINOR >= 114
    if (api.abi_minor >= 114) {
        query.required_flags |= OOA_TRUEHD_BINAURAL_96K;
        require(api.query_capability(&query, &info) == OOA_OK && info.supported);
        if (head_motion(OOA_TRUEHD_BINAURAL_96K)) return 1;
    }
#endif
#if OOA_ABI_MINOR >= 134
    if (api.abi_minor >= 134) {
        query.required_flags = OOA_TRUEHD_EXTERNAL_FILTERS | OOA_TRUEHD_CLONE_HEAD_POSES;
        require(api.query_capability(&query, &info) == OOA_OK && info.supported);
        if (head_motion(OOA_TRUEHD_EXTERNAL_FILTERS)) return 1;
    }
#endif
    return head_motion();
#else
    return 0;
#endif
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
