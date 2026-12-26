// SPDX-License-Identifier: Apache-2.0
#include "lbr_downmix.hpp"
#include "lbr.hpp"
#include "speaker_masks.hpp"

#include <bit>
#include <cmath>

namespace ooa::dts::lbr {

StereoDownmix::StereoDownmix(Bytes ecs, unsigned channels, unsigned bands) {
    if (ecs.empty()) return;

    // TS 102 114 V1.3.1 §9.4.10 gives the loop order for V1.6.1
    // Table 9-38: skip the mix pair, then visit [startSB, endSB).
    Bits bits(ecs);
    begin_ = bits.read(7);
    end_ = bits.read(7);
    if (channels <= 2 || begin_ > end_ || end_ > bands)
        throw std::string_view("invalid_dts_lbr_downmix_range");

    grid_.resize((channels - 2) * (end_ - begin_));
    for (auto& band : grid_)
        for (auto& source : band)
            if (bits.read(1)) source = 1 + bits.read(1);

    const auto padding = static_cast<unsigned>(bits.remaining());
    if (padding > 7 || bits.read(padding))
        throw std::string_view("invalid_dts_lbr_downmix_padding");
}

StereoDownmix::Sources StereoDownmix::sources(unsigned channel, unsigned band) const noexcept {
    if (channel < 2 || band < begin_ || band >= end_) return {};
    return grid_[(channel - 2) * (end_ - begin_) + band - begin_];
}

} // namespace ooa::dts::lbr

namespace ooa::dts {
using namespace std::string_view_literals;

void LbrOrder::validate(unsigned groups, bool multichannel, lbr::Mix mix) const {
    // §7.5.3. A 7.1 side/rear asset carries the six-channel mix in
    // L/R/C/Lss/Rss/LFE. Other six-channel mixes use Ls/Rs.
    const unsigned bed = groups == 0x84b ? 0x80b : 0xf;
    if (mix == lbr::Mix::ecs_v1) {
        if (!multichannel || (groups != 0x84b && groups != 0x4f))
            throw "unsupported_dts_lbr_ecs_layout"sv;
    } else if (multichannel && mix != lbr::Mix::coded) {
        if (source.empty() || groups == bed || (groups & bed) != bed)
            throw "unsupported_dts_lbr_multichannel_downmix"sv;
    }
    if (source.empty() && mix != lbr::Mix::ecs_v1) return;

    const auto mapped = [](std::span<const SpeakerRole> roles, unsigned allowed) {
        unsigned mask{};
        for (auto role : roles) {
            if (role == SpeakerRole::custom) continue;
            const auto speaker = hd_speaker(role);
            if (!(speaker.group & allowed) || (speaker.bit & mask)) throw "invalid_dts_lbr_order"sv;
            mask |= speaker.bit;
        }
        return static_cast<unsigned>(std::popcount(mask));
    };
    const auto target = (multichannel && mix == lbr::Mix::original ? bed : groups) & ~8u;
    if (source.size() != exss_speaker_count(groups & ~8u) ||
        mapped(source, target) != exss_speaker_count(target)) throw "invalid_dts_lbr_order"sv;
    if (mix == lbr::Mix::ecs_v1) mapped(contributors, bed & ~8u);
}

// OOA ECS v1 is an explicit inverse of D = s * (P + C * R).
// Table 9-38 supplies magnitudes. The caller binds both index spaces.
void LbrOrder::undo_ecs(std::span<float> pcm, unsigned frames, const lbr::DownmixCoefficients& ecs) const {
    if (ecs.per_channel) throw "unsupported_dts_lbr_ecs_per_channel"sv;
    const auto slot = [&](SpeakerRole role) {
        return static_cast<std::size_t>(std::ranges::find(source, role) - source.begin());
    };
    const auto destination = [&](unsigned index) {
        if (index >= contributors.size() || contributors[index] == SpeakerRole::custom)
            throw "unbound_dts_lbr_contributor"sv;
        return slot(contributors[index]);
    };
    const auto a = destination(ecs.contributor_a);
    const auto b = ecs.has_contributor_b ? destination(ecs.contributor_b) : source.size() + 1;
    const auto left = slot(SpeakerRole::rear_left), right = slot(SpeakerRole::rear_right);
    const auto scale = ecs.scaling.front();
    const auto inverse = scale ? std::pow(10.0, -lbr::downmix_gain_db(scale) / 20) : 1.0;
    std::array<double, 4> gain{};
    for (unsigned i = 0; i < gain.size(); ++i)
        if (ecs.contribution[i]) gain[i] = std::pow(10.0, lbr::downmix_gain_db(ecs.contribution[i]) / 20);
    // The common scale covers the six mixed channels, including LFE.
    for (std::size_t ch = 0; ch <= source.size(); ++ch) {
        if (ch == left || ch == right) continue;
        auto out = pcm.subspan(ch * frames, frames);
        for (unsigned t = 0; t < frames; ++t) {
            double value = inverse * out[t];
            if (ch == a) value -= gain[0] * pcm[left * frames + t] + gain[1] * pcm[right * frames + t];
            if (ch == b) value -= gain[2] * pcm[left * frames + t] + gain[3] * pcm[right * frames + t];
            out[t] = static_cast<float>(value);
        }
    }
}

} // namespace ooa::dts
