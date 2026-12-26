// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_decoder.hpp>

#include <array>
#include <bit>
#include <cstdint>

namespace ooa::detail {

class TruehdDither {
public:
    void reset(std::uint32_t seed, unsigned frames_per_unit) {
        seed_ = seed;
        pool_size_ = std::bit_ceil(frames_per_unit);
    }

    // 0x31EA takes two signed bytes per frame, shared by all its rows.
    std::array<std::int32_t, 2> columns(unsigned shift) {
        const auto pair = next_pair();
        const auto scale = 1 << shift;
        return {static_cast<std::int8_t>(pair >> 8) * scale,
                static_cast<std::int8_t>(pair & 255) * scale};
    }

    // 0x31EB and 0x31EC advance a full pool per AU even with dither disabled.
    // 40, 80 and 160 frames consume 32, 64 and 128 pairs respectively.
    void fill_pool() {
        for (unsigned i = 0; i < pool_size_; i += 2) {
            const auto pair = next_pair();
            pool_[i] = levels[pair >> 8];
            pool_[i + 1] = levels[pair & 255];
        }
    }

    // Rows are numbered from 1 at the end of the matrix. Level * 2^(scale-7)
    // enters the same Q16 sum as the fractional dot product and interpolation.
    std::int32_t q16(unsigned reverse_row, unsigned frame, unsigned scale) const {
        if (!scale) return 0;
        const auto index = (reverse_row + (2 * reverse_row + 1) * frame) & (pool_size_ - 1);
        return pool_[index] * (1 << (scale + 9));
    }

private:
    // Advance the 23-bit register by 16 bits, x^23 + x^5 + 1.
    std::uint32_t next_pair() {
        const auto pair = seed_ >> 7;
        seed_ = ((seed_ & 127) << 16) ^ pair ^ (pair << 5);
        return pair;
    }

    std::uint32_t seed_{};
    unsigned pool_size_{};
    std::array<std::int8_t, std::bit_ceil(TruehdPcmResult::max_frames)> pool_{};

    // Measured first PCM samples of silent single-row streams with scale 7
    // and seeds i * 128. Reproduce with tests/truehd_dither.py --measure.
    static constexpr std::array<std::int8_t, 256> levels{
         30,  51,  22,  54,   3,   7,  -4,  38,  14,  55,  46,  81,  22,  58,  -3,   2,
         52,  31,  -7,  51,  15,  44,  74,  30,  85, -17,  10,  33,  18,  80,  28,  62,
         10,  32,  23,  69,  72,  26,  35,  17,  73,  60,   8,  56,   2,   6,  -2,  -5,
         51,   4,  11,  50,  66,  76,  21,  44,  33,  47,   1,  26,  64,  48,  57,  40,
         38,  16, -10, -28,  92,  22, -18,  29, -10,   5, -13,  49,  19,  24,  70,  34,
         61,  48,  30,  14,  -6,  25,  58,  33,  42,  60,  67,  17,  54,  17,  22,  30,
         67,  44,  -9,  50, -11,  43,  40,  32,  59,  82,  13,  49, -14,  55,  60,  36,
         48,  49,  31,  47,  15,  12,   4,  65,   1,  23,  29,  39,  45,  -2,  84,  69,
          0,  72,  37,  57,  27,  41, -15, -16,  35,  31,  14,  61,  24,   0,  27,  24,
         16,  41,  55,  34,  53,   9,  56,  12,  25,  29,  53,   5,  20, -20,  -8,  20,
         13,  28,  -3,  78,  38,  16,  11,  62,  46,  29,  21,  24,  46,  65,  43, -23,
         89,  18,  74,  21,  38, -12,  19,  12, -19,   8,  15,  33,   4,  57,   9,  -8,
         36,  35,  26,  28,   7,  83,  63,  79,  75,  11,   3,  87,  37,  47,  34,  40,
         39,  19,  20,  42,  27,  34,  39,  77,  13,  42,  59,  64,  45,  -1,  32,  37,
         45,  -5,  53,  -6,   7,  36,  50,  23,   6,  32,   9, -21,  18,  71,  27,  52,
        -25,  31,  35,  42,  -1,  68,  63,  52,  26,  43,  66,  37,  41,  25,  40,  70,
    };
};

} // namespace ooa::detail
