// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

class ObjectMetadata;
class HoaAmbience;
struct FdPreRoll;

enum class FdTools { lc, baseline, baseline_sce };

// Unsupported programme profiles have a zero signal limit.
struct FdLimits {
    unsigned signals{}, reference{}, level{};
    FdTools tools{};
};
[[nodiscard]] FdLimits fd_limits(const MpeghConfig&) noexcept;

// Only a CPE has a second slot and an associated stereo predictor.
struct FdElement {
    MpeghChannelElement::Type type;
    unsigned first, second{}, stereo{};
};

// Extension payloads stay in declaration order even when several
// occur between the same two core elements.
struct FdExtension {
    enum class Type { fill = 0, oam = 5, hoa = 7 }; // usacExtElementType
    std::size_t preceding_elements;
    unsigned default_bytes;
    Type type;
    bool segment_flags;
};

// One 48 kHz FD programme, sharing the FFT plans across all signals.
class FdChannels {
public:
    explicit FdChannels(std::vector<FdElement> elements, bool element_lengths = false,
                        std::vector<FdExtension> extensions = {}, bool metadata_at_end = false,
                        FdTools tools = FdTools::lc);
    ~FdChannels();
    FdChannels(FdChannels&&) noexcept;
    FdChannels& operator=(FdChannels&&) noexcept;
    void reset() noexcept;
    [[nodiscard]] bool assembling_metadata() const noexcept;
    // Unwindowed future spectrum is zero at EOF. The audible continuation
    // of the final decoded frame is its already-windowed IMDCT overlap.
    void copy_overlap(std::span<float> interleaved) const noexcept;
    // From the end of any AudioPreRoll through AU alignment. Parse every
    // spectrum before committing any overlap, arithmetic state or PCM.
    [[nodiscard]] std::string_view decode(BitReader bits, std::span<float> interleaved,
                                          bool independent = true, ObjectMetadata* oam = nullptr,
                                          HoaAmbience* hoa = nullptr, const FdPreRoll* entry = nullptr);
private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::mpegh
