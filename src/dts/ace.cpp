// SPDX-License-Identifier: Apache-2.0
#include "ace.hpp"
#include "uhd_layout.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;
constexpr std::initializer_list<unsigned> frame_widths{1,1,2,2,2,4,4,16}; // Table 8-16.

std::string_view frame_prefix(Bits& bits, const DtsUhdFrame& frame, Format& fmt, bool& padded) {
    if (frame.sync_frame) {
        fmt.deemphasis = !bits.flag();
        if (!fmt.deemphasis && bits.flag()) return "unsupported_ace_deemphasis";
        if (!bits.flag()) return "unsupported_ace_frame_duration";
        fmt.rate = bits.flag() ? 48000 : 44100;
        if (fmt.rate != frame.sample_rate) return "ace_sample_rate_mismatch";
    }
    // Table 9-12 signals one set with zero. Compact TS instead surrounds
    // the padding flag with two one-bit markers.
    const auto compact = bits.flag();
    padded = bits.flag();
    if ((compact && !bits.flag()) || (!frame.sync_frame && fmt.compact != compact))
        return "unsupported_ace_stream_sets";
    fmt.compact = compact;
    return {};
}

void composition(Bits& bits, Format& fmt) {
    // Table 9-17. Each preset describes groups of streams, not speaker assignments.
    constexpr unsigned counts[][3]{
        {0,1,0}, {0,0,1}, {1,1,2}, {1,1,3}, {1,1,5},
        {0,1,2}, {0,0,4}, {1,1,4}, {1,2,3}, {1,2,4}};
    const auto count = [&] { return bits.limits(frame_widths); };
    const auto code = count();
    if (code < std::size(counts)) {
        fmt.lfe = counts[code][0];
        fmt.mono = counts[code][1];
        fmt.stereo = counts[code][2];
    } else if (code == 10) {
        fmt.lfe = count();
        if (fmt.lfe > 1 || (fmt.lfe && count())) throw "unsupported_ace_lfe_count"sv;
        fmt.mono = count();
        fmt.stereo = count();
    } else throw "invalid_ace_composition"sv;
    if (!fmt.channels() || fmt.full_band_channels() > 9) throw "unsupported_ace_channel_count"sv;
    constexpr unsigned band_count[]{17, 19, 21, 22};
    // Table 9-21 omits the selector for exactly one full-band stream.
    // An LFE on its own still signals per-type or per-stream bandwidth.
    if (fmt.streams() != 1 && !bits.flag()) {
        const auto mono = band_count[bits.read(2)];
        const auto stereo = band_count[bits.read(2)];
        for (unsigned i = 0; i < fmt.streams(); ++i) fmt.bands[i] = i < fmt.mono ? mono : stereo;
    } else {
        for (unsigned i = 0; i < fmt.streams(); ++i) fmt.bands[i] = band_count[bits.read(2)];
    }
}

unsigned low_size(Bits& bits) {
    const unsigned prefix = bits.read(5);
    if (prefix < 24) return prefix;
    const unsigned value = 24 + ((prefix - 24) << 5) + bits.read(5);
    return value == 279 ? value + bits.read(22) : value;
}
} // namespace

Packet parse_packet(const DtsUhdFrame& frame, Bytes unit, const Format& previous, LayoutHint hint) {
    const auto audio = unit.last(frame.audio_bytes);
    Bits bits(audio);
    if (bits.flag() != frame.sync_frame) throw "ace_sync_mismatch"sv;
    Packet p;
    auto& fmt = p.format;
    if (!frame.sync_frame) fmt = previous;
    auto alternate = bits;
    bool padded{};
    if (const auto error = frame_prefix(bits, frame, fmt, padded); !error.empty()) {
        // §9.4.3.1 describes a reserved zero omitted in Table 9-8. With
        // one explicit set its prefix is 1001R0 or 10101R0 (R = rate).
        // Table 9-8 would see a reserved duration or a missing TS marker.
        if (!frame.sync_frame || alternate.flag()) throw error;
        if (!frame_prefix(alternate, frame, fmt, padded).empty() || fmt.compact) throw error;
        bits = alternate;
    }
    const auto compact = fmt.compact;
    fmt.streamset_id = compact ? 0 : bits.limits(frame_widths);
    // Table 9-15. Only a matching set inherits its grouping and bandwidth.
    // The compact form has no explicit ID to signal a set replacement.
    const bool replacement = previous.rate && previous.streamset_id != fmt.streamset_id;
    if (replacement && (compact || previous.compact))
        throw "unsupported_ace_streamset_change"sv;
    if (frame.sync_frame || replacement) {
        composition(bits, fmt);
        if (frame.sync_frame) {
            p.layout = read_layout(unit.subspan(frame.ftoc_bytes, frame.metadata_bytes), fmt, hint);
            // A track declaration constrains even unambiguous headers.
            if (hint.channel_mask && uhd_channel_mask(p.layout) != hint.channel_mask)
                throw "invalid_ace_channel_mask_mismatch"sv;
            // Tables 7-26 and 9-15. A new bed requires a new set. Compare
            // mask bits because 45° and 60° heights share speaker roles.
            p.replaces_layout = previous.rate && fmt.activity_mask != previous.activity_mask;
            if (p.replaces_layout && !replacement) throw "unsupported_ace_format_change"sv;
        }
        if (previous.rate && !p.replaces_layout && !fmt.compatible_grouping(previous, hint))
            throw "unsupported_ace_format_change"sv;
    }

    const auto lfe_bytes = fmt.lfe ? low_size(bits) : 0;
    std::array<unsigned, 9> sizes{};
    for (unsigned i = 0; i < fmt.streams(); ++i)
        sizes[i] = bits.vlc({2, 7, 9, 13}, {24, 32});
    if (padded && !compact) p.padding = bits.vlc({7, 31});
    // TS 103 491 §3.4 leaves alignment bit values unspecified.
    bits.skip((8 - bits.used() % 8) % 8);
    p.header_bytes = bits.used() / 8;
    auto rest = audio.subspan(p.header_bytes);
    const auto take = [&](unsigned n) {
        if (!n || n > rest.size()) throw "invalid_ace_stream_size"sv;
        const auto payload = rest.first(n);
        rest = rest.subspan(n);
        return payload;
    };
    if (fmt.lfe) p.lfe = take(lfe_bytes);
    for (unsigned i = 0; i < fmt.streams(); ++i) p.payloads[i] = take(sizes[i]);
    if (padded && compact) {
        Bits trailer(rest);
        p.padding = trailer.vlc({7, 31});
        if (p.padding < trailer.used() / 8) throw "invalid_ace_padding"sv;
    }
    if (p.padding != rest.size()) throw "invalid_ace_payload_length"sv;
    return p;
}

AllocationStats& AllocationStats::operator+=(const AllocationStats& other) {
    for (unsigned i = 0; i < models.size(); ++i) models[i] += other.models[i];
    streams_with_spare_bytes += other.streams_with_spare_bytes;
    nonzero_spare_streams += other.nonzero_spare_streams;
    over_budget_streams += other.over_budget_streams;
    max_spare_bits = std::max(max_spare_bits, other.max_spare_bits);
    max_deficit_bits = std::max(max_deficit_bits, other.max_deficit_bits);
    return *this;
}

std::span<const Plane> Decoder::decode(const Packet& p, bool sync, const Observer& observe) {
    stats_ = {};
    failure_.reset();
    const auto& fmt = p.format;
    // LFE interpolation needs the same one-AU lookahead as spectral lanes.
    const bool ready = pending_;
    if (!ready) {
        if (!sync) throw "ace_sync_required"sv;
        output_.resize(fmt.channels());
        pending_ = true;
    } else if (p.replaces_layout || fmt.rate != format_.rate) {
        // Fixed-plane exports keep one layout. A host supplies a fresh
        // decoder for a replacement bed and drains the old one separately.
        throw "unsupported_ace_format_change"sv;
    }
    // Tables 9-15 and 9-23 link stream history by ID, independently of
    // the presentation clock. Close the old set with the normal end window.
    const bool continuing = ready && fmt.streamset_id == format_.streamset_id;
    if (!continuing) {
        if (ready) finish_set();
        lanes_.resize(fmt.streams());
    }
    const bool predictive = continuing && !sync;
    format_ = fmt;
    if (fmt.lfe) {
        Bits bits(p.lfe);
        decode_lfe(bits, bass_, output_[0], predictive);
    }
    auto dest = std::span(output_).subspan(fmt.lfe);
    for (unsigned i = 0; i < fmt.streams(); ++i) {
        auto& lane = lanes_[i];
        Stream s;
        s.channels = i < fmt.mono ? 1 : 2;
        s.rate = fmt.rate;
        s.effective_bands = fmt.bands[i];
        s.deemphasis = fmt.deemphasis;
        s.predictive = predictive;
        s.options = options_;
        if (predictive) s.seed = lane.previous.seed;
        else s.seed ^= 0x9e3779b9u * (i + 1);
        Bits bits(p.payloads[i]);
        std::optional<StreamTrace> trace;
        if (observe) trace.emplace();
        try {
            decode_stream(bits, s, predictive ? &lane.previous : nullptr, trace ? &*trace : nullptr);
        } catch (std::string_view) {
            failure_ = StreamFailure{i, bits.used()};
            throw;
        }
        if (trace) observe(i, s, *trace);
        if (s.coding_mode != 1 && s.coded_bands) {
            ++stats_.models[s.model];
            if (s.unallocated < 0) {
                ++stats_.over_budget_streams;
                stats_.max_deficit_bits = std::max(stats_.max_deficit_bits, -s.unallocated);
            }
            stats_.max_spare_bits = std::max(stats_.max_spare_bits, bits.left());
            if (bits.left() >= 8) {
                ++stats_.streams_with_spare_bytes;
                if (trace ? trace->spare_nonzero : bits.remaining_nonzero()) ++stats_.nonzero_spare_streams;
            }
        }
        synthesize(s, lane.synthesis, dest.first(s.channels));
        dest = dest.subspan(s.channels);
        lane.previous = std::move(s);
    }
    return ready ? pcm() : std::span<const Plane>{};
}

void Decoder::finish_set() {
    if (format_.lfe) flush_lfe(bass_, output_[0]);
    auto dest = std::span(output_).subspan(format_.lfe);
    for (auto& lane : lanes_) {
        Stream tail;
        tail.rate = format_.rate;
        tail.channels = lane.previous.channels;
        tail.short_frame = lane.synthesis.short_frame;
        synthesize(tail, lane.synthesis, dest.first(tail.channels));
        dest = dest.subspan(tail.channels);
    }
    lanes_.clear();
    bass_ = {};
}

std::span<const Plane> Decoder::finish() {
    if (!pending_) return {};
    finish_set();
    pending_ = false;
    return pcm();
}

std::span<const Plane> Decoder::pcm() {
    for (unsigned i = format_.lfe; i < output_.size(); ++i)
        for (auto& sample : output_[i]) sample *= 0x1p-15f;
    for (const auto& channel : output_)
        for (auto sample : channel)
            if (!std::isfinite(sample)) throw "invalid_ace_pcm"sv;
    return output_;
}

} // namespace ooa::dts::ace
