// SPDX-License-Identifier: Apache-2.0
#include "xll_buffer.hpp"
#include "xll.hpp"

namespace ooa::dts {
using xll::Bytes;

// A checkpoint never needs the AU already returned to the caller.
XllBuffer::XllBuffer(const XllBuffer& source)
    : stream_(source.stream_), asset_id_(source.asset_id_), synced_(source.synced_),
      delay_(source.delay_), capacity_(source.capacity_),
      queue_(source.queue_.begin() + source.consumed_, source.queue_.end()),
      partial_(source.partial_ - source.consumed_) {}

XllBuffer::Selection XllBuffer::select(DtsHdAsset& asset, Bytes exss) {
    using namespace std::string_view_literals;
    const auto index = asset.first_extension_index();
    auto& component = asset.components[index];
    if (asset.component_count != index + 1 || component.kind != DtsHdComponentKind::xll)
        throw "unsupported_dts_xll_components"sv;
    // Assets in one stream share nuDTSHDStreamID, but each has its own
    // smoothing buffer. Only a stream change schedules a transition AU.
    const bool transition = stream_ && *stream_ != asset.xll_stream_id;
    if (transition || changes_asset(asset.index)) *this = {};
    stream_ = asset.xll_stream_id;
    asset_id_ = asset.index;

    auto incoming = exss.subspan(component.byte_offset, component.byte_count);
    auto offset = component.sync_offset;
    if (!synced_) {
        // A cold seek can land in the tail of an earlier lossless frame.
        if (!component.sync_present) return {{}, transition};
        incoming = incoming.subspan(offset);
        offset = 0;
        synced_ = true;
        delay_ = asset.xll_delay_frames;
    }
    if (component.sync_present) capacity_ = asset.xll_buffer_bytes;

    if (consumed_) {
        queue_.erase(queue_.begin(), queue_.begin() + consumed_);
        partial_ -= consumed_;
        consumed_ = 0;
    }

    // Ordinary one-to-one ExSS packets retain their original byte coordinates.
    if (!delay_ && queue_.empty() && component.sync_present &&
        !component.sync_offset && component.byte_count == asset.xll.byte_count) {
        asset.xll_delay_frames = 0;
        return {transition ? Bytes{} : exss, transition};
    }

    // Only the remainder after consuming this AU counts against the
    // smoothing budget. ExSS bounds the incoming contribution separately.
    const auto before = queue_.size();
    queue_.insert(queue_.end(), incoming.begin(), incoming.end());
    const Bytes bytes(queue_);
    // Follow declared frame lengths, never search coded audio for sync.
    // partial_ is the start of the one still incomplete frame, or the end.
    const auto expected = before + (component.sync_present ? offset : incoming.size());
    auto first_sync = bytes.size();
    while (partial_ < bytes.size()) {
        if (partial_ >= before && first_sync == bytes.size()) first_sync = partial_;
        const auto rest = bytes.subspan(partial_);
        if (rest.size() < 4) break;
        DtsHdComponent probe;
        const auto frame = xll::inspect_buffered(rest, probe, asset.one_to_one);
        if (!frame.byte_count || frame.byte_count > rest.size()) break;
        partial_ += static_cast<std::size_t>(frame.byte_count);
    }
    if (first_sync != expected) throw "invalid_dts_xll_sync_offset"sv;
    if (delay_) {
        --delay_;
    } else {
        if (!partial_) throw "truncated_dts_xll_frame"sv;
        asset.xll = xll::inspect_buffered(bytes, component, asset.one_to_one);
        consumed_ = component.byte_count = static_cast<std::size_t>(asset.xll.byte_count);
        asset.xll_delay_frames = 0;
    }
    if (bytes.size() - consumed_ > capacity_) throw "dts_xll_buffer_capacity"sv;
    return {transition ? Bytes{} : bytes.first(consumed_), transition};
}
} // namespace ooa::dts
