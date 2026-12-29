// SPDX-License-Identifier: Apache-2.0
#include "height.hpp"
#include "crc.hpp"
#include "xll.hpp"

#include <algorithm>

namespace ooa::dts {

HeightResult decode_height(const DtsHdAsset& asset, xll::Bytes exss) noexcept try {
    const auto& frame = asset.xll;
    if (!height_prefix(frame)) return {};
    if (frame.direct_speaker_mask != 0x7a7u || frame.samples_per_segment < 2 || frame.samples_per_segment > 256 ||
        std::uint64_t{frame.samples_per_segment} * frame.segments != 512)
        return {false, "unsupported_dts_height_frame"};
    if (frame.aligned_tail_offset > exss.size() ||
        frame.aligned_tail_bytes > exss.size() - frame.aligned_tail_offset)
        return {false, "short_dts_height_extension"};
    const auto tail = exss.subspan(frame.aligned_tail_offset, frame.aligned_tail_bytes);
    // Only this envelope has a verified four-channel binding. Its first
    // 19 bytes including sync are protected by a CRC16, followed by 0x02.
    constexpr std::array<std::uint8_t, 15> binding{
        0x28, 0x4b, 0xfa, 0x71, 0x0d, 0x62, 0x02, 0xfa, 0x02, 0xdc, 0x13, 0x71, 0x0d, 0xc8, 0x37};
    if (tail.size() < 22 || tail.size() % 4) return {false, "invalid_dts_height_envelope_size"};
    if (!valid_crc(tail.first(21))) return {false, "dts_height_envelope_crc"};
    if (!std::equal(binding.begin(), binding.end(), tail.begin() + 4) || tail[21] != 2)
        return {false, "unsupported_dts_height_envelope"};

    HeightResult result;
    const auto trailer = xll::decode_extension(tail.subspan(22), frame, xll::Carrier::height, result.pcm).trailer;
    if (trailer.size() < 2 || trailer.size() > 5 ||
        !std::all_of(trailer.begin(), trailer.end(), [](auto byte) { return byte == 0; }))
        return {false, "invalid_dts_height_trailer"};
    result.present = true;
    return result;
} catch (std::string_view error) {
    return {false, error};
}

} // namespace ooa::dts
