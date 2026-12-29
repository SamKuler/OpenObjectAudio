// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/oar_renderer.hpp"

#include <cstddef>
#include <functional>

namespace ooa {

struct IamfPlaybackSelection {
    OarTarget target{OarTarget::stereo};
    // Omit for the first mix on open, the initial mix for subsequent
    // stream selections, or the current mix on select or seek.
    std::optional<std::uint32_t> mix_presentation_id;
};

struct IamfPlaybackInfo {
    OarTarget target{};
    std::uint32_t mix_presentation_id{};
    std::uint32_t sample_rate{};
    std::uint32_t delay_samples{};
    std::uint32_t tail_samples{};
    std::vector<IamfElementInfo> elements; // Actual decoded layers.
    std::vector<OarChannel> channels;      // Output order, including ear labels.
};

enum class IamfPlaybackStatus : std::uint8_t {
    ok, end_of_stream, invalid_argument, invalid_state, not_found, unsupported, read_error, decode_error, render_error
};

struct IamfPlaybackResult {
    IamfPlaybackStatus status{};
    std::uint64_t byte_offset{}; // From the IA sequence header, on input or renderer errors.
    std::string message;
};

// Serial worker for one IA sequence. The cursor owns the callable. Its
// referenced storage must outlive it.
class IamfPlaybackCursor final {
public:
    using ReadAt = std::function<bool(std::uint64_t, std::span<std::uint8_t>)>;
    using ReadNext = std::function<std::optional<std::size_t>(std::span<std::uint8_t>)>;
    using Planes = std::vector<std::vector<float>>; // [channel][sample]

    // read_at fills the requested range of the same immutable sequence on
    // every call, or returns false. Changes can replay from byte zero.
    // Only the selected pair advances. One checkpoint may also be resident.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<IamfPlaybackCursor> open(
        std::uint64_t size, ReadAt read_at, IamfPlaybackSelection selection, IamfPlaybackResult& result);
    // Forward-only source. read_next returns the number of bytes written,
    // zero at EOF or nullopt on failure. Supply one or more distinct
    // (target, mix) pairs. Each runs its own decoder and renderer from the
    // first unit with a common sample rate, frame length and trim window.
    // The first pair is selected. select() switches without reading.
    // seek() is unsupported. The selections span is only used during open.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<IamfPlaybackCursor> open_stream(
        ReadNext read_next, std::span<const IamfPlaybackSelection> selections, IamfPlaybackResult& result);
    // Two selections.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<IamfPlaybackCursor> open_stream(
        ReadNext read_next, IamfPlaybackSelection selection, IamfPlaybackSelection alternate, IamfPlaybackResult& result);
    // A second target for the initial mix.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<IamfPlaybackCursor> open_stream(
        ReadNext read_next, IamfPlaybackSelection selection, OarTarget alternate, IamfPlaybackResult& result);
    OOA_CPP_PUBLIC ~IamfPlaybackCursor();
    IamfPlaybackCursor(const IamfPlaybackCursor&) = delete;
    IamfPlaybackCursor& operator=(const IamfPlaybackCursor&) = delete;

    // Re-query after successful selection or seeking. Position counts valid
    // samples per channel from zero, excluding codec trims and filter tail.
    [[nodiscard]] OOA_CPP_PUBLIC const IamfPlaybackInfo& info() const noexcept;
    // In open_stream order, independent of select(). For a seekable input
    // this contains just the current selection.
    [[nodiscard]] OOA_CPP_PUBLIC std::span<const IamfPlaybackInfo> outputs() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC std::uint64_t position() const noexcept;

    // Switch at the next unread sample or seek directly in the destination
    // mix. Both operations preserve the sample rate. Failure leaves the
    // current selection, buffered output and position intact.
    [[nodiscard]] OOA_CPP_PUBLIC IamfPlaybackResult select(IamfPlaybackSelection selection);
    [[nodiscard]] OOA_CPP_PUBLIC IamfPlaybackResult seek(
        std::uint64_t sample, std::optional<IamfPlaybackSelection> selection = {});

    // One slice of a temporal unit, up to max_samples per channel.
    // After end_of_stream, drain returns the remaining filter response
    // once, starting at the end of the last valid sample.
    [[nodiscard]] OOA_CPP_PUBLIC IamfPlaybackResult read(std::uint32_t max_samples, Planes& output);
    [[nodiscard]] OOA_CPP_PUBLIC IamfPlaybackResult drain(Planes& output);

    // Same slice for every output in outputs() order. read() and read_all()
    // share one position. Choose drain() or drain_all() once at EOF. A
    // successful drain_all() leaves empty entries for outputs without a tail.
    [[nodiscard]] OOA_CPP_PUBLIC IamfPlaybackResult read_all(std::uint32_t max_samples, std::vector<Planes>& output);
    [[nodiscard]] OOA_CPP_PUBLIC IamfPlaybackResult drain_all(std::vector<Planes>& output);

private:
    IamfPlaybackCursor(std::uint64_t size, ReadAt read_at);
    struct State;
    std::uint64_t size_;
    ReadAt read_at_;
    std::unique_ptr<State> state_;
};

} // namespace ooa
