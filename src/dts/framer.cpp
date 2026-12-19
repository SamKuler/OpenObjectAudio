// SPDX-License-Identifier: Apache-2.0
#include "framer.hpp"

#include "hd_layout.hpp"

#include <algorithm>

namespace ooa::dts {

template<class Probe>
Framer::Result Framer::advance(std::span<const std::uint8_t> bytes, bool at_end, Probe inspect) {
    if (!failure_.empty()) return {DtsProbeStatus::error, 0, offset_, failure_};
    if (closed_ && !at_end)
        return {DtsProbeStatus::error, 0, offset_ + buffer_.size(), "dts_stream_finished"};
    closed_ = at_end;

    // Delay compaction to keep the returned span alive. At most six bytes of
    // the next prefix remain after the inspected AU.
    if (delivered_) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(delivered_));
        offset_ += delivered_;
        delivered_ = required_ = 0;
    }

    std::size_t consumed{};
    for (;;) {
        // The inspector bounds its requests by the Core and ExSS wire lengths
        // plus lookahead. Only inspect again at a requested boundary or EOF.
        if (!at_end && buffer_.size() < required_) {
            const auto part = bytes.first(std::min(required_ - buffer_.size(), bytes.size()));
            if (!part.empty()) {
                buffer_.insert(buffer_.end(), part.begin(), part.end());
                consumed += part.size();
                bytes = bytes.subspan(part.size());
            }
            if (buffer_.size() < required_)
                return {DtsProbeStatus::need_more, consumed, offset_};
        }
        const auto result = inspect(buffer_, at_end);
        if (result.status == DtsProbeStatus::need_more) {
            required_ = result.required_bytes;
            continue;
        }
        if (result.status == DtsProbeStatus::error) {
            if constexpr (requires { result.byte_offset; }) offset_ += result.byte_offset;
            failure_ = result.error;
            return {result.status, consumed, offset_, failure_};
        }
        delivered_ = result.consumed_bytes;
        return {result.status, consumed, offset_, {}, std::span(buffer_).first(delivered_)};
    }
}

Framer::Result Framer::push(std::span<const std::uint8_t> bytes) {
    return advance(bytes, false, inspect_programmes);
}

Framer::Result Framer::finish() noexcept {
    return advance({}, true, inspect_programmes);
}

Framer::Result Framer::read_exss_chain(std::span<const std::uint8_t> bytes) {
    return advance(bytes, bytes.empty(), [this](std::span<const std::uint8_t> prefix, bool end) {
        return inspect_exss_chain(prefix, end, statics_);
    });
}

void Framer::reset() noexcept {
    buffer_.clear();
    delivered_ = required_ = 0;
    offset_ = 0;
    failure_ = {};
    statics_.clear();
    closed_ = false;
}

template<class Probe, class Frame>
Framer::Result Framer::read_uhd(std::span<const std::uint8_t> bytes, Probe& probe, Frame& directory) {
    return advance(bytes, bytes.empty(), [&](auto& prefix, bool end) {
        auto result = probe.probe_frame(prefix, end);
        directory = std::move(result.frame);
        return result;
    });
}

template Framer::Result Framer::read_uhd(std::span<const std::uint8_t>, DtsUhdDirectoryProbe&, DtsUhdDirectory&);
template Framer::Result Framer::read_uhd(std::span<const std::uint8_t>, DtsUhdProbe&, DtsUhdFrame&);

} // namespace ooa::dts
