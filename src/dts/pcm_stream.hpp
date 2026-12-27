// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "coded_input.hpp"
#include "xll_bed.hpp"

#include <type_traits>

namespace ooa::dts {

// One serial decoder per presentation. A PCM block can span several
// access units, or arrive only at EOF after an internal FIR drains.
template<class Decoder>
class PcmStream {
    using Kind = FileError::Kind;
    CodedInput& input_;
    Decoder& decoder_;
    std::uint64_t preroll_, core_origin_{};
    bool ended_{};

    [[noreturn]] static void fail(std::uint64_t origin, const DtsPcmResult& block) {
        using enum DtsDecodeFailure;
        Kind kind = Kind::corrupt;
        switch (block.failure) {
        case unsupported:
        case unsupported_heights: kind = Kind::unsupported; break;
        case backend: kind = Kind::backend; break;
        case allocation: kind = Kind::allocation; break;
        default: kind = framing_kind(block.error); break;
        }
        throw FileError(origin, block.error, kind);
    }

    void accept(const DtsPcmResult& block) {
        if (!units) {
            rate = block.sample_rate;
            roles = block.speakers;
        } else if (rate != block.sample_rate || roles != block.speakers) {
            throw FileError(input_.offset, "PCM format changed", Kind::unsupported);
        }
        frames += block.frames;
        if constexpr (requires { decoder_.drc_report(); }) {
            mix_assets |= decoder_.asset_mask();
            mix_lookahead = std::max(mix_lookahead, decoder_.lookahead_samples());
        }
        if constexpr (requires { decoder_.exss_core_aus(); }) units += std::max(1u, decoder_.exss_core_aus());
        else ++units;
    }

    DtsPcmResult finish() {
        ended_ = true;
        if constexpr (requires { decoder_.pending_core_aus(); })
            if (decoder_.pending_core_aus()) throw FileError(input_.offset, "truncated_dts_exss_core", Kind::truncated);
        DtsPcmResult block;
        if constexpr (requires { decoder_.finish(); }) {
            if (decoder_.holding()) {
                block = decoder_.finish();
                if (!block.error.empty()) fail(input_.offset, block);
            }
        }
        // A held mix may still contain an XLL asset waiting for its first frame.
        if constexpr (requires { decoder_.missing_xll(); })
            if (decoder_.missing_xll()) throw FileError(input_.offset, "truncated_dts_xll_initial_delay", Kind::truncated);
        if (block) accept(block);
        else if (!units)
            throw FileError(input_.offset, "preroll leaves no audio to decode", Kind::invalid_argument);
        return block;
    }

public:
    std::uint64_t units{}, frames{};
    unsigned rate{}, mix_assets{}, mix_lookahead{};
    std::vector<SpeakerRole> roles;

    PcmStream(CodedInput& input, Decoder& decoder, std::uint64_t preroll = 0)
        : input_(input), decoder_(decoder), preroll_(preroll) {}

    bool ended() const { return ended_; }

    DtsPcmResult pull() {
        if (ended_) return {};
        while (input_.next()) {
            const auto size = input_.parse([&](auto bytes, bool end) {
                if constexpr (requires { decoder_.selection(); }) return decoder_.selection().probe(bytes, end);
                else return inspect_programmes(bytes, end);
            }).consumed_bytes;
            const auto au = input_.view().first(size);
            const bool warming = preroll_ != 0;
            if constexpr (requires { decoder_.pending_core_aus(); })
                if (!decoder_.pending_core_aus(warming)) core_origin_ = input_.offset;

            DtsPcmResult block;
            if (!warming) block = decoder_.decode(au);
            else if constexpr (std::is_same_v<Decoder, XllBedDecoder>) block.error = decoder_.preroll(au);
            else if constexpr (requires { decoder_.decode(au, true); }) block = decoder_.decode(au, true);
            else block = decoder_.decode(au);

            bool waiting = warming;
            if constexpr (requires { decoder_.pending_core_aus(); }) waiting = waiting || decoder_.pending_core_aus();
            if constexpr (requires { decoder_.holding(); }) waiting = waiting || (!block && decoder_.holding());
            if (!block.error.empty() || (!waiting && !block)) {
                // Component errors belong to this AU. A reassembled Core
                // without a component offset started in its first AU.
                auto origin = input_.offset + block.error_offset;
                if constexpr (requires { decoder_.pending_core_aus(); })
                    if (!block.error_offset && !decoder_.pending_core_aus()) origin = core_origin_;
                fail(origin, block);
            }
            if (!waiting) accept(block);
            input_.advance(size);
            if (warming) --preroll_;
            if (!waiting) return block;
        }
        return finish();
    }
};

} // namespace ooa::dts
