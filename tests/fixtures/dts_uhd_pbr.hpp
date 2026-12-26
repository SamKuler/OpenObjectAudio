// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_groups.hpp"

namespace dts_uhd_fixture::pbr {

using uhd_fixture::Pbr;

inline Bytes audio(unsigned au, Rate rate = {}) {
    const auto count = 512u << rate.shift;
    auto [common, set] = xll(count, au * count, rate.xll_code);
    common.insert(common.end(), set.begin(), set.end());
    return common;
}

// Even AUs establish the front pair. Odd AUs inherit the waveform IDs,
// reverse the metadata order and move both sources to the surrounds.
inline Bytes packet(unsigned au, std::optional<Pbr> pbr, Rate rate = {}, bool silence = false) {
    const auto count = 512u << rate.shift;
    auto [common, set] = xll(count, au * count, rate.xll_code, silence);
    const bool sync = au % 2 == 0;
    Bytes md;
    if (sync) md = metadata(512);
    else {
        auto update = group_data::header(false, {11, 7});
        for (const unsigned azimuth : {193u, 47u}) {
            update.put(5, 0b11101); // Active, change azimuth only.
            update.put(8, azimuth);
            update.put(2, 0); // Retain smoothing, no extension.
        }
        md = std::move(update.data);
    }
    const bool align_header = !pbr;
    return uhd_fixture::frame(sync, {std::move(md)},
        {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
        true, 512, rate.clock_code, rate.shift, {uhd_fixture::Presentation{}},
        align_header, false, std::move(pbr));
}

// TS 103 491 §6.4.16.6. Acquire at AU 0 with a delay of 0, 1 or 2.
// The first audible XLL header and channel set can span three payloads.
inline std::vector<Bytes> prefetch(unsigned delay, Rate rate = {}) {
    const auto first = audio(delay, rate);
    std::vector<Bytes> result;
    auto next = first.begin();
    for (unsigned i = 0; i < delay; ++i) {
        const auto end = first.begin() + (i ? 512 : 8);
        Pbr p{Bytes(next, end)};
        if (!i) {
            p.sync_offset_bytes = 0;
            p.delay_frames = delay;
        }
        result.push_back(packet(i, std::move(p), rate));
        next = end;
    }
    Pbr playable{Bytes(next, first.end())};
    if (!delay) playable.sync_offset_bytes = 0;
    result.push_back(packet(delay, std::move(playable), rate));
    for (unsigned au = delay + 1; au < 4; ++au)
        result.push_back(packet(au, Pbr{audio(au, rate), 0}, rate));
    return result;
}

inline std::vector<Bytes> units(Rate rate = {}, bool reference = false) {
    std::vector<Bytes> result;
    if (reference) {
        for (unsigned au = 0; au < 8; ++au) result.push_back(packet(au, std::nullopt, rate));
        return result;
    }

    // Enter in the tail of an earlier XLL frame. A marker eight bytes
    // into AU 1 points at AU 3's common header, with two AUs of delay.
    const auto prior = audio(2, rate);
    auto current = audio(3, rate);
    result.push_back(packet(0, Pbr{Bytes(prior.end() - 20, prior.end() - 8)}, rate));
    Bytes initial(prior.end() - 8, prior.end());
    initial.insert(initial.end(), current.begin(), current.begin() + 8);
    result.push_back(packet(1, Pbr{std::move(initial), 8, 2}, rate));
    result.push_back(packet(2, Pbr{Bytes(current.begin() + 8, current.begin() + 512)}, rate));

    // AUs 3 and 4 finish the current payload, then prefetch a header
    // prefix and a partial set, respectively. The new delays describe
    // fresh acquisition. The continuing decoder consumes one AU each.
    unsigned held = 512;
    for (const unsigned ahead : {12u, 1024u}) {
        const auto au = static_cast<unsigned>(result.size());
        auto next = audio(au + 1, rate);
        Bytes payload(current.begin() + held, current.end());
        const auto offset = static_cast<unsigned>(payload.size());
        payload.insert(payload.end(), next.begin(), next.begin() + ahead);
        result.push_back(packet(au, Pbr{std::move(payload), offset, 1}, rate));
        current = std::move(next);
        held = ahead;
    }
    result.push_back(packet(5, Pbr{Bytes(current.begin() + held, current.end())}, rate));

    // AU 6 holds a complete AU plus all but one DWORD of the next.
    auto both = audio(6, rate);
    const auto last = audio(7, rate);
    both.insert(both.end(), last.begin(), last.end() - 4);
    result.push_back(packet(6, Pbr{std::move(both), 0}, rate));
    result.push_back(packet(7, Pbr{Bytes(last.end() - 4, last.end())}, rate));
    return result;
}

inline Bytes stream(Rate rate = {}, bool reference = false) {
    Bytes bytes;
    for (const auto& au : units(rate, reference)) bytes.insert(bytes.end(), au.begin(), au.end());
    return bytes;
}

// 4096 ticks at 48 kHz, with a 192 kHz XLL frame. In the delayed
// variant the first physical AU supplies half of its common header.
inline Bytes long_frame(bool delayed) {
    auto [common, set] = xll(16384, 0, 14);
    Bytes payload = common;
    payload.insert(payload.end(), set.begin(), set.end());
    const std::vector<uhd_fixture::Audio> chunks{{2, 0x40, std::move(common)}, {3, 0x41, std::move(set)}};
    const auto cut = delayed ? 8 : payload.size();
    auto first = uhd_fixture::frame(true, {metadata(4096)}, chunks, true, 4096, 2, 2,
        {uhd_fixture::Presentation{}}, false, false, Pbr{Bytes(payload.begin(), payload.begin() + cut), 0, delayed});
    if (delayed) {
        const auto next = uhd_fixture::frame(false, {}, chunks, false, 4096, 2, 2,
            {uhd_fixture::Presentation{}}, false, false, Pbr{Bytes(payload.begin() + cut, payload.end())});
        first.insert(first.end(), next.begin(), next.end());
    }
    return first;
}

// A continuous non-PBR stream with three coded silence frames exercises
// the same filter history as the buffered stream's acquisition interval.
inline Bytes silence_reference() {
    Bytes bytes;
    for (unsigned au = 0; au < 8; ++au) {
        const auto unit = packet(au, std::nullopt, {}, au < 3);
        bytes.insert(bytes.end(), unit.begin(), unit.end());
    }
    return bytes;
}

} // namespace dts_uhd_fixture::pbr
