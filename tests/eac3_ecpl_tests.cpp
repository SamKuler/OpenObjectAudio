// SPDX-License-Identifier: Apache-2.0
#include "fixtures/ffmpeg/decoder_test.hpp"
#include "eac3_allocation.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace {

using namespace eac3_test;
using eac3_fixture::update_crc;
using eac3_fixture::write;

// The bin intervals are fixture data, independent of the decoder's tables.
// Each end is exclusive. The optional bits describe joins from subband 9.
struct Bands {
    unsigned begin_code, end_code, rematrix_bits;
    int start;
    std::vector<int> ends;
    std::optional<unsigned> joins{};
};

const Bands three_bands{2, 0, 2, 37, {49, 61, 73}};

struct Signal {
    Bytes bytes = Bytes(4096);
    std::array<int, 3> skip_offsets{};
    int begin_code{}, reserved{}, reserved_data{}, trailing_reserved{}, last_update{};
};

// Table E.2.10 applied to a 16-bit coupling mantissa of 4096. Every
// reference value is exactly representable as an uncoupled mantissa.
constexpr int scaled[]{
    4096,3456,2944,2432,2048,1728,1472,1216,1024,864,736,608,512,432,368,304,
    256,216,184,152,128,108,92,76,64,54,46,38,32,27,23,0
};

// TS 102 366 E.1.2.3–4. Three long stereo blocks, maximum SNR and
// exponent zero. The middle block can switch to standard coupling.
Signal encode(const Bands& bands, unsigned code, bool coupled, bool switch_mode = false) {
    Signal signal;
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(signal.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 0);         // independent ID 0, fill in frame length below
    put(8, 0x24);       // 48 kHz, three blocks, stereo
    put(5, 16);
    put(5, 31);
    put(5, 2);          // convsync
    put(10, 2);         // skip fields enabled
    put(1, coupled);
    put(1, coupled && switch_mode);
    if (coupled && switch_mode) put(1, 1);
    put(1, coupled);    // block two repeats the strategy, reusing band joins
    if (coupled) put(1, 1);
    for (int i = 0; i < 3; ++i)
        put(coupled ? 6 : 4, i && !switch_mode ? 0 : coupled ? 63 : 15); // D45 on each new range
    put(1, 0);
    put(10, 1023);
    put(1, 0);

    const int end = bands.ends.back();
    for (int block = 0; block < 3; ++block) {
        const bool standard = switch_mode && block == 1;
        const int low_bins = !coupled ? end : standard ? 37 : bands.start;
        const auto amplitude = [&](int ch, unsigned band) {
            if (standard) return 0u; // unity
            const bool updated = ch ? block == 2 : block >= 1;
            return (code + 7 * ch + 3 * band + 11 * updated) % 32;
        };
        put(2, 0); // no dynrng or SPX
        if (standard && coupled) {
            put(11, 1 << 9); // conventional coupling, bins 37..72, phase flags enabled
            for (int ch = 0; ch < 2; ++ch) {
                put(1, 1);
                put(2, 0);
                put(24, 0x202020); // unity on each of the three bands
            }
            put(3, 0b101); // Invert the first and last right bands for this block only.
        } else if (coupled) {
            if (block != 1) {
                put(1, 1); // ecplinu
                if (!block) signal.begin_code = pos;
                put(4, bands.begin_code);
                put(4, bands.end_code);
                const bool transmit = !block && bands.joins.has_value();
                put(1, transmit);
                if (transmit) put(bands.end_code - 2, *bands.joins);
            }
            if (!block) signal.reserved = pos;
            put(1, 0);
            for (int ch = 0; ch < 2; ++ch) {
                // Only left updates in block one, only right in block two.
                // Both channels send fresh values after changing tools.
                const bool update = !block || switch_mode || block == ch + 1;
                const bool reserved = block != 2;
                if (block) {
                    if (block == 2 && !ch) signal.last_update = pos;
                    put(1, update);
                    if (ch) put(1, reserved);
                }
                if (update)
                    for (unsigned i = 0; i < bands.ends.size(); ++i) put(5, amplitude(ch, i));
                if (ch) {
                    if (!block) signal.reserved_data = pos;
                    if (reserved) pos += 9 * (static_cast<int>(bands.ends.size()) - 1);
                    if (!block) signal.trailing_reserved = pos;
                    put(1, 0);
                }
            }
        }
        // E.2.3.2. Reuse the flags once, then signal a fresh set. At
        // ecplbegf=0 the strategy bit remains present but the set is empty.
        const bool rematstr = switch_mode || block != 1;
        if (block) put(1, rematstr);
        if (standard && coupled) put(2, 3); // Both direct bands carry M, S=0.
        else if (rematstr) put(coupled ? bands.rematrix_bits : 4, 0);
        if (!block || switch_mode) {
            if (!coupled) {
                put(6, (end - 73) / 3);
                put(6, (end - 73) / 3);
            }
            for (int ch = !coupled; ch <= 2; ++ch) {
                const int bins = ch ? low_bins - 1 : end - low_bins;
                put(4, 0);
                for (int group = 0; group < bins / 12; ++group) put(7, 62);
                if (ch) put(2, 0);
            }
        }
        put(1, 0); // no converter SNR
        if (coupled) put(block ? 1 : 6, 0);
        put(10, 0x201); // skiple, one byte
        signal.skip_offsets[block] = pos;
        put(8, 0x51 + block);

        // Probe both boundaries of every band on successive blocks.
        // One low-band coefficient keeps the direct channels distinct.
        const auto high = [&](int ch) {
            int first = bands.start;
            for (unsigned i = 0; i < bands.ends.size(); ++i) {
                const int last = bands.ends[i];
                const int bin = block == 1 ? last - 1 : first;
                const int value = coupled ? 4096 : scaled[amplitude(ch, i)];
                const bool inverted = standard && ch && ((37 <= bin && bin < 49) || bin >= 61);
                pos += 16 * (bin - first);
                put(16, static_cast<uint16_t>(block == 2 || inverted ? -value : value));
                pos += 16 * (last - bin - 1);
                first = last;
            }
        };
        for (int ch = 0; ch < 2; ++ch) {
            pos += 12 * 16;
            put(16, ch ? 512 : 1024);
            // For the middle standard block the left payload includes
            // M up to bin 36, followed by the shared bins. S is zero.
            pos += ((standard && coupled && ch ? low_bins : bands.start) - 13) * 16;
            if (!coupled || !ch) high(ch);
        }
    }
    const int words = (pos + 18 + 15) / 16;
    signal.bytes.resize(2 * words);
    write(signal.bytes, 21, 11, words - 1);
    update_crc(signal.bytes);
    return signal;
}

void compare(const Bands& bands, unsigned code, bool switch_mode = false) {
    const auto source = encode(bands, code, true, switch_mode);
    const auto direct = encode(bands, code, false, switch_mode);
    Decoder decoder, reference;
    const auto actual = decode_au(decoder, access_unit(source.bytes, 3));
    const auto expected = decode_au(reference, access_unit(direct.bytes, 3));
    require(actual.frames.size() == 2 && expected.frames.size() == 2, "two three-block groups");
    for (unsigned i = 0; i < 2; ++i) {
        const auto& frame = actual.frames[i];
        const auto& data = frame.scene->data();
        const auto& controls = expected.frames[i].scene->data().planes;
        require(data.planes.size() == 2 && controls.size() == 2, "stereo presentation");
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto& pcm = data.planes[ch].samples;
            require(pcm.size() == 768 && pcm == controls[ch].samples &&
                    std::any_of(pcm.begin(), pcm.end(), [](float x) { return x != 0; }),
                    "enhanced coupling differs from pre-scaled spectral coefficients");
        }
        require(frame.regions.size() == 3 && data.blobs.size() == 3, "one skip per block");
        for (int block = 0; block < 3; ++block) {
            const auto& blob = data.blobs[block];
            require(frame.regions[block].block_index == block && blob.source_byte_offset == i * source.bytes.size() &&
                    blob.source_bit_offset == static_cast<unsigned>(source.skip_offsets[block]) &&
                    blob.bytes == Bytes{static_cast<uint8_t>(0x51 + block)}, "field after coupling coordinates");
        }
    }
}

void low_band_allocation() {
    using namespace ooa::eac3;
    // §§6.2.2.1–4. The 256-unit PSD rise (2560 to 2816) would
    // trigger a 320-unit low-frequency correction on a direct channel.
    // Coupling starts from fastleak = 2304. The first two excitations
    // are max(2304-83, 2560-640) = 2221 and max(2221-83, 2816-640) = 2176.
    Bins exponents{}, bap{};
    exponents.fill(2);
    exponents[13] = 4;
    require(allocate_bits({.cplfleak = 6}, exponents, 13, 73, 0, 4, false, {}, bap),
            "coupling allocation from bin 13");
    // Masks 2208 and 2176 give addresses 11 and 20 (Table 6.16).
    require(bap[13] == 4 && bap[14] == 7, "coupling must follow the transmitted leak levels");
}

void invalid_inputs() {
    const auto source = encode(three_bands, 0, true);
    const auto check = [&](int pos, int width, unsigned value, Status status) {
        auto bad = source.bytes;
        write(bad, pos, width, value);
        update_crc(bad);
        const auto error = reject(joined(source.bytes, bad), status);
        require(error.source_byte_offset == source.bytes.size() && error.stage == Stage::send,
                "failure in the second enhanced coupling group");
    };
    check(source.begin_code, 4, 5, Status::corrupt_audio); // start equals end
    for (int bit : {source.reserved, source.reserved_data, source.trailing_reserved})
        check(bit, 1, 1, Status::unsupported_audio_tool);

    // Switching back from standard coupling requires fresh ECPL values.
    // Remove the three left amplitudes as well as clearing the update bit.
    const auto switched = encode(three_bands, 0, true, true);
    auto reuse = switched.bytes;
    write(reuse, switched.last_update, 1, 0);
    for (int bit = switched.last_update + 1; bit + 15 < static_cast<int>(reuse.size()) * 8 - 18; ++bit) {
        const auto old = bit + 15;
        write(reuse, bit, 1, (switched.bytes[old / 8] >> (7 - old % 8)) & 1);
    }
    update_crc(reuse);
    reject(access_unit(reuse, 3), Status::corrupt_audio);
}

} // namespace

int main() {
    try {
        low_band_allocation();
        const Bands lowest{0, 0, 0, 13, {19, 25, 31, 37, 49, 61, 73}};
        for (unsigned code = 0; code < 32; ++code) {
            compare(three_bands, code);
            compare(lowest, code);
        }
        compare(three_bands, 12, true);
        compare(lowest, 12, true); // Coupling starts at 13, 37, 13. Rematrix flags: 0, 2, 0.
        // Tables E.2.7–9 and E.1.13. Narrow low bands, a single high band,
        // default and transmitted joins, then the final pair of subbands.
        compare({1, 0, 1, 25, {31, 37, 49, 61, 73}}, 4);
        compare({4, 0, 3, 61, {73}}, 31);
        compare({5, 5, 4, 73, {85, 109, 133}}, 10);
        compare({6, 5, 4, 85, {109, 121, 133}, 0b100}, 16);
        compare({13, 15, 4, 181, {205, 253}}, 23);
        compare({15, 15, 4, 229, {253}}, 22);
        // All grouping flags clear, up to all 22 enhanced bands.
        compare({0, 15, 0, 13, {19, 25, 31, 37, 49, 61, 73, 85, 97, 109, 121, 133,
                               145, 157, 169, 181, 193, 205, 217, 229, 241, 253}, 0}, 8);
        compare({1, 15, 1, 25, {31, 37, 49, 61, 73, 85, 97, 109, 121, 133,
                                145, 157, 169, 181, 193, 205, 217, 229, 241, 253}, 0}, 8);
        invalid_inputs();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
