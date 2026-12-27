// SPDX-License-Identifier: Apache-2.0
#include "dts_iv.hpp"
#include "../dts/hd_layout.hpp"
#include "../dts/lbr_frame.hpp"
#include "iec61937_internal.hpp"

#include <ooa/dts_access_unit.hpp>
#include <algorithm>
#include <bit>

namespace ooa::iec {

static constexpr unsigned pair_bytes = 4; // One IEC 60958 stereo frame.
static constexpr unsigned pause_bytes = 12; // Eight-byte preamble, Pd = 32 bits.
static constexpr unsigned kodi_pause_bytes = 3 * 8 * 2; // Three eight-channel carrier frames.

static bool has_sync(Bytes data) noexcept {
    return word(data, 0) == 0xf872 && word(data, 2) == 0x4e1f;
}

static bool chunk_marker(Bytes wire) {
    return !word(wire, 10) && !word(wire, 12) && !word(wire, 14) && word(wire, 16) == 0xfefe;
}

namespace {

// IEC 61937-5 AMD1, Table 7. Every fragment carries its own index bound.
struct MbControl {
    unsigned bits;
    unsigned count() const { return 1u << ((bits >> 5) & 3); }
    unsigned index() const { return (bits >> 2) & 7; }
    unsigned factor() const { return 8u >> (bits & 3); }
    bool valid() const { return !(bits & 0x80) && index() < count(); }
};

enum class Prefix { incomplete, invalid, ready };

Prefix fefe_header(Bytes wire, unsigned pd) {
    if (pd <= 12 || wire[8] != 1) return Prefix::invalid;
    if (wire.size() < 20) return Prefix::incomplete;
    return chunk_marker(wire) && word(wire, 18) == pd - 12 ? Prefix::ready : Prefix::invalid;
}

Prefix associated_header(DtsIvHeader& header, Bytes wire) {
    if (!header.uhd) {
        if (!header.read_hd_wrapper(wire).empty()) return Prefix::invalid;
        return header.hd_size ? Prefix::ready : Prefix::incomplete;
    }
    if (wire.size() < 10) return Prefix::incomplete;
    const MbControl control{wire[9]};
    if (!control.valid()) return Prefix::invalid;
    // Only index zero identifies the mapping without history. A later
    // raw fragment can begin with 01, even when acquired mid-sequence.
    if (!control.index() && wire[8] == 1) return fefe_header(wire, header.pd);
    return Prefix::ready;
}

} // namespace

std::string_view DtsIvHeader::parse(Bytes preamble, unsigned pause_channels, bool resync) noexcept {
    if (!has_sync(preamble)) return "invalid IEC sync";
    const auto pc = word(preamble, 4);
    pd = word(preamble, 6);
    // IEC 61937-1 §7.2, Table 9. Only STOP ends the frame sequence.
    stop = pc == 0x0103;
    pause = pc == 3 || stop;
    if (pause) {
        if (!pause_channels || pd != 32) return "unexpected DTS pause burst";
        // A pause can extend by less than one further record. Eight
        // lanes also allow a single Kodi pause over three carrier frames.
        period_bytes = pause_channels == 8 ? kodi_pause_bytes : 2 * pause_bytes - pair_bytes;
        return {};
    }
    const auto code = (pc >> 8) & 7;
    // IEC 61937-1 §6.1.8.6. A single-service receiver selects stream 0.
    associated = (pc >> 13) != 0;
    const auto type = pc & 0x187fu; // Data type and Type IV profile.
    uhd = type == 0x811;
    if (code > 5 || (!uhd && (type != 0x11 || code < 2)))
        return "unsupported DTS type IV preamble";
    period_bytes = 2048u << code;
    if (!pd || pd > period_bytes - detail::iec61937_overhead) return "invalid IEC length";
    flagged = (pc & 0x80) != 0;
    if (associated && !resync) return "expected primary DTS type IV burst";
    if (flagged && !resync) return "DTS type IV payload marked invalid";
    if (uhd && !flagged && pd < 2) return "empty DTS-UHD fragment";
    if (!uhd && !flagged) {
        if (pd < 12) return "short DTS-HD wrapper";
        if (detail::dts_hd_pd(pd) != pd) return "invalid DTS-HD wrapper length";
    }
    return {};
}

std::string_view DtsIvHeader::read_hd_wrapper(Bytes wire) noexcept {
    if (hd_size || wire.size() < 20) return {};
    if (word(wire, 8) != 0x0100 || !chunk_marker(wire)) return "invalid DTS-HD wrapper";
    const auto size = word(wire, 18);
    if (!size || detail::dts_hd_pd(12 + size) != pd) return "invalid DTS-HD wrapper length";
    if (size < 4) return "truncated_dts_sync";
    hd_size = size;
    return {};
}

std::optional<std::size_t> DtsIvHeader::pause_length(Bytes wire, bool aligned, bool at_end) const noexcept {
    if (wire.size() >= pause_bytes && word(wire, 10)) return 0;
    if (wire.size() < period_bytes && !at_end) return std::nullopt;
    if (wire.size() < pause_bytes) return 0;

    // IEC 61937-5 §5.3.4. Each interval is measured in stereo pairs.
    // Only the train as a whole must span complete carrier frames.
    std::size_t n = pause_bytes;
    while (n + pair_bytes <= wire.size() && !has_sync(wire.subspan(n))) {
        if (word(wire, n) || word(wire, n + 2)) return 0;
        n += pair_bytes;
    }
    if (aligned && n == kodi_pause_bytes) return n;
    return n < 2 * pause_bytes ? n : 0;
}

bool DtsIvHeader::invalid_associated_payload(Bytes wire) {
    const auto prefix = associated_header(*this, wire);
    return prefix == Prefix::invalid || (prefix == Prefix::ready && invalid_spacing(wire, false));
}

bool DtsIvHeader::capture_continuation(Bytes wire, unsigned stride, std::uint64_t contiguous, std::uint64_t elapsed) {
    if (!uhd || wire.size() < 10) return false;
    const MbControl control{wire[9]};
    const auto preceding = control.index() * period_bytes / stride;
    if (!control.valid() || preceding <= contiguous || preceding > elapsed) return false;
    // Without the first fragment, Pc and MaxBursts still fix the AU
    // duration on a stamped carrier. Of the TS 103 491 §6.4.6 clocks,
    // only 512 × (1, 2, 4, 8) ticks fit a power-of-two burst period.
    const auto ticks = period_bytes * control.count() / (4 * stride);
    if (ticks < 512 || ticks > 4096) return false;
    return !invalid_spacing(wire, true) && !(stride == 16 && stereo_only);
}

bool DtsIvHeader::invalid_spacing(Bytes wire, bool allow_associated) {
    // IEC 61937-1 §§6.1.6, 6.3. The period ends at the next Pa of
    // the same stream. Other services can occupy its unused space.
    if (!checked_) {
        checked_ = payload_end_ = 8 + used_bytes();
        next_pa_ = detail::iec61937_overhead + pd;
    }
    while (checked_ < wire.size()) {
        // The low byte of an odd final word precedes its last payload byte.
        if (checked_ == payload_end_ && (checked_ & 1)) {
            if (wire[checked_ - 1]) return true;
            ++checked_;
        }
        const auto tail = wire.subspan(checked_);
        checked_ += std::ranges::find_if(tail, [](auto b) { return b != 0; }) - tail.begin();
        if (checked_ == wire.size()) break;
        // Pd includes the HD wrapper's own alignment. Preserve four
        // zero subframes between bursts and before the next primary Pa.
        if (!allow_associated || checked_ % pair_bytes || checked_ < next_pa_ ||
            checked_ + detail::iec61937_overhead >= period_bytes) return true;
        // Even a partial preamble must begin on a carrier frame.
        stereo_only |= (checked_ % 16) != 0;
        const auto preamble = wire.subspan(checked_);
        if (preamble.size() < 8) {
            // Pa/Pb alone could belong to another service. Pc is
            // decisive when a second primary Pa arrives too soon.
            if (preamble[0] != 0x72 || (preamble.size() >= 4 && !has_sync(preamble)) ||
                (preamble.size() >= 6 && !(word(preamble, 4) >> 13))) return true;
            break;
        }
        DtsIvHeader other;
        if (!other.parse(preamble, 0, true).empty() || !other.associated) return true;
        const auto next = checked_ + detail::iec61937_overhead + other.pd;
        if (next > period_bytes) return true;
        if (!other.flagged) {
            const auto prefix = associated_header(other, preamble);
            if (prefix != Prefix::ready) return prefix == Prefix::invalid;
        }
        next_pa_ = next;
        payload_end_ = checked_ + 8 + other.used_bytes();
        checked_ = payload_end_;
    }
    return false;
}

// Restore only newly arrived LE16 words. The compressed header can
// straddle both read boundaries and multiple Type IV fragments.
void DtsIvReader::unpack(DtsIvHeader& header, Bytes wire, unsigned start, unsigned end) {
    auto& pos = header.payload_pos;
    if (!pos) {
        pos = start;
        if (!pending()) {
            au_.clear();
            extent_ = {};
            prefix_required_ = 4; // Core, ExSS and FTOC sync words.
        }
    }
    const auto available = std::min<std::size_t>(end, (wire.size() - 8) & ~std::size_t{1});
    for (; pos < available; ++pos) au_.push_back(wire[8 + (pos ^ 1u)]);
}

std::string_view DtsIvReader::check_xll(DtsAccessUnitResult& parsed, bool resync) try {
    const auto exss = Bytes(au_).subspan(parsed.exss_offset);
    constexpr auto xll = static_cast<unsigned>(DtsHdComponentKind::xll);
    unsigned active{};
    for (auto& asset : std::span(parsed.hd.assets).first(parsed.hd.asset_count)) {
        // Strict reception can start with an independently timed Core
        // while its extension waits for sync. An XLL-only asset has no
        // fallback. Reacquisition always requires the full stream.
        if (!(asset.component_mask & xll)) continue;
        if (!resync && asset.component_mask != xll) continue;
        auto& buffer = xll_[asset.index];
        const auto id = 1u << asset.index;
        active |= id;
        if (!(xll_active_ & id)) buffer = {};
        const auto selection = buffer.select(asset, exss);
        if (!buffer.synced()) return "missing initial DTS-HD XLL sync";
        // A split header or an earlier prefetch may first expose the
        // selected frame's residual mask here, after AU inspection.
        if (dts::unbound_xll_residual(asset)) return "DTS-HD XLL residual has no matching Core";
        if (!selection.frame.empty()) xll_ready_ |= id;
    }
    xll_active_ = active;
    xll_ready_ &= active;
    return {};
} catch (std::string_view error) {
    return error;
}

// TS 102 114 §9.3. A new LBR sample clock can keep the same ExSS
// interval. Compare the decoder setup by asset ID, independent of wire
// order. A bitrate update leaves the synthesis history in place.
bool DtsIvReader::update_lbr(const DtsAccessUnitResult& parsed) {
    const auto& hd = parsed.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    constexpr auto lbr = static_cast<unsigned>(DtsHdComponentKind::lbr);
    if (parsed.has_core() || hd.mix_count ||
        std::ranges::any_of(assets, [](const auto& a) { return a.component_mask != lbr; })) {
        lbr_ = {};
        return false;
    }
    LbrStream next;
    bool independent = !hd.inherited_static;
    for (const auto& asset : assets) {
        const auto& component = asset.components[0];
        auto& setup = next.assets[asset.index];
        if (component.header_bytes == 16) {
            const auto header = Bytes(au_).subspan(component.byte_offset).first<16>();
            const auto init = dts::lbr::read_initialization(header);
            setup = {init.rate, init.groups, init.flags & 0x7f}; // Table 9-5, bit 7 reserved.
        } else {
            independent = false;
            setup = lbr_.assets[asset.index];
        }
    }
    // One segment covers every programme. A partial refresh can still
    // depend on a previous AU for another asset's initialization.
    bool changed = lbr_.pending_change;
    for (unsigned i = 0; i < hd.presentation_count; ++i) {
        const auto mask = hd.presentations[i].asset_masks[0];
        next.presentation_masks[i] = mask;
        const auto previous = lbr_.presentation_masks[i];
        if (!std::has_single_bit(previous) || !std::has_single_bit(mask)) continue;
        const auto id = static_cast<unsigned>(std::countr_zero(mask));
        if (mask != previous || next.assets[id] != lbr_.assets[id]) changed = true;
    }
    next.pending_change = changed && !independent;
    lbr_ = next;
    return independent && changed;
}

// Pc counts stereo pairs. A two-lane period lasts four pairs per tick.
static unsigned initial_hd_channels(unsigned period, unsigned ticks) {
    return period == ticks * 4 ? 2 : 8;
}

// The protected directory and LBR initialization can disprove a long
// period while a shorter, complete replacement is already in the pipe.
std::string_view DtsIvReader::check_hd_interval(const DtsHdFrame& hd, Bytes exss, const DtsFrame& core,
                                               unsigned period, bool resync) {
    if (!carrier_rate && resync && !hd.static_fields) return "missing initial DTS-HD declaration";
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const bool incomplete = exss.size() < hd.byte_count;
    detail::DtsInterval interval{hd.duration_samples, hd.reference_clock};
    if (core.frame_bytes) {
        // A complete AU has already passed this check in inspect_au.
        if (incomplete && hd.static_fields && core.samples * interval.clock != interval.ticks * core.sample_rate)
            return "dts_substream_duration_mismatch";
        interval = {core.samples, core.sample_rate};
    } else {
        // An embedded Core can set a different base clock over the same interval.
        const auto embedded = [](const auto& a) { return a.components[0].kind == DtsHdComponentKind::core; };
        if (!interval.clock) return {};
        if (std::ranges::none_of(assets, embedded)) {
            const auto lanes = channels ? channels : initial_hd_channels(period, interval.ticks);
            const auto expected = detail::dts_hd_period(interval.ticks, lanes);
            if (!expected) return "unsupported DTS-HD burst period";
            if (period != expected) return "DTS-HD period disagrees with payload";
        }
    }
    for (const auto& asset : assets) {
        const auto parts = std::span(asset.components).first(asset.component_count);
        const auto part = std::ranges::find(parts, DtsHdComponentKind::lbr, &DtsHdComponent::kind);
        if (part == parts.end()) continue;
        auto component = *part;
        if (incomplete) {
            const auto bytes = std::min<std::size_t>(component.byte_count, component.sync_present ? 16 : 4);
            const auto end = component.byte_offset + bytes;
            if (exss.size() < end) {
                prefix_required_ = au_.size() - exss.size() + end;
                return {};
            }
            const auto data = exss.subspan(component.byte_offset, bytes);
            if (const auto error = dts::inspect_lbr_header(component, data); !error.empty()) return error;
        }
        const auto header = exss.subspan(component.byte_offset, component.header_bytes);
        const auto known = hd_.lbr_assets_ & (1u << asset.index);
        const auto error = detail::dts_lbr_interval(header, interval, {hd_.lbr_ticks_, known ? hd_.lbr_clock_ : 0});
        if (!error.empty()) return error;
    }
    return {};
}

DtsIvReader::Result DtsIvReader::read_hd(DtsIvHeader& header, Bytes wire, bool resync) {
    if (const auto error = header.read_hd_wrapper(wire); !error.empty()) return {error};
    const auto size = header.hd_size;
    if (!size) return {};
    if (header.invalid_spacing(wire, mode_ == Mode::receive)) return {"nonzero DTS-HD padding"};
    unpack(header, wire, 12, 12 + size);
    if (wire.size() < header.period_bytes) {
        if (prefix_required_ && au_.size() >= prefix_required_) {
            // Use the AU parser for the optional Core and its DWORD
            // alignment. Only a complete carrier period commits history.
            auto declaration = hd_.declaration_;
            dts::HdWrapper wrapper{size};
            const auto prefix = dts::inspect_hd_transport(au_, au_.size() == size, declaration, &wrapper);
            if (!prefix.error.empty()) return {prefix.error};
            if (prefix.required_bytes > size) return {"DTS-HD frame exceeds wrapper length"};
            if (const auto& core = wrapper.core; core.frame_bytes) {
                if (const auto error = detail::dts_hd_core_clock(core); !error.empty()) return {error};
                const auto period = header.period_bytes / 4;
                if (period != detail::dts_hd_period(core.samples, 2) &&
                    period != detail::dts_hd_period(core.samples, 8))
                    return {"DTS-HD period disagrees with payload"};
            }
            prefix_required_ = prefix.required_bytes;
            if (const auto& exss = wrapper.exss; exss.frame_bytes) {
                if (exss.bytes.size() < exss.header_bytes) {
                    prefix_required_ = size - exss.frame_bytes + exss.header_bytes;
                    return {};
                }
                const auto directory = dts::parse_exss_directory(exss, declaration.declared ? &declaration : nullptr);
                if (!directory.error.empty()) return {directory.error};
                return {check_hd_interval(directory.frame, exss.bytes, wrapper.core, header.period_bytes / 4, resync)};
            }
            if (prefix.has_hd()) {
                const auto data = Bytes(au_).subspan(prefix.exss_offset);
                return {check_hd_interval(prefix.hd, data, prefix.core, header.period_bytes / 4, resync)};
            }
        }
        return {};
    }
    if (!carrier_rate) {
        DtsHdDeclaration declaration{};
        dts::HdWrapper wrapper{size};
        const auto first = dts::inspect_hd_transport(au_, true, declaration, &wrapper);
        if (first.status != DtsProbeStatus::frame_ready) return {first.error};
        // The separate Core clock alone cannot initialize an inherited ExSS.
        if (resync && !first.hd.static_fields) return {"missing initial DTS-HD declaration"};
        const auto ticks = first.has_core() ? first.core.samples : first.hd.duration_samples;
        if (initial_hd_channels(header.period_bytes / 4, ticks) == 2)
            hd_ = DtsHdBurstPacker(DtsHdBurstPacker::Carrier::two_channel);
    }
    // Reuse the sender's ExSS and LBR history, including continuation AUs.
    DtsAccessUnitResult parsed;
    const auto packed = hd_.push_inspected(au_, parsed);
    if (!packed.error.empty()) return {packed.error};
    const auto& burst = packed.burst;
    if (word(wire, 4) != burst.pc) return {"DTS-HD period disagrees with payload"};
    if (carrier_rate && carrier_rate != burst.carrier_rate_hz) return {"carrier rate changed"};
    if (burst.carrier_channels == 8 && header.stereo_only) return {"misaligned associated DTS burst"};
    if (mode_ == Mode::receive) {
        if (const auto error = check_xll(parsed, resync); !error.empty()) return {error};
    }
    carrier_rate = burst.carrier_rate_hz;
    channels = burst.carrier_channels;
    frames = burst.carrier_frames;
    source_rate = packed.source_rate_hz;
    return {.new_segment = resync && update_lbr(parsed)};
}

DtsIvReader::Result DtsIvReader::push(DtsIvHeader& header, Bytes wire, bool resync) {
    if ((carrier_rate || pending()) && header.uhd != (delay_factor != 0)) return {"IEC format changed"};
    if (!header.uhd) return read_hd(header, wire, resync);

    // IEC 61937-5 AMD1, Tables 6 and 7. MBControl precedes the
    // compressed bytes in every fragment, including a one-burst AU.
    const auto pd = header.pd;
    if (wire.size() < 10) return {};
    const MbControl control{wire[9]};
    const auto count = control.count();
    const auto factor = control.factor();
    if (!control.valid() || control.index() != next_) return {"invalid DTS-UHD burst index"};
    // Only the first fragment identifies the mapping. The same 01 byte
    // in a subsequent raw fragment can belong to the compressed audio.
    const bool chunked = pending() ? fefe : wire[8] == 1;
    if (!pending()) {
        if (mode_ == Mode::verify_sender && carrier_rate && (count != bursts || factor != delay_factor))
            return {"DTS-UHD multi-burst configuration changed"};
        if (carrier_rate && fefe != chunked) return {"DTS-UHD payload mapping changed"};
    } else if (count != bursts || factor != delay_factor || header.period_bytes != period_bytes_) {
        return {"inconsistent DTS-UHD sequence"};
    } else if (mode_ == Mode::verify_sender && (pd > previous_size_ || pd + 1 < first_size_)) {
        return {"inconsistent DTS-UHD fragments"};
    }
    if (chunked) {
        const auto prefix = fefe_header(wire, pd);
        if (prefix == Prefix::invalid) return {"invalid DTS-UHD FEFE chunk"};
        if (prefix == Prefix::incomplete) return {};
    }
    if (header.invalid_spacing(wire, mode_ == Mode::receive)) return {"nonzero DTS-UHD padding"};
    unpack(header, wire, chunked ? 12 : 1, pd);
    // Either the associated Pa or the FTOC can arrive first. Carry
    // alignment across fragments, but start each AU with its own prefix.
    stereo_only_ = header.stereo_only || (pending() && stereo_only_);
    // Pc and MaxBursts fix the bytes per AU. A complete FTOC fixes
    // its duration, even if most of the audio has yet to arrive.
    unsigned lanes{};
    const auto check_duration = [&](unsigned duration) -> std::string_view {
        const auto words = header.period_bytes / 2 * count;
        if (words == duration * 2) lanes = 2;
        else if (words == duration * 8) lanes = 8;
        else return "DTS-UHD carrier duration mismatch";
        if (lanes == 8 && stereo_only_) return "misaligned associated DTS burst";
        if (carrier_rate && channels != lanes) return "DTS-UHD carrier changed";
        return {};
    };
    if (wire.size() < header.period_bytes || next_ + 1 < count) {
        if (prefix_required_ && au_.size() >= prefix_required_) {
            extent_ = framer_.inspect_extent(au_);
            if (!extent_.error.empty()) return {extent_.error, true};
            prefix_required_ = extent_.required;
        }
        if (extent_.frame_bytes) {
            if (const auto error = check_duration(extent_.ticks * 4); !error.empty()) return {error, true};
        }
        if (const auto error = extent_.check_headers(au_); !error.empty()) return {error, true};
        // Pd fixes this fragment's end before its last byte arrives.
        // Each remaining burst carries at least one compressed byte.
        const auto declared = au_.size() + (pd - header.payload_pos);
        const auto remaining = count - next_ - 1;
        const auto capacity = header.period_bytes - detail::iec61937_overhead - (chunked ? 12 : 1);
        if ((extent_.frame_bytes && declared + remaining > extent_.frame_bytes) ||
            declared + remaining * capacity < std::max(extent_.frame_bytes, prefix_required_))
            return {"DTS-UHD fragment lengths disagree with FTOC", true};
        if (const auto error = framer_.check_pbr_header(extent_, au_); !error.empty()) return {error, true};
        if (const auto error = framer_.check_set_clocks(extent_, au_); !error.empty()) return {error, true};
    }
    if (wire.size() < header.period_bytes) return {};
    if (!pending()) {
        fefe = chunked;
        bursts = count;
        delay_factor = factor;
        period_bytes_ = header.period_bytes;
        first_size_ = pd;
    }
    previous_size_ = pd;
    if (++next_ != bursts) return {};

    // unpack() only appends to this AU. Reuse CRCs checked on its earlier
    // fragments and validate any remaining chunks with the final period.
    const auto frame = framer_.probe(au_, true, &extent_);
    if (!frame.error.empty()) return {frame.error, true};
    if (frame.consumed_bytes != au_.size()) return {"multiple AUs in DTS-UHD sequence", true};
    frames = frame.ticks * 4;
    if (const auto error = check_duration(frames); !error.empty()) return {error, true};
    if (carrier_rate && carrier_rate != frame.clock * 4) return {"DTS-UHD carrier changed", true};
    source_rate = frame.sample_rate;
    carrier_rate = frame.clock * 4;
    channels = lanes;
    next_ = 0;
    return {};
}

std::string_view DtsIvReader::finish() const {
    if (pending()) return "truncated DTS-UHD sequence";
    if (!carrier_rate) return "empty IEC input";
    if (xll_active_ != xll_ready_) return "truncated_dts_xll_initial_delay";
    return delay_factor ? framer_.finish() : std::string_view{};
}

} // namespace ooa::iec
