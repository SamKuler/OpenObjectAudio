// SPDX-License-Identifier: Apache-2.0
#include "ace_stream.hpp"

#include <algorithm>

namespace ooa::dts::ace {

unsigned region(unsigned band) { return band < 4 ? 0 : band < 12 ? 1 : 2; }

namespace {
// TS 103 491 Tables 9-84 and 9-87. Round the larger quota first.
// For a tied ratio, the higher-energy channel takes the odd bit.
unsigned left_quota(const Stream& stream, unsigned band, unsigned budget) {
    const auto mode = stream.lr_mode[region(band)];
    if (mode == 0)
        return (budget + (stream.lognorm[0][band] >= stream.lognorm[1][band])) / 2;
    const auto larger = mode <= 2 ? (6 * budget + 5) / 10 : (3 * budget + 2) / 4;
    return (mode & 1) ? larger : budget - larger;
}

Split stereo_partition(Bits& bits, const tables::Bands& config, unsigned band,
                       unsigned budget, bool single, Partition mode) {
    if (!single || !budget)
        return partition(bits, budget, 2 * config.size[band], config.log_size[band] + 1, mode);
    // §9.9.13.7 restricts MS-mono to one component. Use the two endpoints
    // of the one-bit partition: side alone (0) or mid alone (1).
    if (bits.flag()) return {budget - 1, 0, 1, 0, true};
    return {0, budget - 1, 0, 1, true};
}

void stereo_channels(std::span<float> left, std::span<float> right, const Split& split) {
    // Table 9-90 omits the butterfly. Use the sum and difference convention
    // before restoring the independently signalled left and right norms.
    // Each float product fits exactly in double. Otherwise a fused operation
    // can leave a rounding residue that normalization promotes to unit gain.
    for (std::size_t i = 0; i < left.size(); ++i) {
        const double mid = double(split.norm1) * left[i];
        const double side = double(split.norm2) * right[i];
        left[i] = static_cast<float>(mid + side);
        right[i] = static_cast<float>(mid - side);
    }
    normalize(left, 1);
    normalize(right, 1);
}

void read_band(Bits& bits, Stream& stream, unsigned band, unsigned budget, unsigned reserved) {
    const auto& config = tables::bands(stream.rate);
    const auto start = config.boundary[band];
    const auto bins = [&](unsigned channel) {
        return std::span(stream.spectra[channel]).subspan(start, config.size[band]);
    };
    const auto shape = [&](unsigned channel, unsigned quota) {
        const auto samples = bins(channel);
        const auto blocks = stream.blocks[band];
        read_vector(bits, stream, band, quota, bits.left() - reserved, blocks, 1, samples);
        reshape(samples, start, blocks, stream.short_frame ? 8 : 1);
    };
    if (stream.active == 1) {
        shape(stream.first, budget);
        return;
    }

    const auto mode = stream.stereo[band];
    if (mode == 2 || !stream.coded_bands) {
        const auto left = left_quota(stream, band, budget);
        shape(0, left);
        shape(1, budget - left);
        return;
    }

    const auto begin = bits.used();
    const auto split = stereo_partition(bits, config, band, budget, mode == 1, stream.direct_partition());
    const unsigned first = split.bits2 > split.bits1;
    const auto larger = first ? split.bits2 : split.bits1;
    auto smaller = first ? split.bits1 : split.bits2;
    shape(first, larger);
    const auto spent = bits.used() - begin;
    if (!split.final && larger > spent + 3) smaller += larger - spent - 3;
    shape(1 - first, smaller);
    stereo_channels(bins(0), bins(1), split);
}
} // namespace

void read_bands(Bits& bits, Stream& stream) {
    int balance = stream.unallocated;
    unsigned reserved = 0;
    for (unsigned band = 0; band < stream.effective_bands; ++band) {
        int budget = 0;
        if (band < stream.coded_bands) {
            // Tables 9-80 and 9-81. Truncate each signed share toward zero,
            // distributing the entire balance over the final four bands.
            const int distance = static_cast<int>(stream.coded_bands - band);
            const int share = distance > 4 ? balance * 7 / 32 : balance / distance;
            budget = std::clamp(stream.alloc[band] + share, 0, static_cast<int>(bits.left() - reserved));
        }
        const auto begin = bits.used();
        read_band(bits, stream, band, static_cast<unsigned>(budget), reserved);
        const auto spent = static_cast<int>(bits.used() - begin);
        balance += stream.alloc[band] - spent;
        stream.saved[band] = stream.highres && spent < budget && balance >= static_cast<int>(stream.active);
        if (stream.saved[band]) {
            reserved += stream.active;
            balance -= static_cast<int>(stream.active);
        }
    }
}
} // namespace ooa::dts::ace
