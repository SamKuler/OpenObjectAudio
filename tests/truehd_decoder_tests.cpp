// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

template <std::size_t N> consteval auto hex(const char (&s)[N]) {
    static_assert(N % 2 == 1);
    std::array<std::uint8_t, N / 2> bytes{};
    for (std::size_t i = 0; i < N - 1; ++i) {
        const int digit = s[i] <= '9' ? s[i] - '0' : s[i] - 'a' + 10;
        bytes[i / 2] = static_cast<std::uint8_t>(bytes[i / 2] * 16 + digit);
    }
    return bytes;
}

// Hand-authored mono FBA. Eight four-bit seeds (-4..3), then a one-tap
// predictor (2/2) with a constant residual of +1. The next AU changes only
// the block size to 40. The final AU inherits it and trims nine samples.
constexpr auto start = hex("a023ffd8f8726fba00f16002b752000000008c7f10140000000000000000691a2012"
                           "f1ea0000000000000018c6000000002da08120000222b3c4d5a44031118440008080c28d");
constexpr auto next_unit = hex("c006000060039140400038d1");
constexpr auto last = hex("0007002860044000d234e009e6ed");

void chunked() {
    std::vector<std::uint8_t> stream(start.begin(), start.end());
    stream.insert(stream.end(), next_unit.begin(), next_unit.end());
    stream.insert(stream.end(), last.begin(), last.end());
    TruehdDecoder decoder;
    for (std::size_t chunk = 1; chunk <= stream.size(); ++chunk) {
        decoder.reset();
        auto bytes = Bytes(stream);
        unsigned position = 0;
        while (!bytes.empty()) {
            const auto n = std::min(chunk, bytes.size());
            const auto r = decoder.push(bytes.first(n));
            CHECK(r.consumed_bytes > 0 && r.consumed_bytes <= n);
            bytes = bytes.subspan(r.consumed_bytes);
            if (r.status == TruehdStatus::need_input) {
                CHECK(r.frames == 0 && r.consumed_bytes == n);
                continue;
            }
            CHECK(r.status == TruehdStatus::unit_ready && r.channels == 1);
            CHECK(r.output_sample == position && r.frames == (position == 80 ? 31 : 40));
            for (unsigned i = 0; i < r.frames; ++i)
                CHECK(r.pcm[i] == static_cast<int>(position + i) - 4);
            position += r.frames;
        }
        CHECK(position == 111);
        CHECK(decoder.finish().status == TruehdStatus::end);
        CHECK(decoder.finish().byte_offset == stream.size());
        CHECK(decoder.push(start).status == TruehdStatus::error);
    }
}

void selective_updates() {
    // Mask 0x8a selects only size, FIR and offset. The next block omits
    // the mask flag itself. Its unit predictor continues across the boundary.
    constexpr auto fir = hex("a025ffd8f8726fba00f16002b752000000008c7f10140000000000000000691a2014"
                             "f1ea0000000000000018c6000000002de2a08c4461200200ffa88311184802003ffffffff0002f51");
    // Mask 0xa2 selects a two-bit output shift in place of prediction.
    constexpr auto shifted = hex("a023ffd8f8726fba00f16002b752000000008c7f10140000000000000000691a2012"
                                 "f1ea0000000000000018c6000000002de8a089600200ffa8825802003ffffffff0005d1d");
    const auto a = TruehdDecoder{}.push(fir);
    const auto b = TruehdDecoder{}.push(shifted);
    CHECK(a.frames == 40 && b.frames == 40);
    for (int i = 0; i < 40; ++i) {
        const auto n = static_cast<unsigned>(i);
        CHECK(a.pcm[n] == (i < 8 ? (i + 1) * 8 : 64 + (i - 7) * 32));
        CHECK(b.pcm[n] == (i < 8 ? 32 : 128));
    }
}

void eight_channels() {
    // Constant offsets 1..8 in three substreams (2+4+2). Only the main
    // header changes for the two height layouts. The minor AU omits all parameters.
    constexpr auto seven = hex("6044ffc8f8726fba0007804fb752000000008c7f307c00000000000000001f12"
                               "200e20212031f1eafff0011000000008420000000003fe8a0480010120008040f54f"
                               "f1eafff025500000000842000000000210620ab88a0480030120010048005012001804007bc3"
                               "f1ebfff067700000000842000000000210620a30eb88a04800701200200466b9");
    constexpr auto minor_unit = hex("d00bfff06002600460064000e91d4000e91d4000e91d");
    constexpr auto top_front = hex("f8726fba0007801fb752000000008c7f307c0000000000000000a69f");
    constexpr auto top_side = hex("f8726fba0007801fb752080000008c7f307c00000000000000006566");
    TruehdDecoder decoder;
    TruehdPcmResult held;
    for (auto byte : seven) held = decoder.push(Bytes(&byte, 1));
    CHECK(held.status == TruehdStatus::unit_ready && held.frames == 40 && held.channels == 8);
    CHECK(held.presentation == 2 && held.substream_mask == 7);
    CHECK(held.speakers.size() == 8 && held.speakers[4] == SpeakerRole::side_left);
    CHECK(held.speakers[6] == SpeakerRole::rear_left);
    for (unsigned i = 0; i < held.frames * held.channels; ++i)
        CHECK(held.pcm[i] == static_cast<int>(i % 8) + 1);
    const auto more = decoder.push(minor_unit);
    CHECK(more.output_sample == 65560 && more.pcm == held.pcm && more.byte_offset == seven.size());
    for (const auto& header : {top_front, top_side}) {
        auto stream = seven;
        std::copy(header.begin(), header.end(), stream.begin() + 4);
        decoder.reset();
        const auto result = decoder.push(stream);
        CHECK(result.channels == 8 && result.speakers.size() == 8 && result.pcm == held.pcm);
        CHECK(result.speakers[4] == SpeakerRole::surround_left);
        CHECK(result.speakers[6] == (header == top_front ? SpeakerRole::top_front_left : SpeakerRole::top_side_left));
        CHECK(held.speakers[6] == SpeakerRole::rear_left);
    }
    TruehdDecoder selected(TruehdPresentation::six_channel);
    CHECK(selected.push(seven).frames == 40);
    selected.reset();
    const auto six = selected.push(seven);
    CHECK(six.channels == 6 && six.presentation == 1 && six.substream_mask == 3);
    CHECK(six.pcm[5] == 6 && six.pcm[6] == 1);

    // Same columns at 176.4 kHz. The minor AU inherits a 160-frame block
    // in each substream and its output clock crosses the 16-bit boundary.
    constexpr auto high = hex("7044ff50f8726fbaa007804fb752000000008c7f307c00000000000000007b7f"
                              "200e20212031f1eafff0011000000008420000000003fea80480010120008040d785"
                              "f1eafff025500000000842000000000210620ab8a80480030120010048005012001804005963"
                              "f1ebfff067700000000842000000000210620a30eb8a804800701200200444c1");
    decoder.reset();
    const auto first = decoder.push(high);
    CHECK(first.status == TruehdStatus::unit_ready && first.sample_rate == 176400);
    CHECK(first.output_sample == 65520 && first.frames == 160 && first.channels == 8);
    for (unsigned i = 0; i < first.frames * first.channels; ++i)
        CHECK(first.pcm[i] == static_cast<int>(i % 8) + 1);
    CHECK(decoder.push(Bytes(minor_unit).first(7)).status == TruehdStatus::need_input);
    TruehdDecoder resumed(decoder);
    decoder.reset();
    CHECK(decoder.push(seven).sample_rate == 48000);
    const auto continuation = resumed.push(Bytes(minor_unit).subspan(7));
    CHECK(continuation.status == TruehdStatus::unit_ready && continuation.sample_rate == 176400);
    CHECK(continuation.output_sample == 65680 && continuation.frames == 160 && continuation.channels == 8);
    CHECK(std::equal(first.pcm.begin(), first.pcm.begin() + first.frames * first.channels,
                     continuation.pcm.begin()));
}

void fourth_signal_lifetime() {
    // All four substreams, an Evolution envelope with an unaligned
    // OAMD payload, LFE and 11 dynamic signals. Constant values 1..12.
    constexpr auto first = hex("3063ffc8f8726fba0007804fb752100000008c7f43fc00000000000000011f9ebc00b1bd200e202120312046"
                               "f1eafff0011000000008420000000003fe8a0480010120008040f54f"
                               "f1eafff025500000000842000000000210620ab88a0480030120010048005012001804007bc3"
                               "f1ebfff067700000000842000000000210620a30eb88a04800701200200466b9"
                               "f1ecfff08bb00000000842000000000210620a30e4125174e8a048009012002804800b01200300401494"
                               "9006000902e01c20417800200067");
    constexpr auto following = hex("600efff060026004600660084000e91d4000e91d4000e91d4000e91d");
    TruehdPcmResult held;
    {
        TruehdDecoder decoder(TruehdPresentation::fourth);
        for (auto byte : first) held = decoder.push(Bytes(&byte, 1));
        CHECK(held.status == TruehdStatus::unit_ready && held.frames == 40 && held.channels == 12);
        const auto next = decoder.push(following);
        CHECK(next.output_sample == 65560 && next.pcm == held.pcm && !next.oamd);
        CHECK(next.fourth_slots == held.fourth_slots && decoder.finish().status == TruehdStatus::end);
        decoder.reset();
        CHECK(decoder.push(first).presentation == 3);
    }
    CHECK(held.speakers.empty() && held.fourth_slots.size() == 12);
    CHECK(std::get<OamdBedSlot>(held.fourth_slots[0]).speaker == OamdSpeaker::lfe);
    CHECK(std::get<OamdDynamicSlot>(held.fourth_slots[11]).ordinal == 10);
    CHECK(held.oamd && held.oamd->config.sample_offset == 7);
    CHECK(held.oamd->frame.program.slots == held.fourth_slots);
    CHECK(held.oamd->frame.payload == std::vector<std::uint8_t>({0x17, 0x80}));
    for (unsigned i = 0; i < held.channels * held.frames; ++i)
        CHECK(held.pcm[i] == static_cast<int>(i % 12) + 1);

    // Same authored source and raw Evolution fields, now with 80-frame
    // blocks. The restart clock wraps before the next AU.
    constexpr auto high = hex("d063ffa0f8726fba1007804fb752100000008c7f43fc00000000000000011f9ebc007691200e202120312046"
                              "f1eafff0011000000008420000000003fe940480010120008040eb09"
                              "f1eafff025500000000842000000000210620ab89404800301200100480050120018040065a3"
                              "f1ebfff067700000000842000000000210620a30eb8940480070120020048791"
                              "f1ecfff08bb00000000842000000000210620a30e4125174e94048009012002804800b0120030040f592"
                              "9006000902e01c20417800200067");
    TruehdDecoder decoder(TruehdPresentation::fourth);
    const auto entry = decoder.push(high);
    CHECK(entry.status == TruehdStatus::unit_ready && entry.sample_rate == 96000 && entry.frames == 80);
    CHECK(entry.output_sample == 65520 && entry.fourth_slots == held.fourth_slots);
    CHECK(entry.oamd && entry.oamd->config.sample_offset == 7 && entry.oamd->frame.payload == held.oamd->frame.payload);
    const auto next = decoder.push(following);
    CHECK(next.status == TruehdStatus::unit_ready && next.output_sample == 65600 && !next.oamd);
    CHECK(next.frames == 80 && next.channels == 12 && next.pcm == entry.pcm);
    for (unsigned i = 0; i < next.channels * next.frames; ++i)
        CHECK(next.pcm[i] == static_cast<int>(i % 12) + 1);

    // 44.1 kHz retains the same 40-frame blocks. Only the compatibility
    // presentations can use this rate on a four-substream carrier.
    constexpr auto header = hex("f8726fba8007804fb752100000008c7f43fc00000000000000011f9ebc008833");
    auto alternate = first;
    std::copy(header.begin(), header.end(), alternate.begin() + 4);
    const auto compat = TruehdDecoder(TruehdPresentation::eight_channel).push(alternate);
    CHECK(compat.sample_rate == 44100 && compat.frames == 40 && compat.channels == 8);
    for (unsigned i = 0; i < compat.frames * compat.channels; ++i)
        CHECK(compat.pcm[i] == static_cast<int>(i % 8) + 1);
    const auto rejected = TruehdDecoder(TruehdPresentation::fourth).push(alternate);
    CHECK(rejected.status == TruehdStatus::error && rejected.error == "unsupported_fourth_sample_rate");
}

void failures() {
    // Independent header and segment CRCs are valid. The second restart
    // declares 1 for the preceding PCM check instead of the expected zero.
    constexpr auto mismatch = hex("f0230000f8726fba00f16002b752000000008c7f10140000000000000000691a2012"
                                  "f1ea0028000000000018c6002000004da08120000222b3c4d5a44031118440008080aace");
    TruehdDecoder decoder;
    const auto held = decoder.push(start);
    const auto bad = decoder.push(mismatch);
    CHECK(bad.status == TruehdStatus::error && bad.error == "lossless_check");
    CHECK(bad.frames == 0 && bad.byte_offset == start.size());
    CHECK(decoder.push(next_unit).consumed_bytes == 0);
    CHECK(decoder.finish().byte_offset == start.size() && decoder.finish().error == bad.error);
    decoder.reset();
    // Independent restart has no preceding interval to compare.
    const auto seek = decoder.push(mismatch);
    CHECK(seek.status == TruehdStatus::unit_ready && seek.output_sample == 40);
    CHECK(held.pcm[39] == 35 && seek.pcm == held.pcm);
    decoder.reset();
    CHECK(decoder.push(next_unit).status == TruehdStatus::error);
    decoder.reset();
    CHECK(decoder.push(start).frames == 40);
    CHECK(decoder.push(next_unit).frames == 40);
    CHECK(decoder.push(last).frames == 31);
    CHECK(decoder.push(next_unit).error == "data_after_terminator");
    CHECK(decoder.finish().status == TruehdStatus::error);
    decoder.reset();
    CHECK(decoder.push(Bytes(start).first(19)).status == TruehdStatus::need_input);
    CHECK(decoder.finish().error == "truncated_unit");

    // Coefficient field width 16 plus three scaling bits, then a separate
    // segment carrying five 8-sample blocks instead of the permitted four.
    constexpr auto wide = hex("801fffd8f8726fba00f16002b752000000008c7f10140000000000000000691a200e"
                              "f1ea0000000000000018c6000000002da28188c18001100020009a5c");
    constexpr auto excess = hex("a01effd8f8726fba00f16002b752000000008c7f10140000000000000000691a200d"
                                "f1ea0000000000000018c6000000002da0812000c0004000c0e0");
    decoder.reset();
    CHECK(decoder.push(wide).error == "unsupported_coefficient_width");
    decoder.reset();
    CHECK(decoder.push(excess).error == "too_many_blocks");
}
} // namespace

int main() try {
    chunked();
    selective_updates();
    eight_channels();
    fourth_signal_lifetime();
    failures();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
