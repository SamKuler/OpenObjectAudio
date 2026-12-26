// SPDX-License-Identifier: Apache-2.0
#include "core_subbands.hpp"
#include "core_huffman.hpp"
#include "crc.hpp"

#include <ooa_dts_vq.hpp>

#include <algorithm>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using core::Fields;
using Bytes = std::span<const std::uint8_t>;
using Plane = std::vector<CoreBlock96>;
using History = std::array<CoreBlock96, 4>;

struct Channel {
    unsigned end{}, scale_book{}, allocation_book{}, joint_book{};
    core::JointSource source{};
    std::array<core::Codebook, 11> books{};
    std::array<unsigned, 64> allocation{};
    std::array<int, 64> scale{};
    std::array<bool, 64> predicted{};
    std::array<const std::int16_t*, 64> prediction{};
};

unsigned scale_book(Fields& bits) {
    const auto book = bits.read(3);
    if (book > 5) throw "invalid_dts_x96_scale_book"sv;
    return book;
}

// TS 102 114 Tables 6-4..8. Allocation 1 selects a 16-sample VQ.
// Scalar allocations start at 2 and use the Core books without ADJ.
struct Set {
    bool high{};
    unsigned first{}, base{};
    std::span<Channel> channels;

    void header(Fields& bits, unsigned revision, core::JointCoding coding, core::JointSource previous = {}) {
        high = bits.read(1);
        first = revision < 8 ? bits.read(5) : 32;
        if (revision < 8 && first > 27) throw "invalid_dts_x96_start"sv;
        for (auto& ch : channels) {
            ch.end = bits.read(6) + 1;
            if (ch.end < 32) throw "invalid_dts_x96_end"sv;
        }
        for (unsigned i = 0; i < channels.size(); ++i) {
            auto& ch = channels[i];
            const auto code = bits.read(3);
            if (!code) continue;
            if (previous.channel) {
                const auto local = i ? core::JointSource{base + 1, channels.front().end} : core::JointSource{};
                ch.source = core::rear_source(coding, code, ch.end, previous, local);
            } else if (code <= i) {
                ch.source = {base + code, channels[code - 1].end};
            }
            if (ch.source.end <= ch.end) throw "invalid_dts_x96_joint_source"sv;
        }
        for (auto& ch : channels) ch.scale_book = scale_book(bits);
        for (auto& ch : channels) ch.allocation_book = bits.read(3);
        for (unsigned a = 1; a <= (high ? 10U : 6U); ++a) {
            const auto width = core::widths[a];
            for (auto& ch : channels) {
                auto& book = ch.books[a];
                book.selector = bits.read(width);
                if (book.selector < (1U << width) - 1) book.adjustment = 16;
            }
        }
    }

    // Table 6-9. PMODE covers all active bands, including VQ bands.
    // Differential accumulators restart in every channel and subframe.
    void side_info(Fields& bits) {
        for (auto& ch : channels)
            for (unsigned n = first; n < ch.end; ++n) ch.predicted[n] = bits.read(1);
        for (auto& ch : channels)
            for (unsigned n = first; n < ch.end; ++n)
                ch.prediction[n] = ch.predicted[n] ? tables::adpcm[bits.read(12)] : nullptr;
        for (auto& ch : channels) {
            int index{};
            for (unsigned n = first; n < ch.end; ++n) {
                if (ch.allocation_book == 7) index = static_cast<int>(bits.read(high ? 4 : 3));
                else index += core::huffman(bits, high ? 33 : 17, ch.allocation_book);
                if (index < 0 || index > (high ? 15 : 7)) throw "invalid_dts_x96_allocation"sv;
                ch.allocation[n] = static_cast<unsigned>(index);
            }
        }
        for (auto& ch : channels) {
            int index{};
            for (unsigned n = first; n < ch.end; ++n) {
                index = core::scale_code(bits, ch.scale_book, index);
                if (static_cast<unsigned>(index) >= tables::scale6.size()) throw "invalid_dts_x96_scale"sv;
                ch.scale[n] = tables::scale6[static_cast<unsigned>(index)];
            }
        }
        for (auto& ch : channels)
            if (ch.source.channel) ch.joint_book = scale_book(bits);
        for (auto& ch : channels) {
            for (unsigned n = ch.end; n < ch.source.end; ++n) {
                const int index = 64 + core::scale_code(bits, ch.joint_book, 0);
                if (static_cast<unsigned>(index) >= tables::jointQ17.size()) throw "invalid_dts_x96_joint_scale"sv;
                ch.scale[n] = tables::jointQ17[static_cast<unsigned>(index)];
            }
        }
    }

    // Table 6-10. The first 16 entries of each Core HFREQ vector
    // supply two groups, or just one when the group count is odd.
    void audio(Fields& bits, std::span<Plane> pcm, unsigned start, unsigned count, bool sync_each,
               std::minstd_rand& noise) const {
        for (unsigned i = 0; i < channels.size(); ++i) {
            const auto& ch = channels[i];
            for (unsigned n = first; n < ch.end; ++n) {
                if (!ch.allocation[n]) {
                    // Table 6-10 specifies uniform excitation in [-0.5,0.5].
                    // Centre the 31-bit generator and round once in sample units.
                    for (unsigned j = 0; j < count; ++j) {
                        const auto x = static_cast<std::int64_t>(noise()) - (1LL << 30);
                        pcm[i][start + j][n] = static_cast<int>((x * ch.scale[n] + (1LL << 30)) >> 31);
                    }
                    continue;
                }
                if (ch.allocation[n] != 1) continue;
                for (unsigned pos = 0; pos < count; pos += 16) {
                    const auto& vector = tables::highFreq[bits.read(10)];
                    for (unsigned j = 0; j < std::min(count - pos, 16u); ++j)
                        pcm[i][start + pos + j][n] = core::clip((ch.scale[n] * vector[j] + 8) >> 4);
                }
            }
        }
        for (unsigned pos = 0; pos < count; pos += 8) {
            for (unsigned i = 0; i < channels.size(); ++i) {
                const auto& ch = channels[i];
                for (unsigned n = first; n < ch.end; ++n) {
                    if (ch.allocation[n] < 2) continue;
                    const auto a = ch.allocation[n] - 1;
                    const auto book = a <= 10 ? ch.books[a] : core::Codebook{};
                    const auto samples = core::read_scalar(bits, a, book, ch.scale[n]);
                    for (unsigned j = 0; j < 8; ++j) pcm[i][start + pos + j][n] = samples[j];
                }
            }
            if ((sync_each || pos + 8 == count) && bits.read(16) != 0xffff)
                throw "invalid_dts_x96_dsync"sv;
        }
    }

    void reconstruct(std::span<Plane> pcm, std::span<History> history, unsigned start, unsigned count) const {
        for (unsigned i = 0; i < channels.size(); ++i) {
            const auto& ch = channels[i];
            auto blocks = std::span(pcm[base + i]).subspan(start, count);
            for (unsigned n = first; n < ch.end; ++n)
                if (ch.prediction[n]) core::predict_band(blocks, history[i], n, ch.prediction[n]);
            if (ch.source.channel) {
                const auto src = ch.source.channel - 1;
                for (unsigned n = ch.end; n < ch.source.end; ++n)
                    for (unsigned j = 0; j < count; ++j) {
                        const auto value = std::int64_t{pcm[src][start + j][n]} * ch.scale[n];
                        blocks[j][n] = core::clip((value + (1 << 16)) >> 17);
                    }
            }
            // The predictor's input is the reconstructed residual only.
            std::copy_n(pcm[base + i].begin() + start + count - 4, 4, history[i].begin());
        }
    }
};
} // namespace

void CoreSubbands::decode_extension(CoreBands& output, Bytes data, bool external,
                                    std::span<const unsigned> groups, unsigned blocks, bool crc, bool sync_each) {
    Fields header{BitReader(data)};
    if (header.read(32) != 0x1d95f262) throw "invalid_dts_x96_sync"sv;
    const auto header_size = external ? header.read(6) + 1 : header.read(12) + 1;
    const auto revision = header.read(4);
    if (!revision || revision > 8) throw "unsupported_dts_x96_revision"sv;
    std::array<unsigned, 4> sizes{}, counts{};
    unsigned sets = 1;
    bool set_crc = false;
    if (external) {
        // Table 6-3. Each set has an independent byte extent and optional CRC.
        set_crc = header.read(1);
        sets = header.read(2) + 1;
        for (unsigned i = 0; i < sets; ++i) sizes[i] = header.read(12) + 1;
        unsigned channels{};
        for (unsigned i = 0; i < sets; ++i) {
            counts[i] = header.read(3) + 1;
            channels += counts[i];
        }
        if (header_size > data.size() || header_size * 8 < header.bits.position() + 16 ||
            !valid_crc(data.subspan(4, header_size - 4))) throw "invalid_dts_x96_header"sv;
        if (channels != output.channels.size()) throw "unsupported_dts_x96_channels"sv;
#ifdef OOA_HAVE_DTS_HRA
        if (!output.xxch.empty()) {
            // The high band can split the rear pair into two single
            // channels. Preserve any boundary already present in XXCH.
            const auto first = std::ranges::min_element(output.xxch, {}, &XxchMix::first);
            if (counts[0] != first->first || sets < 1 + output.xxch.size())
                throw "unsupported_dts_x96_rear_partition"sv;
        }
#endif
        data = data.subspan(header_size);
    } else {
        // Table 6-1. The Core sync search has already checked FSIZE96.
        counts[0] = static_cast<unsigned>(output.channels.size());
        sizes[0] = header_size - 6;
        data = data.subspan(6);
    }

    output.x96.resize(output.channels.size());
    for (auto& plane : output.x96) plane.resize(output.channels.front().size());
    unsigned first_channel{};
    core::JointSource previous{};
    for (unsigned i = 0; i < sets; ++i) {
#ifdef OOA_HAVE_DTS_HRA
        // Keep high-band predictors with their speakers when the two
        // single-channel rear sets are transmitted in reverse order.
        if (i && output.xxch.size() == 2) first_channel = output.xxch[i - 1].first;
#endif
        if (sizes[i] > data.size()) throw "invalid_dts_x96_set_size"sv;
        const auto payload = data.first(sizes[i]);
        data = data.subspan(sizes[i]);
        // Table 6-3 carries a three-bit channel count minus one per set.
        std::array<Channel, 8> channels{};
        Set set{.base = first_channel, .channels = std::span(channels).first(counts[i])};
        Fields bits{BitReader(payload)};
        if (external) {
            const auto size = bits.read(7) + 1;
            if (size > payload.size() || (set_crc && (size <= 2 || !valid_crc(payload.first(size)))))
                throw "invalid_dts_x96_set_header"sv;
            if (!bits.bits.limit(size * 8 - 7 - (set_crc ? 16 : 0))) throw "invalid_dts_x96_set_header"sv;
            set.header(bits, revision, coding_, previous);
            bits = Fields{BitReader(payload.subspan(size))};
        } else {
            set.header(bits, revision, coding_);
            if (crc) bits.read(16);
        }
        auto pcm = std::span(output.x96).subspan(first_channel, counts[i]);
        auto history = std::span(history96_).subspan(first_channel, counts[i]);
        unsigned start{};
        for (unsigned n : groups) {
            set.side_info(bits);
            if (crc) bits.read(16);
            set.audio(bits, pcm, start, n * 8, sync_each, noise96_);
            set.reconstruct(output.x96, history, start, std::min(n * 8, blocks - start));
            start += n * 8;
        }
        first_channel += counts[i];
#ifdef OOA_HAVE_DTS_HRA
        // Keep the actual source plane even when wire order is Rsr, Lsr.
        if (!output.xxch.empty()) previous = {first_channel, set.channels.back().end};
#endif
    }
    // §6.2.3. Retain the carry from adding the two signed Q23 signals.
    // The 64-band bank applies its own scaling to the combined input.
    for (unsigned ch = 0; ch < output.channels.size(); ++ch)
        for (unsigned i = 0; i < output.channels[ch].size(); ++i)
            for (unsigned n = 0; n < 32; ++n)
                output.x96[ch][i][n] += output.channels[ch][i][n];
}

} // namespace ooa::dts
