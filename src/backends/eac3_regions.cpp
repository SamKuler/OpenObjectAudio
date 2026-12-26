// SPDX-License-Identifier: Apache-2.0
#include "native_eac3.hpp"

#include <algorithm>
#include <bit>

namespace ooa::eac3 {
namespace {

// TS 102 366 §§4.3.3, E.1.2.3–4. Slot 0 carries coupling, then the
// full-band channels in bitstream order and the optional LFE channel.
struct Block {
    bool new_coupling{};
    bool coupling{};
    bool new_coupling_range{};
    std::array<unsigned, 7> strategy{};
};

struct ChannelAllocation {
    int snr{};
    unsigned fast_gain{4};
    std::array<DeltaSegment, 8> delta{};
    unsigned segments{};
};

struct BandGrouping {
    std::array<bool, 18> join;

    // The first subband starts a band implicitly. Later blocks only replace
    // the transmitted part of the grouping, even after a gap in tool use.
    void group(Bits& bits, unsigned begin, unsigned end, bool enhanced, auto& layout) noexcept {
        const bool update = !enhanced || bits.read();
        layout.count = 1;
        layout.widths[0] = 12;
        for (unsigned i = begin + 1; i < end; ++i) {
            if (update) join[i] = bits.read();
            if (join[i]) layout.widths[layout.count - 1] += 12;
            else layout.widths[layout.count++] = 12;
        }
    }
};

// §6.1.3. Grouped exponents are base-5 triples. For coupling the initial
// value is a reference, so the first difference applies to the first bin.
bool exponents(Bits& bits, BlockChannel& channel, unsigned strategy) noexcept {
    int value = static_cast<int>(bits.read(4));
    unsigned bin = channel.begin;
    if (bin) value *= 2;
    else channel.exponents[bin++] = static_cast<std::uint8_t>(value);
    const unsigned repeat = 1u << (strategy - 1);
    while (bin < channel.end) {
        const unsigned code = bits.read(7);
        if (code >= 125) return false;
        for (unsigned divisor : {25u, 5u, 1u}) {
            value += static_cast<int>(code / divisor % 5) - 2;
            if (value < 0 || value > 24) return false;
            const unsigned n = std::min(repeat, channel.end - bin);
            std::fill_n(channel.exponents.begin() + bin, n, static_cast<std::uint8_t>(value));
            bin += n;
        }
    }
    return bits.ok();
}

class AudioSyntax {
public:
    AudioSyntax(BitReader input, const Header& header, Regions& output) noexcept
        : bits(input), h(header), result(output), blocks(static_cast<unsigned>(h.num_blocks)),
          fbw(static_cast<unsigned>(fullband_channels(h.acmod))), channels(fbw + h.lfeon) {
        audio.fbw = fbw;
        audio.channels = channels;
        allocation.fscod = static_cast<unsigned>(h.fscod);
        allocation.sr_shift = static_cast<unsigned>(h.sr_shift);
        if (h.lfeon) channel[channels].end = 7;
    }

    ParseStatus audio_frame(std::size_t words) noexcept;
    ParseStatus block_header(unsigned index) noexcept;

    Bits bits;
    AudioBlock audio{};

private:
    const Header& h;
    Regions& result;
    const unsigned blocks, fbw, channels;
    std::array<Block, 6> plan{};
    std::array<BlockChannel, 7>& channel{audio.channel};
    std::array<ChannelAllocation, 7> parameters{};
    AllocationParameters allocation{};
    // Default joining patterns from Tables E.1.10 and E.1.12.
    BandGrouping spx_groups{{0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}};
    BandGrouping cpl_groups{{0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 1, 0, 1, 1, 1, 1, 1}};
    // Table E.1.13. Subbands 0..8 always start separate bands.
    std::array<bool, 22> ecpl_join{0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1, 1, 1};
    std::array<unsigned, 6> coordinate_bands{};

    // AC-3 transmits these flags in each block. E-AC-3 enables them per frame.
    unsigned snr_strategy{};
    bool block_switch{true}, dither{true}, bit_alloc{true}, fast_gain{};
    bool delta_alloc{true}, skip_fields{true};

    bool spectral_extension(bool first) noexcept;
    ParseStatus coupling(Block& block, bool was_coupled, bool first) noexcept;
    bool enhanced_bands() noexcept;
    ParseStatus enhanced_coordinates(const std::array<bool, 6>& previous) noexcept;
    bool bandwidth(Block& block, bool first) noexcept;
    bool allocation_data(unsigned start, bool first, bool was_coupled) noexcept;
    ParseStatus allocate_mantissas(bool first, bool coupled) noexcept;
};

ParseStatus AudioSyntax::audio_frame(std::size_t words) noexcept {
    if (h.sr_shift) return ParseStatus::unsupported;
    const bool per_block = blocks != 6 || bits.read();
    const bool enable_aht = blocks == 6 && bits.read();
    snr_strategy = bits.read(2);
    if (snr_strategy == 3) return ParseStatus::invalid;
    const bool transient = bits.read();
    block_switch = bits.read();
    dither = bits.read();
    bit_alloc = bits.read();
    fast_gain = bits.read();
    delta_alloc = bits.read();
    skip_fields = bits.read();
    const bool attenuation = bits.read();

    int coupled_blocks = 0;
    if (h.acmod > 1) {
        for (unsigned i = 0; i < blocks; ++i) {
            auto& b = plan[i];
            b.new_coupling = !i || bits.read();
            b.coupling = b.new_coupling ? bits.read() : plan[i - 1].coupling;
            coupled_blocks += b.coupling;
        }
    }
    if (per_block) {
        for (unsigned i = 0; i < blocks; ++i)
            for (unsigned ch = !plan[i].coupling; ch <= fbw; ++ch)
                plan[i].strategy[ch] = bits.read(2);
    } else {
        // Table E.1.9 encodes five exponent refresh flags for blocks 1..5.
        // Runs of 1, 2–3 and 4–6 blocks select D45, D25 and D15 respectively.
        for (unsigned ch = !coupled_blocks; ch <= fbw; ++ch) {
            unsigned flags = bits.read(5);
            unsigned run = 0;
            for (unsigned i = 6; i-- > 0; flags >>= 1) {
                ++run;
                if (!i || (flags & 1)) {
                    plan[i].strategy[ch] = run == 1 ? 3 : run < 4 ? 2 : 1;
                    run = 0;
                }
            }
        }
    }
    if (h.lfeon)
        for (unsigned i = 0; i < blocks; ++i)
            plan[i].strategy[channels] = bits.read();
    if (h.stream_type == Eac3StreamType::independent && (blocks == 6 || bits.read()))
        bits.skip(5 * fbw);
    if (enable_aht) {
        for (unsigned ch = coupled_blocks != 6; ch <= channels; ++ch) {
            bool single_region = true;
            for (unsigned i = 1; i < 6; ++i)
                if (plan[i].strategy[ch] || (!ch && plan[i].new_coupling)) single_region = false;
            channel[ch].aht = single_region && bits.read();
        }
    }
    if (!snr_strategy) {
        const int snr = (static_cast<int>(bits.read(10)) - 15 * 16) * 4;
        for (auto& p : parameters) p.snr = snr;
    }
    if (transient)
        for (unsigned ch = 1; ch <= fbw; ++ch)
            if (bits.read()) result.transient[ch] = TransientInfo{bits.read(10), bits.read(8)};
    if (attenuation)
        for (unsigned ch = 1; ch <= fbw; ++ch)
            if (bits.read()) audio.spx.channel[ch].attenuation = bits.read(5);
    if (blocks > 1 && bits.read()) {
        const auto length = (blocks - 1) * (4 + static_cast<unsigned>(std::bit_width(words - 1)));
        bits.skip(length);
    }
    return bits.ok() ? ParseStatus::ok : ParseStatus::invalid;
}

bool AudioSyntax::spectral_extension(bool first) noexcept {
    auto& spx = audio.spx;
    const auto previous = spx.active;
    if (first || bits.read()) {
        if (!bits.read()) {
            spx.active.fill(false);
            spx.count = spx.start_bin = 0;
            return bits.ok();
        }
        for (unsigned ch = 1; ch <= fbw; ++ch)
            spx.active[ch] = h.acmod == 1 || bits.read();
        const auto copy = bits.read(2);
        const auto lo = bits.read(3);
        const auto hi = bits.read(3);
        const auto begin = lo < 6 ? lo + 2 : lo * 2 - 3;
        const auto end = hi < 3 ? hi + 5 : hi * 2 + 3;
        if (copy >= begin || begin >= end) return false;
        spx.copy_bin = 25 + 12 * copy;
        spx.start_bin = 25 + 12 * begin;
        spx.end_bin = 25 + 12 * end;
        spx_groups.group(bits, begin, end, true, spx);
    }
    for (unsigned ch = 1; ch <= fbw; ++ch) {
        if (!spx.active[ch]) continue;
        auto& coords = spx.channel[ch].coords;
        if (previous[ch] && !bits.read()) {
            if (!coords[spx.count - 1].end_bin) return false;
            continue;
        }
        if (!previous[ch]) coords.fill({});
        const auto blend = bits.read(5);
        const auto master = bits.read(2);
        unsigned bin = spx.start_bin;
        for (unsigned i = 0; i < spx.count; ++i) {
            coords[i] = {master, bits.read(4), bits.read(2), blend, bin + spx.widths[i] / 2, spx.end_bin};
            bin += spx.widths[i];
        }
    }
    return bits.ok();
}

// TS 102 366 V1.4.1 §§E.1.3.3.16–19, E.2.5.2. The first four
// subbands each span six bins, and every later subband spans twelve.
bool AudioSyntax::enhanced_bands() noexcept {
    const auto code = bits.read(4);
    const auto begin = code < 3 ? 2 * code : code < 13 ? code + 2 : 2 * code - 10;
    const auto spx = audio.spx.start_bin;
    const auto end = spx ? (spx - 37) / 12 + 4 : bits.read(4) + 7;
    if (!bits.ok() || begin >= end) return false;
    if (bits.read())
        for (auto i = std::max(9u, begin + 1); i < end; ++i)
            ecpl_join[i] = bits.read();

    auto& cpl = audio.cpl;
    cpl.count = 0;
    for (auto i = begin; i < end; ++i) {
        if (i == begin || !ecpl_join[i]) cpl.widths[cpl.count++] = 0;
        cpl.widths[cpl.count - 1] += i < 4 ? 6 : 12;
    }
    const auto edge = [](unsigned index) {
        return index < 4 ? 13 + 6 * index : 37 + 12 * (index - 4);
    };
    channel[0].begin = edge(begin);
    channel[0].end = edge(end);
    return bits.ok();
}

// §E.1.2.4. The 2017 amplitude profile accepts zero reserved payloads.
// Other revisions use those positions for additional spatial controls.
ParseStatus AudioSyntax::enhanced_coordinates(const std::array<bool, 6>& previous) noexcept {
    auto& cpl = audio.cpl;
    bool reserved = bits.read();
    bool first = true;
    for (unsigned ch = 1; ch <= fbw; ++ch) {
        if (!cpl.active[ch]) continue;
        const bool update = !previous[ch] || bits.read();
        const bool extra = !first && (!previous[ch] || bits.read());
        if (!previous[ch]) coordinate_bands[ch] = 0;
        if (update) {
            for (unsigned i = 0; i < cpl.count; ++i)
                cpl.coords[ch][i].ecplamp = bits.read(5);
            coordinate_bands[ch] = std::max(coordinate_bands[ch], cpl.count);
        } else if (cpl.count > coordinate_bands[ch]) {
            return ParseStatus::invalid;
        }
        if (extra)
            for (unsigned i = 1; i < cpl.count; ++i)
                if (bits.read(9)) reserved = true;
        if (!first && bits.read()) reserved = true;
        first = false;
    }
    if (!bits.ok()) return ParseStatus::invalid;
    return reserved ? ParseStatus::unsupported : ParseStatus::ok;
}

ParseStatus AudioSyntax::coupling(Block& block, bool was_coupled, bool first) noexcept {
    auto& cpl = audio.cpl;
    const auto& spx = audio.spx;
    if (!h.is_eac3) {
        block.new_coupling = bits.read();
        if (first && !block.new_coupling) return ParseStatus::invalid;
        block.coupling = block.new_coupling ? bits.read() : was_coupled;
    }
    if (!block.coupling) {
        cpl.active.fill(false);
        cpl.enhanced = false;
        cpl.count = 0;
        return ParseStatus::ok;
    }

    const auto previous = cpl.active;
    if (block.new_coupling) {
        if (h.acmod < 2) return ParseStatus::invalid;
        const bool enhanced = h.is_eac3 && bits.read();
        if (cpl.enhanced != enhanced) coordinate_bands.fill(0);
        cpl.enhanced = enhanced;
        unsigned participants = 0;
        for (unsigned ch = 1; ch <= fbw; ++ch) {
            cpl.active[ch] = (h.is_eac3 && h.acmod == 2) || bits.read();
            participants += cpl.active[ch];
        }
        if (participants < 2) return ParseStatus::invalid;
        auto& shared = channel[0];
        const auto old_begin = shared.begin, old_end = shared.end;
        if (enhanced) {
            if (!enhanced_bands()) return ParseStatus::invalid;
        } else {
            cpl.phase_enabled = h.acmod == 2 && bits.read();
            const auto begin = bits.read(4);
            const auto end = spx.start_bin ? (spx.start_bin - 37) / 12 : bits.read(4) + 3;
            if (begin >= end) return ParseStatus::invalid;
            cpl_groups.group(bits, begin, end, h.is_eac3, cpl);
            shared.begin = 37 + begin * 12;
            shared.end = 37 + end * 12;
        }
        block.new_coupling_range = !was_coupled || old_begin != shared.begin || old_end != shared.end;
    } else if (spx.start_bin && channel[0].end != spx.start_bin) {
        return ParseStatus::invalid; // §E.2.6.1: adjacent coupling and SPX ranges.
    }
    if (cpl.enhanced) return enhanced_coordinates(previous);
    bool updated = false;
    for (unsigned ch = 1; ch <= fbw; ++ch) {
        if (!cpl.active[ch]) continue;
        if ((h.is_eac3 && !previous[ch]) || bits.read()) {
            if (!previous[ch]) coordinate_bands[ch] = 0;
            coordinate_bands[ch] = std::max(coordinate_bands[ch], cpl.count);
            const auto master = bits.read(2);
            for (unsigned i = 0; i < cpl.count; ++i)
                cpl.coords[ch][i] = {master, bits.read(4), bits.read(4)};
            updated = true;
        } else if (!previous[ch] || cpl.count > coordinate_bands[ch]) {
            return ParseStatus::invalid;
        }
    }
    // §6.4.3. A coordinate update replaces only the signs of the
    // current bands. Reused signs resume when phase flags are re-enabled.
    if (h.acmod == 2 && updated)
        for (unsigned i = 0; i < cpl.count; ++i)
            cpl.phase[i] = cpl.phase_enabled && bits.read();
    return bits.ok() ? ParseStatus::ok : ParseStatus::invalid;
}

bool AudioSyntax::bandwidth(Block& block, bool first) noexcept {
    const auto& cpl = audio.cpl;
    const auto& spx = audio.spx;
    if (h.acmod == 2) {
        if ((h.is_eac3 && first) || bits.read()) {
            // §§6.5, E.2.3.2. Only bands below the coded upper edge have flags.
            const unsigned edge = block.coupling ? channel[0].begin : spx.start_bin;
            constexpr unsigned lower[]{13, 25, 37, 61};
            for (unsigned i = 0; i < audio.rematrix.size(); ++i)
                audio.rematrix[i] = (!edge || lower[i] < edge) && bits.read();
        } else if (first) return false;
    }
    const unsigned start = !block.coupling;
    if (!h.is_eac3)
        for (unsigned ch = start; ch <= channels; ++ch)
            block.strategy[ch] = bits.read(ch > fbw ? 1 : 2);

    for (unsigned ch = 1; ch <= fbw; ++ch) {
        const unsigned edge = cpl.active[ch] ? channel[0].begin : spx.active[ch] ? spx.start_bin : 0;
        if (!block.strategy[ch]) {
            if (edge && channel[ch].end != edge) return false;
        } else if (edge) {
            channel[ch].end = edge;
        } else {
            const auto code = bits.read(6);
            if (code > 60) return false;
            channel[ch].end = 73 + code * 3;
        }
    }
    for (unsigned ch = start; ch <= channels; ++ch) {
        if (!block.strategy[ch]) {
            if (first || (!ch && block.new_coupling_range)) return false;
            continue;
        }
        if (!exponents(bits, channel[ch], block.strategy[ch])) return false;
        if (ch && ch <= fbw) bits.skip(2); // gainrng
    }
    return bits.ok();
}

bool AudioSyntax::allocation_data(unsigned start, bool first, bool was_coupled) noexcept {
    if (bit_alloc) {
        if (bits.read()) {
            allocation.sdcycod = bits.read(2);
            allocation.fdcycod = bits.read(2);
            allocation.sgaincod = bits.read(2);
            allocation.dbpbcod = bits.read(2);
            allocation.floorcod = bits.read(3);
        } else if (first) return false;
    }
    if (!h.is_eac3) {
        if (bits.read()) {
            const int base = (static_cast<int>(bits.read(6)) - 15) * 64;
            for (unsigned ch = start; ch <= channels; ++ch) {
                parameters[ch].snr = base + 4 * static_cast<int>(bits.read(4));
                parameters[ch].fast_gain = bits.read(3);
            }
        } else if (first) return false;
    } else {
        // §E.1.2.4. The first SNR update is implicit. Strategy 1 shares
        // the fine code, while strategy 2 transmits one per active channel.
        if (snr_strategy && (first || bits.read())) {
            const int base = (static_cast<int>(bits.read(6)) - 15) * 64;
            if (snr_strategy == 1) {
                const int value = base + 4 * static_cast<int>(bits.read(4));
                for (auto& p : parameters) p.snr = value;
            } else {
                for (unsigned ch = start; ch <= channels; ++ch)
                    parameters[ch].snr = base + 4 * static_cast<int>(bits.read(4));
            }
        } else if (snr_strategy == 2 && !start && !was_coupled) {
            return false;
        }
        if (fast_gain) {
            // §E.1.2.4 resets omitted gains to code 4, including after
            // an explicit non-default value in the preceding block.
            const bool update = bits.read();
            for (unsigned ch = start; ch <= channels; ++ch)
                parameters[ch].fast_gain = update ? bits.read(3) : 4;
        }
        if (h.stream_type == Eac3StreamType::independent && bits.read()) bits.skip(10);
    }
    if (!start) {
        if ((h.is_eac3 && !was_coupled) || bits.read()) {
            allocation.cplfleak = bits.read(3);
            allocation.cplsleak = bits.read(3);
        } else if (!was_coupled) return false;
    }
    if (delta_alloc && bits.read()) {
        std::array<unsigned, 6> mode{};
        for (unsigned ch = start; ch <= fbw; ++ch) {
            mode[ch] = bits.read(2);
            if (mode[ch] == 3) return false;
            // §§4.4.3.48–49 forbid reuse without a preceding channel.
            if (!mode[ch] && (first || (!ch && !was_coupled))) return false;
        }
        for (unsigned ch = start; ch <= fbw; ++ch) {
            auto& c = parameters[ch];
            if (mode[ch] == 2) c.segments = 0;
            if (mode[ch] != 1) continue;
            c.segments = bits.read(3) + 1;
            for (unsigned i = 0; i < c.segments; ++i)
                c.delta[i] = {bits.read(5), bits.read(4), bits.read(3)};
        }
    }
    return bits.ok();
}

ParseStatus AudioSyntax::allocate_mantissas(bool first, bool coupled) noexcept {
    // §6.2.2.1 applies the all-zero shortcut to the whole block.
    allocation.zero_snr = true;
    for (unsigned ch = !coupled; ch <= channels; ++ch)
        if (parameters[ch].snr != -960) allocation.zero_snr = false;
    for (unsigned ch = !coupled; ch <= channels; ++ch) {
        auto& c = channel[ch];
        if (c.aht && !first) continue;
        const auto& p = parameters[ch];
        if (!allocate_bits(allocation, c.exponents, c.begin, c.end, p.snr, p.fast_gain,
                           c.aht, {p.delta.data(), p.segments}, c.bap))
            return ParseStatus::invalid;
    }
    return ParseStatus::ok;
}

ParseStatus AudioSyntax::block_header(unsigned i) noexcept {
    const bool first = i == 0;
    const bool was_coupled = !first && plan[i - 1].coupling;
    auto& block = plan[i];
    audio.index = i;
    for (unsigned ch = 1; ch <= fbw; ++ch) channel[ch].short_block = block_switch && bits.read();
    for (unsigned ch = 1; ch <= fbw; ++ch) channel[ch].dither = !dither || bits.read();
    for (unsigned p = 0; p < (h.acmod ? 1u : 2u); ++p)
        if (bits.read()) result.dynrng[i][p] = static_cast<std::uint8_t>(bits.read(8));
    if (h.is_eac3 && !spectral_extension(first)) return ParseStatus::invalid;
    auto status = coupling(block, was_coupled, first);
    if (status != ParseStatus::ok) return status;
    if (!bandwidth(block, first) || !allocation_data(!block.coupling, first, was_coupled))
        return ParseStatus::invalid;
    if (skip_fields && bits.read()) {
        const unsigned length = bits.read(9) * 8;
        if (length) result.fields[result.count++] = {static_cast<int>(i), bits.position(), length};
        bits.skip(length);
    }
    if (!bits.ok()) return ParseStatus::invalid;
    return allocate_mantissas(first, block.coupling);
}

} // namespace

ParseStatus NativePcm::read(std::span<const std::uint8_t> normalized, const Header& header,
                            Regions& out, bool consistent_noise) noexcept {
    // §§4.3.4–5, E.1.2.5–6. The final 18 bits always carry auxdatae,
    // crcrsv and crc2. A declared 14-bit length excludes any leading stuffing.
    const auto size = normalized.size();
    const unsigned footer = (unsigned{normalized[size - 4]} << 8) | normalized[size - 3];
    const bool auxiliary = footer & 2;
    const unsigned length = auxiliary ? footer >> 2 : 0;
    const std::size_t limit = size * 8 - (auxiliary ? 32 : 18);
    if (length > limit) return ParseStatus::invalid;
    const auto start = limit - length;
    BitReader reader(normalized);
    if (!reader.limit(start) || !reader.skip(header.bsi_end)) return ParseStatus::invalid;
    Regions result;
    AudioSyntax syntax(reader, header, result);
    if (header.is_eac3) {
        const auto status = syntax.audio_frame(size / 2);
        if (status != ParseStatus::ok) return status;
    }
    if (consistent_noise) noise_.seed(normalized);
    for (int i = 0; i < header.num_blocks; ++i) {
        auto status = syntax.block_header(static_cast<unsigned>(i));
        if (status != ParseStatus::ok) return status;
        status = decode(syntax.bits, syntax.audio);
        if (!syntax.bits.ok()) return ParseStatus::invalid;
        if (status != ParseStatus::ok) return status;
    }
    result.audio_end = syntax.bits.position();
    if (length) result.fields[result.count++] = {-1, start, length};
    out = result;
    return ParseStatus::ok;
}

} // namespace ooa::eac3
