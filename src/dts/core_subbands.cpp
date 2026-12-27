// SPDX-License-Identifier: Apache-2.0
#include "core_subbands.hpp"
#include "core_huffman.hpp"
#include "crc.hpp"
#include "speaker_masks.hpp"
#ifdef OOA_HAVE_DTS_HRA
#include "core_xbr.hpp"
#endif

#include <ooa/bit_reader.hpp>
#include <ooa_dts_tables.hpp>
#ifdef OOA_HAVE_DTS_VQ
#include <ooa_dts_vq.hpp>
#endif

#include <algorithm>
#include <bit>
#include <numeric>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using core::clip;
using core::Codebook;
using core::Fields;
using core::widths;

// TS 102 114 Tables 5-11/12. FSIZE includes the extension. Only look
// beyond the last primary DSYNC: sample bits can mimic an entire header.
std::span<const std::uint8_t> extension(const DtsFrame& frame, std::span<const std::uint8_t> bytes,
                                        std::size_t primary_end) {
    unsigned sync;
    switch (frame.extension_id) {
    case 0: sync = 0x5a5a5a5a; break; // XCH
    case 2: sync = 0x1d95f262; break; // X96
    case 6: sync = 0x47004a03; break; // XXCH
    default: throw "unsupported_dts_core_extension"sv;
    }
    // In 14-bit transport a 32-bit sync must also start on a 28-bit
    // boundary. Both alignments are satisfied every 28 unpacked bytes.
    const bool packed = frame.packing == DtsPacking::be14 || frame.packing == DtsPacking::le14;
    const unsigned alignment = packed ? 28 : 4;
    const auto start = (primary_end + alignment - 1) / alignment * alignment;
    for (std::size_t pos = start; pos + 6 <= bytes.size(); pos += alignment) {
        const auto tail = bytes.subspan(pos);
        const auto word = (unsigned{tail[0]} << 24) | (unsigned{tail[1]} << 16) |
                          (unsigned{tail[2]} << 8) | tail[3];
        if (word != sync) continue;
        const unsigned fields = (unsigned{tail[4]} << 8) | tail[5];
        if (frame.extension_id == 0) {
            // §6.4.2 also permits the legacy distance without the +1.
            const unsigned size = fields >> 6;
            if (size >= 95 && (tail.size() == size + 1 || tail.size() == size)) return tail;
        } else if (frame.extension_id == 2) {
            const unsigned size = (fields >> 4) + 1; // §6.2.4.2
            if (size >= 96 && tail.size() == size) return tail;
        } else {
            // Table 6-21. XXCH identifies its start by a protected
            // header rather than a distance to the end of the frame.
            const unsigned size = (fields >> 10) + 1;
            if (size >= 10 && size < tail.size() && valid_crc(tail.subspan(4, size - 4))) return tail;
        }
    }
    throw "invalid_dts_core_extension_boundary"sv;
}

// TS 102 114 §§5.7–5.8.3. AUXF controls the older auxiliary bytes.
// A Rev2 chunk can follow even without them. Its CRC covers the size
// field through the last padding byte, excluding the aligned sync.
void read_rev2_aux(CoreBands& output, std::span<const std::uint8_t> bytes,
                   std::size_t primary_bits, unsigned groups) {
    if (bytes[9] & 4) primary_bits += 32; // TIMEF
    std::uint64_t aux{};
    if (bytes[9] & 2) {
        BitReader reader(bytes);
        if (!reader.skip(primary_bits) || !reader.read(6, aux)) return;
        primary_bits = reader.position();
    }
    auto start = aux ? (primary_bits + 31) / 32 * 4 + aux : (primary_bits + 7) / 8;
    if ((bytes[4] & 2) && (bytes[9] & 8)) start += 2; // OCRC
    constexpr std::uint8_t sync[]{0x70, 0x04, 0xc0, 0x70};
    for (auto pos = (start + 3) / 4 * 4; pos + 7 <= bytes.size(); pos += 4) {
        if (!std::ranges::equal(bytes.subspan(pos, 4), sync)) continue;
        const auto tail = bytes.subspan(pos + 4);
        const unsigned size = (tail[0] >> 1) + 1;
        if (size < 3 || size > tail.size() || !valid_crc(tail.first(size))) continue;
        const auto data = tail.first(size - 2);
        unsigned index = 1;
        if (data[0] & 1) {
            if (data.size() < 2 || data[1] < 40 || data[1] > 240) return;
            output.es_downmix_index = data[index++];
        }
        if (size <= 4) return;
        // Broadcast, DRC, dialnorm, four version bits and a zero align bit.
        const unsigned flags = data[index++];
        if ((flags & 0xc0) != 0xc0) return;
        const auto revision = (flags >> 1) & 15u;
        if (!revision || (flags & 1)) return;
        if (revision > 1) {
            output.drc = {.revision = revision};
            return;
        }
        if (index + groups + ((flags >> 5) & 1) > data.size()) return;
        output.drc = {.count = groups, .revision = 1};
        std::copy_n(data.begin() + index, groups, output.drc.codes.begin());
        return;
    }
}

constexpr unsigned levels[]{0, 3, 5, 7, 9, 13, 17, 25, 33, 65, 129};

struct Band {
    unsigned allocation{}, transition{};
    int scale[2]{};
#ifdef OOA_HAVE_DTS_VQ
    const std::int16_t* predictor{};
#endif
};

struct Channel {
    unsigned count{}, vq_start{}, transient_book{}, scale_book{}, allocation_book{}, joint_book{};
    core::JointSource source{};
    std::array<Codebook, 11> books{};
    std::array<Band, 32> data{};
    std::array<int, 32> joint{};

    std::span<Band> scalar_bands() { return std::span(data).first(vq_start); }
};

// Tables 5-21 and 6-18. XCh carries a separate header for Cs, while
// JOINX still numbers its source in the preceding Core channels.
// For XXCH the local fields start at zero in each set. The preceding
// source's one-based number is the offset into the transmitted planes.
void read_channels(Fields& bits, std::span<Channel> all, unsigned first,
                   core::JointSource previous = {},
                   core::JointCoding coding = core::JointCoding::automatic) {
    auto channels = all.subspan(first);
    for (auto& ch : channels) {
        ch.count = bits.read(5) + 2;
        if (ch.count > 32) throw "invalid_dts_core_subbands"sv;
    }
    for (auto& ch : channels) {
        ch.vq_start = bits.read(5) + 1;
        if (ch.vq_start > ch.count) throw "invalid_dts_core_vq_start"sv;
#ifndef OOA_HAVE_DTS_VQ
        if (ch.vq_start < ch.count) throw "unsupported_dts_core_high_frequency_vq"sv;
#endif
    }
    for (unsigned i = 0; i < channels.size(); ++i) {
        auto& ch = channels[i];
        const auto code = bits.read(3);
        if (!code) continue;
        if (previous.channel) {
            ch.source = core::set_source(coding, code, ch.count, previous, [&](unsigned id) {
                return id <= i ? core::JointSource{previous.channel + id, channels[id - 1].count} : core::JointSource{};
            });
        } else if (code <= first + i) {
            ch.source = {code, all[code - 1].count};
        }
        if (ch.source.end <= ch.count)
            throw "invalid_dts_core_joint_source"sv;
    }
    for (auto& ch : channels) ch.transient_book = bits.read(2);
    for (auto& ch : channels) ch.scale_book = bits.book();
    for (auto& ch : channels) ch.allocation_book = bits.book();
    for (unsigned a = 1; a <= 10; ++a)
        for (auto& ch : channels)
            ch.books[a].selector = bits.read(widths[a]);
    constexpr int adjustment[]{16, 18, 20, 23};
    for (unsigned a = 1; a <= 10; ++a) {
        for (auto& ch : channels) {
            auto& book = ch.books[a];
            if (book.selector < (1U << widths[a]) - 1)
                book.adjustment = adjustment[bits.read(2)];
        }
    }
}

void read_side_info(Fields& bits, std::span<Channel> channels, unsigned groups) {
#ifdef OOA_HAVE_DTS_VQ
    // Table 5-28. All PMODE fields precede the first predictor index.
    std::array<unsigned, 8> modes{};
    for (unsigned i = 0; i < channels.size(); ++i) modes[i] = bits.read(channels[i].count);
    for (unsigned i = 0; i < channels.size(); ++i) {
        auto& ch = channels[i];
        for (unsigned n = 0; n < ch.count; ++n) {
            const auto predicted = modes[i] & (1U << (ch.count - 1 - n));
            ch.data[n].predictor = predicted ? tables::adpcm[bits.read(12)] : nullptr;
        }
    }
#else
    for (const auto& ch : channels)
        if (bits.read(ch.count)) throw "unsupported_dts_core_adpcm"sv;
#endif
    for (auto& ch : channels) {
        const auto book = ch.allocation_book;
        for (auto& band : ch.scalar_bands()) {
            band.allocation = book < 5 ? static_cast<unsigned>(core::huffman(bits, 12, book))
                                       : bits.read(book - 1);
            if (band.allocation > 26) throw "invalid_dts_core_allocation"sv;
        }
    }
    for (auto& ch : channels) {
        for (auto& band : ch.scalar_bands()) {
            band.transition = groups > 1 && band.allocation
                ? static_cast<unsigned>(core::huffman(bits, 4, ch.transient_book)) : 0;
            if (band.transition >= groups) throw "invalid_dts_core_transition"sv;
        }
    }
    for (auto& ch : channels) {
        const std::span<const int> scales = ch.scale_book == 6
            ? std::span<const int>(tables::scale7) : std::span<const int>(tables::scale6);
        int index{};
        for (unsigned n = 0; n < ch.count; ++n) {
            auto& band = ch.data[n];
            if (n < ch.vq_start && !band.allocation) continue;
            for (unsigned i = 0; i < (band.transition ? 2U : 1U); ++i) {
                index = scale_code(bits, ch.scale_book, index);
                if (static_cast<unsigned>(index) >= scales.size()) throw "invalid_dts_core_scale"sv;
                band.scale[i] = scales[static_cast<unsigned>(index)];
            }
        }
    }
    for (auto& ch : channels)
        if (ch.source.channel) ch.joint_book = bits.book();
    for (auto& ch : channels) {
        if (!ch.source.channel) continue;
        for (unsigned n = ch.count; n < ch.source.end; ++n) {
            const auto index = 64 + scale_code(bits, ch.joint_book, 0);
            if (static_cast<unsigned>(index) >= tables::jointQ17.size())
                throw "invalid_dts_core_joint_scale"sv;
            ch.joint[n] = tables::jointQ17[static_cast<unsigned>(index)];
        }
    }
}

// §5.6. Apply the LFE step 0.035 in Q25, round the scale to Q4,
// then truncate the signed product before interpolation.
void read_lfe(Fields& bits, std::span<std::int32_t> samples) {
    for (auto& sample : samples) sample = bits.linear(8);
    const auto index = bits.read(8);
    if (index >= tables::scale7.size()) throw "invalid_dts_core_lfe_scale"sv;
    const auto gain = (std::int64_t{tables::scale7[index]} * 1174405 + (1 << 20)) >> 21;
    for (auto& sample : samples) sample = clip((sample * gain) >> 4);
}

// Table 5-29 and C.3.2. Each digit in a block code is a mid-tread
// quantizer index. Unused bit patterns leave a nonzero quotient.
std::array<int, 8> samples(Fields& bits, unsigned allocation, Codebook book) {
    std::array<int, 8> values;
    if (book.adjustment) {
        for (auto& value : values)
            value = core::huffman(bits, levels[allocation], book.selector);
    } else if (allocation <= 7) {
        const auto radix = levels[allocation];
        const auto width = static_cast<unsigned>(std::bit_width(radix * radix * radix * radix - 1));
        for (unsigned i = 0; i < 8; i += 4) {
            auto code = bits.read(width);
            for (unsigned j = 0; j < 4; ++j) {
                values[i + j] = static_cast<int>(code % radix) - static_cast<int>(radix / 2);
                code /= radix;
            }
            if (code) throw "invalid_dts_core_block_code"sv;
        }
    } else {
        for (auto& value : values) value = bits.linear(allocation - 3);
    }
    return values;
}

// D.2. Keep 23 significant bits in the Q22 product before dequantizing.
std::array<int, 8> dequantize(std::array<int, 8> values, int scale, int step) {
    auto gain = std::int64_t{scale} * step;
    const int digits = std::bit_width(static_cast<std::uint64_t>(gain));
    const auto drop = std::max(0, digits - 23);
    gain = (gain >> drop) << std::min(drop, 22);
    for (auto& value : values) value = clip((value * gain + (1 << 21)) >> 22);
    return values;
}

void read_group(Fields& bits, const Channel& ch, unsigned group, std::span<CoreBlock> blocks) {
    for (unsigned n = 0; n < ch.vq_start; ++n) {
        const auto& band = ch.data[n];
        const auto a = band.allocation;
        if (!a) continue;
        const auto book = a <= 10 ? ch.books[a] : Codebook{};
        const auto scale = band.scale[band.transition && group >= band.transition];
        const auto values = core::read_scalar(bits, a, book, scale);
        for (unsigned i = 0; i < 8; ++i) blocks[i][n] = values[i];
    }
}

#ifdef OOA_HAVE_DTS_VQ
// Table 5-29 and D.10.2. A single Q4 vector covers all groups in this
// subframe. Short subframes consume only its initial 8, 16 or 24 samples.
void read_vectors(Fields& bits, const Channel& ch, std::span<CoreBlock> blocks) {
    for (unsigned n = ch.vq_start; n < ch.count; ++n) {
        const auto& vector = tables::highFreq[bits.read(10)];
        const auto scale = ch.data[n].scale[0];
        for (unsigned i = 0; i < blocks.size(); ++i)
            blocks[i][n] = clip((scale * vector[i] + 8) >> 4);
    }
}

void predict(const Channel& ch, std::span<CoreBlock> blocks, const std::array<CoreBlock, 4>& history) {
    for (unsigned n = 0; n < ch.count; ++n)
        if (const auto* coefficients = ch.data[n].predictor)
            core::predict_band(blocks, history, n, coefficients);
}
#endif

// C.3.4. The source still contains coded sum/difference at this stage.
void copy_joint(CoreBands& output, std::span<const Channel> channels, unsigned first, unsigned begin, unsigned end) {
    for (unsigned i = 0; i < channels.size(); ++i) {
        const auto& ch = channels[i];
        if (!ch.source.channel) continue;
        const auto src = ch.source.channel - 1;
        for (unsigned block = begin; block < end; ++block) {
            for (unsigned n = ch.count; n < ch.source.end; ++n) {
                const auto value = std::int64_t{output.channels[src][block][n]} * ch.joint[n];
                output.channels[first + i][block][n] = clip((value + (1 << 16)) >> 17);
            }
        }
    }
}

// All three coders consume the same transmission order. Move whole
// vectors to the stable QMF order only after the last correction.
void order_planes(CoreBands& bands) {
#ifdef OOA_HAVE_DTS_HRA
    if (bands.xxch.empty()) return;
    auto dest = bands.plane_indices();
    for (unsigned i = 0; i < bands.channels.size(); ++i) {
        while (dest[i] != i) {
            const auto j = dest[i];
            std::swap(bands.channels[i], bands.channels[j]);
            if (!bands.x96.empty()) std::swap(bands.x96[i], bands.x96[j]);
            std::swap(dest[i], dest[j]);
        }
    }
#else
    (void)bands;
#endif
}

} // namespace

CoreBands::PlaneIndices CoreBands::plane_indices() const noexcept {
    PlaneIndices indices;
    std::iota(indices.begin(), indices.end(), 0u);
#ifdef OOA_HAVE_DTS_HRA
    auto end = indices.begin() + channels.size();
    for (auto it = xxch.rbegin(); it != xxch.rend(); ++it) {
        end -= it->count;
        std::copy_n(it->source.begin(), it->count, end);
    }
#endif
    return indices;
}

// Table 5-28. Only the primary Huffman scale factors accumulate deltas.
// Joint intensity indices use a fresh bias of 64 for every source band.
int core::scale_code(Fields& bits, unsigned book, int previous) {
    return book < 5 ? previous + core::scale_huffman(bits, book)
                    : static_cast<int>(bits.read(book + 1));
}

std::array<int, 8> core::read_scalar(Fields& bits, unsigned allocation, Codebook book, int scale) {
    if (book.adjustment) scale = clip((scale * book.adjustment) >> 4);
    return dequantize(samples(bits, allocation, book), scale, tables::lossyStepQ22[allocation]);
}

#ifdef OOA_HAVE_DTS_HRA
std::array<int, 8> core::read_lossless(Fields& bits, unsigned allocation, int scale) {
    return dequantize(samples(bits, allocation, {}), scale, tables::losslessStepQ22[allocation]);
}
#endif

CoreBands CoreSubbands::decode(const DtsFrame& frame, CoreExtension ext, CoreExtensions external) {
    auto output = decode_frame(frame, ext, external, {}, {});
    order_planes(output);
    return output;
}

std::vector<CoreBands> CoreSubbands::decode_windows(const DtsFrame& frame, unsigned count,
        std::span<const std::span<const std::uint8_t>> xxch) {
    // CoreSpan matched the full frame to the ExSS clock. Normal frames
    // and sync distances are powers of two. The shortest interval is
    // four 32-sample blocks, enough for a complete 128x LFE cycle.
    std::vector<CoreBands> windows(count);
    const auto output = decode_frame(frame, CoreExtension::none, {}, windows, xxch);
    const unsigned width = frame.blocks / count;
    const unsigned lfe_count = width * frame.lfe / 4;
    for (unsigned i = 0; i < count; ++i) {
        auto& window = windows[i];
        window.order = output.order;
        window.perfect = output.perfect;
        window.sum_front = output.sum_front;
        window.sum_surround = output.sum_surround;
        window.es = output.es;
        window.es_downmix_index = output.es_downmix_index;
        window.drc.revision = output.drc.revision;
        if (output.drc.count) {
            // RANGE and Rev2AUX have one code per eight blocks. At a
            // quarter-rate clock two adjacent intervals share that code.
            window.drc.count = std::max(1u, width / 8);
            std::copy_n(output.drc.codes.begin() + i * width / 8, window.drc.count, window.drc.codes.begin());
        }
        window.channels.reserve(output.channels.size());
        for (const auto& channel : output.channels)
            window.channels.emplace_back(channel.begin() + i * width, channel.begin() + (i + 1) * width);
        order_planes(window);
        if (lfe_count)
            window.lfe.assign(output.lfe.begin() + i * lfe_count, output.lfe.begin() + (i + 1) * lfe_count);
    }
    return windows;
}

CoreBands CoreSubbands::decode_frame(const DtsFrame& frame, CoreExtension ext, CoreExtensions external,
        [[maybe_unused]] std::span<CoreBands> windows, std::span<const std::span<const std::uint8_t>> xxch_parts) {
    std::vector<std::uint8_t> bytes(frame.core_bytes);
    if (!unpack_dts_core(frame, bytes)) throw "invalid_dts_core_packing"sv;
    // §5.4.2. The variable part starts after HFLAG. Legacy CRC words
    // occupy space but their values are ignored (Tables 5-1, 5-21, 5-28).
    const bool crc = bytes[4] & 2, dynamic = bytes[9] & 8, sync_each = bytes[10] & 8;
    const unsigned offset_bytes = crc ? 13 : 11;
    Fields bits{BitReader(std::span(bytes).subspan(offset_bytes))};
    CoreBands output;
    output.perfect = bits.read(1);
    bits.read(6); // VERNUM, CHIST
    const auto pcm = bits.read(3);
    if (pcm == 4 || pcm == 7) throw "invalid_dts_core_resolution"sv;
    output.es = (pcm & 1) != 0; // Table 5-17: matrixed surrounds.
    const auto mode = frame.audio_mode;
    auto roles = core_primary_order(mode);
    if (roles.empty()) throw "unsupported_dts_core_arrangement"sv;
    output.sum_front = bits.read(1) || mode == 3;
    output.sum_surround = bits.read(1);
    bits.read(4); // DIALNORM/UNSPEC, before any playback gain.
    if ((output.sum_front && mode < 2) || (output.sum_surround && mode < 8))
        throw "invalid_dts_core_pair"sv;
    const auto subframes = bits.read(4) + 1;
    const auto count = bits.read(3) + 1;
    if (count != roles.size()) throw "invalid_dts_core_channels"sv;
    const bool embedded_xch = frame.extension_present && frame.extension_id == 0;
    const bool xch = ext == CoreExtension::xch ||
                     (ext == CoreExtension::x96 && !external.x96.empty() && embedded_xch);
    if (xch) {
        if (!embedded_xch || mode != 9) throw "unsupported_dts_xch_carrier"sv;
        roles = es_order;
    }
    std::ranges::copy(roles, output.order.begin());
    auto planes = static_cast<unsigned>(roles.size());
    const bool embedded_xxch = ext == CoreExtension::xxch ||
        (ext == CoreExtension::x96 && !external.x96.empty() && frame.extension_present && frame.extension_id == 6);
#ifdef OOA_HAVE_DTS_HRA
    const bool xxch = embedded_xxch || !external.xxch.empty() || !xxch_parts.empty();
    if (xxch) {
        if (mode == 1 ||
            (embedded_xxch ? !frame.extension_present || frame.extension_id != 6 || !external.xxch.empty()
                           : frame.extension_present))
            throw "unsupported_dts_xxch_carrier"sv;
    }
    // XBR follows the full-band channels inside the Core substream.
    std::array<XbrLink, 8> links{};
#else
    if (embedded_xxch || !external.xxch.empty() || !external.xbr.empty() || !xxch_parts.empty())
        throw "unsupported_dts_hra"sv;
#endif
#ifdef OOA_HAVE_DTS_VQ
    if (!(bytes[10] & 1)) history_.clear(); // HFLAG governs inter-frame ADPCM history.
    // The XXCH channel count arrives after the primary data. Preserve
    // all its predictor slots until the extension header can be read.
    if (history_.size() < planes) history_.resize(planes);
#endif
    output.channels.resize(planes);
    // Tables 5-28/29 still store a complete group for a partial tail.
    // PSC counts the samples that contribute to synthesis in that group.
    const unsigned coded_blocks = (frame.blocks + 7) & ~7u;
    for (auto& channel : output.channels) channel.resize(coded_blocks);
    output.lfe.resize(coded_blocks * frame.lfe / 4);
    std::array<Channel, 8> storage{};
    std::array<unsigned, 16> counts{};
    const auto group_counts = std::span(counts).first(subframes);

    // Tables 6-19/20 and 6-24/25 reuse the Core subframe partition.
    // Only the primary stream carries RANGE and LFE samples.
    const auto read_subframes = [&](Fields& input, unsigned first, std::span<Channel> channels,
                                    unsigned start, std::span<unsigned> partition,
                                    [[maybe_unused]] std::span<const unsigned> speakers = {}) {
        const auto signals = std::span(output.channels).subspan(first, channels.size());
#ifdef OOA_HAVE_DTS_VQ
        const auto history = [&](unsigned i) -> auto& {
            return history_[speakers.empty() ? first + i : speakers[i]];
        };
#endif
        for (unsigned sf = 0; sf < partition.size(); ++sf) {
            if (!first) {
                partition[sf] = input.read(2) + 1;
                const auto partial = input.read(3);
                const auto expected = sf + 1 == subframes ? frame.blocks % 8 : 0u;
                if (partial != expected || start + partition[sf] * 8 > coded_blocks)
                    throw "invalid_dts_core_subframe"sv;
            }
            const auto groups = partition[sf];
            const auto end = start + groups * 8;
            read_side_info(input, channels, groups);
#ifdef OOA_HAVE_DTS_HRA
            if (!external.xbr.empty() && (!first || external.xxch.empty())) {
                for (unsigned i = 0; i < channels.size(); ++i) {
                    auto& link = links[first + i];
                    link.seven = channels[i].scale_book == 6;
                    for (unsigned n = 0; n < channels[i].vq_start; ++n)
                        link.transient[sf][n] = static_cast<std::uint8_t>(channels[i].data[n].transition);
                }
            }
#endif
            if (!first && dynamic) {
                const auto code = static_cast<std::uint8_t>(input.read(8));
                std::fill_n(output.drc.codes.begin() + start / 8, groups, code);
                output.drc.count = end / 8;
            }
            if (crc) input.read(16);
#ifdef OOA_HAVE_DTS_VQ
            for (unsigned i = 0; i < channels.size(); ++i)
                read_vectors(input, channels[i], std::span(signals[i]).subspan(start, groups * 8));
#endif
            if (!first && frame.lfe) {
                const auto offset = start * frame.lfe / 4;
                read_lfe(input, std::span(output.lfe).subspan(offset, groups * 2 * frame.lfe));
            }
            for (unsigned group = 0; group < groups; ++group) {
                const auto offset = start + 8 * group;
                for (unsigned i = 0; i < channels.size(); ++i)
                    read_group(input, channels[i], group, std::span(signals[i]).subspan(offset, 8));
                if ((sync_each || group + 1 == groups) && input.read(16) != 0xffff)
                    throw "invalid_dts_core_dsync"sv;
            }
#ifdef OOA_HAVE_DTS_VQ
            for (unsigned i = 0; i < channels.size(); ++i)
                predict(channels[i], std::span(signals[i]).subspan(start, groups * 8), history(i));
#endif
            copy_joint(output, channels, first, start, end);
#ifdef OOA_HAVE_DTS_VQ
            // A jointly coded band can become independently predicted in the next frame.
            for (unsigned i = 0; i < channels.size(); ++i)
                std::copy_n(signals[i].begin() + std::min(end, frame.blocks) - 4, 4, history(i).begin());
#endif
            start = end;
        }
        return start;
    };
    const auto primary = std::span(storage).first(count);
    read_channels(bits, primary, 0);
    if (crc) bits.read(16);
    if (read_subframes(bits, 0, primary, 0, group_counts) != coded_blocks) throw "invalid_dts_core_block_count"sv;
    std::span<const std::uint8_t> embedded;
    const auto primary_bits = offset_bytes * 8 + bits.bits.position();
    if (frame.extension_present)
        embedded = extension(frame, bytes, (primary_bits + 7) / 8);
    read_rev2_aux(output, std::span(bytes).first(bytes.size() - embedded.size()), primary_bits, coded_blocks / 8);
    if (xch) {
        // XChSYNC and XChFSIZE were validated at the extension boundary.
        Fields cs{BitReader(embedded.subspan(4))};
        cs.read(10);
        if (cs.read(4) != 1 || cs.read(3) != 0) throw "invalid_dts_xch_arrangement"sv;
        read_channels(cs, std::span(storage).first(count + 1), count);
        if (crc) cs.read(16);
        read_subframes(cs, count, std::span(storage).subspan(count, 1), 0, group_counts);
    }
#ifdef OOA_HAVE_DTS_HRA
    if (xxch) {
        // §6.5.1. Each XXCH set follows the Core partition. A boundary
        // through a subframe has no independent side information.
        const auto single = embedded_xxch ? embedded : external.xxch;
        if (xxch_parts.empty()) {
            windows = {&output, 1};
            xxch_parts = {&single, 1};
        }
        const unsigned width = coded_blocks / static_cast<unsigned>(windows.size());
        // Preserve the last primary as a possible source for each window.
        // Reuse the coding fields for the current set (Table 6-23).
        const core::JointSource last_primary{count, primary.back().count};
        unsigned sf = 0;
        for (unsigned i = 0; i < windows.size(); ++i) {
            const unsigned first_sf = sf;
            unsigned blocks = 0;
            while (blocks < width) blocks += group_counts[sf++] * 8;
            if (blocks != width) throw "unsupported_dts_xxch_partition"sv;
            const auto partition = group_counts.subspan(first_sf, sf - first_sf);
            const auto layout = read_xxch(xxch_parts[i], roles, frame.lfe != 0, embedded_xxch);
            if (xxch_mask_ && xxch_mask_ != layout.mask) throw "unsupported_dts_xxch_layout_change"sv;
            xxch_mask_ = layout.mask;
            output.order = layout.order;
            if (!i) {
                planes = static_cast<unsigned>(std::popcount(layout.mask));
                output.channels.resize(planes);
                history_.resize(planes);
                for (unsigned c = count; c < planes; ++c) output.channels[c].resize(coded_blocks);
            }
            auto& mixes = windows[i].xxch;
            mixes.reserve(layout.sets.size());
            // JOINX selects a coded channel. Only ADPCM history follows
            // that channel's speaker through changes of order or grouping.
            auto previous = last_primary;
            for (const auto& set : layout.sets) {
                const auto channels = std::span(storage).first(set.mix.count);
                std::ranges::fill(channels, Channel{});
                Fields header{set.channels};
                read_channels(header, channels, 0, previous, coding_);
                Fields audio{BitReader(set.audio)};
                read_subframes(audio, previous.channel, channels, i * width, partition, set.mix.source);
                previous = {previous.channel + set.mix.count, channels.back().count};
                mixes.push_back(set.mix);
            }
        }
    }
#endif
    if (ext == CoreExtension::x96) {
#ifdef OOA_HAVE_DTS_X96
        const bool exss = !external.x96.empty();
        if (exss ? (frame.extension_present && !xch && !embedded_xxch) : (embedded.empty() || frame.extension_id != 2))
            throw "unsupported_dts_x96_carrier"sv;
        if (!(bytes[10] & 1)) history96_.clear();
        history96_.resize(output.channels.size());
        decode_extension(output, exss ? external.x96 : embedded, exss, group_counts, frame.blocks, crc, sync_each);
#else
        throw "unsupported_dts_x96"sv;
#endif
    } else {
        history96_.clear();
    }
#ifdef OOA_HAVE_DTS_HRA
    if (!external.xbr.empty()) {
        // Table 6-16 adds XBR to the reconstructed 32- or 64-band signal
        // after both predictors have saved their own layer's history.
        const auto active = external.xxch.empty() ? output.channels.size() : count;
        const auto correct = [&](auto& target) {
            apply_xbr(external.xbr, std::span(target).first(active), std::span(links).first(active),
                      group_counts, sync_each);
        };
        if (output.x96.empty()) correct(output.channels);
        else correct(output.x96);
    }
#endif
    if (coded_blocks != frame.blocks) {
        for (auto& channel : output.channels) channel.resize(frame.blocks);
        for (auto& channel : output.x96) channel.resize(frame.blocks);
        output.lfe.resize((frame.blocks * frame.lfe + 3) / 4);
    }
    return output;
}

} // namespace ooa::dts
