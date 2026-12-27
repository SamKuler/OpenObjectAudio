// SPDX-License-Identifier: Apache-2.0
#include "lbr.hpp"
#include "lbr_clock.hpp"
#include "lbr_frame.hpp"
#include "lbr_lfe.hpp"
#include "lbr_residual.hpp"
#include "lbr_synthesis.hpp"
#include "lbr_tones.hpp"
#include "speaker_masks.hpp"

#include <algorithm>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using lbr::Bytes;
using Failure = DtsDecodeFailure;

struct Config {
    unsigned rate{}, groups{}, bits{};
    LbrClock clock;
    bool stereo_downmix{}, multichannel{};
    bool operator==(const Config&) const = default;
};

// ETSI TS 102 114 Tables 9-1..7 and 9-11.
Config initialization(const lbr::Initialization& init) {
    const auto rate = init.rate, groups = init.groups, flags = init.flags;
    if (!rate) throw "invalid_dts_lbr_rate"sv;
    if ((init.version >> 8) != 8) throw "unsupported_dts_lbr_version"sv;
    const auto clock = lbr_clock(rate, flags);
    if (!clock.frames) throw "unsupported_dts_lbr_bandlimit"sv;
    if ((flags & 0x60) == 0x60) throw "unsupported_dts_lbr_multichannel_downmix"sv;
    if ((groups & 0x1000) || !(groups & 7)) throw "unsupported_dts_lbr_speakers"sv;
    if (bool(flags & 2) != bool(groups & 8)) throw "invalid_dts_lbr_lfe_flag"sv;
    return {rate, groups, flags & 1 ? 24u : 16u, clock, bool(flags & 0x20), bool(flags & 0x40)};
}

} // namespace

struct LbrDecoder::State {
    HdLayout layout;
    Config config;
    unsigned bitrate{};
    lbr::Tones tones;
    lbr::Residual residual;
    lbr::Lfe subwoofer;
    std::vector<lbr::Synthesis> filters;

    DtsPcmResult render(const DtsAccessUnitResult& unit, Bytes data, std::size_t header, lbr::Mix mix,
                        const LbrOrder& order, std::optional<unsigned> lfe_bits) {
        if (header == 16) {
            const auto init = lbr::read_initialization(data.first<16>());
            const auto next = initialization(init);
            if (config.rate && config != next) throw "unsupported_dts_lbr_config_change"sv;
            if (!config.rate) order.validate(next.groups, next.multichannel, mix);
            config = next;
            // Tables 9-13 and 9-20. A new original bitrate updates Grid3
            // detail for this and following AUs without resetting history.
            bitrate = init.original_bitrate;
        } else if (!config.rate) {
            throw "unsupported_dts_lbr_missing_init"sv;
        }
        const auto [rate, groups, bits, clock, stereo_downmix, multichannel] = config;
        const auto [frames, coded_frames] = clock;
        const auto channels = exss_speaker_count(groups);
        const bool have_lfe = groups & 8;
        const auto full = channels - have_lfe;
        if (!layout.matches(unit, frames, rate) || layout.rate != rate || bits > layout.bits ||
            layout.channels != channels || (layout.groups && groups != layout.groups))
            throw "invalid_dts_lbr_layout"sv;
        // A known LFE predictor width only affects this substream's ADPCM.
        // The ExSS precision ceiling and the declared programme stay intact.
        if (lfe_bits && (!have_lfe || *lfe_bits > layout.bits))
            throw "unsupported_dts_lbr_lfe_precision"sv;

        // TS 102 114 §9.6.6.2. The first pair is also an independent
        // stereo presentation. Keep the coded width for the shared syntax.
        const bool stereo = mix == lbr::Mix::embedded_stereo;
        if (stereo && !stereo_downmix) throw "unsupported_dts_lbr_missing_stereo_downmix"sv;
        const auto coded = full + (stereo_downmix ? 2u : 0u);
        // Table 9-17 defines tonal indices through channel 9. Only
        // original output needs the speaker order of the complete bed.
        if (coded > 10 || (mix == lbr::Mix::original && order.source.empty() && (groups & ~0xfu)))
            throw "unsupported_dts_lbr_speakers"sv;
        auto chunks = lbr::frame_chunks(data.subspan(header), (coded + 1) / 2);
        if (have_lfe != !chunks[10].empty()) throw "invalid_dts_lbr_lfe_chunk"sv;
        if ((stereo_downmix || multichannel) != !chunks[11].empty()) throw "invalid_dts_lbr_downmix_chunk"sv;
        lbr::DownmixCoefficients ecs;
        if (multichannel) {
            ecs = lbr::read_downmix_coefficients(chunks[11], {.groups = groups, .flags = have_lfe ? 2u : 0u});
            chunks[11] = {}; // Coefficients, no stereo quarter replacements.
        }
        const auto first = stereo ? 0u : coded - full;
        const auto mains = stereo ? 2u : full;
        const bool six = multichannel && mix == lbr::Mix::original;
        const auto outputs = stereo ? 2u : six ? 6u : channels;
        std::vector<float> lines(coded_frames * (first + mains)), bands(lines.size());
        const auto layers = stereo ? lbr::Mix::embedded_stereo : lbr::Mix::original;
        tones.decode(chunks, coded, lines, layers);
        residual.decode(chunks, coded, rate, bitrate, bands, clock, layers);
        filters.resize(mains);
        std::vector<float> pcm(frames * (stereo ? 2u : channels));
        for (unsigned i = 0; i < mains; ++i) {
            const auto offset = (first + i) * coded_frames;
            filters[i].process(std::span(lines).subspan(offset, coded_frames),
                               std::span(bands).subspan(offset, coded_frames),
                               std::span(pcm).subspan(i * frames, frames));
        }
        if (!stereo && have_lfe) subwoofer.decode(chunks[10], lfe_bits.value_or(bits), std::span(pcm).last(frames));
        if (mix == lbr::Mix::ecs_v1) order.undo_ecs(pcm, frames, ecs);

        using enum SpeakerRole;
        DtsPcmResult result;
        result.profile = DtsPcmProfile::express;
        result.frames = frames;
        result.sample_rate = rate;
        result.channels = outputs;
        result.pcm.resize(frames * outputs);
        const auto emit = [&](unsigned source, SpeakerRole role) {
            const auto dest = result.speakers.size();
            result.speakers.push_back(role);
            for (unsigned t = 0; t < frames; ++t)
                result.pcm[t * outputs + dest] = pcm[source * frames + t];
        };
        if (mix == lbr::Mix::coded) {
            for (unsigned i = 0; i < full; ++i) emit(i, custom);
            if (have_lfe) emit(full, SpeakerRole::lfe);
            return result;
        }
        if (stereo) {
            emit(0, front_left);
            emit(1, front_right);
            return result;
        }
        if (!order.source.empty()) {
            for (auto speaker : hd_speakers) {
                if (have_lfe && speaker.role == SpeakerRole::lfe) emit(full, speaker.role);
                const auto pos = std::ranges::find(order.source, speaker.role);
                if (pos != order.source.end()) emit(static_cast<unsigned>(pos - order.source.begin()), speaker.role);
            }
            return result;
        }
        // The known original order is front pair, surround pair, then
        // any unpaired centre. LFE is carried separately.
        if (groups & 2) {
            emit(0, front_left);
            emit(1, front_right);
        }
        if (groups & 1) emit(full - 1, centre);
        if (have_lfe) emit(full, SpeakerRole::lfe);
        if (groups & 4) {
            const auto surround = groups & 2 ? 2u : 0u;
            emit(surround, surround_left);
            emit(surround + 1, surround_right);
        }
        return result;
    }
};

LbrDecoder::LbrDecoder(std::optional<unsigned> presentation, lbr::Mix mix, LbrOrder order,
                       std::optional<unsigned> lfe_bits)
    : selection_{presentation}, mix_(mix), order_(std::move(order)), lfe_bits_(lfe_bits) {}
LbrDecoder::~LbrDecoder() = default;
LbrDecoder::LbrDecoder(const LbrDecoder& other)
    : selection_(other.selection_), mix_(other.mix_), order_(other.order_), lfe_bits_(other.lfe_bits_),
      state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr),
      failed_(other.failed_) {}

bool LbrDecoder::embedded_six() const noexcept {
    return state_ && state_->config.multichannel && mix_ == lbr::Mix::original;
}

void LbrDecoder::reset() noexcept {
    state_.reset();
    selection_ = {selection_.presentation};
    failed_ = false;
}

DtsPcmResult LbrDecoder::decode(Bytes bytes) {
    if (failed_) return {.error = "DTS Express decoder requires reset", .failure = Failure::backend};
    failed_ = true;
    auto unit = selection_.read(bytes);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    if (const auto error = selection_.apply(unit, bytes); !error.empty())
        return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt};
    return decode_asset(unit, bytes, false);
}

DtsPcmResult LbrDecoder::decode_asset(const DtsAccessUnitResult& unit, Bytes bytes, bool) {
    const auto& selected = unit.asset();
    if (unit.has_core() || selected.component_mask != static_cast<unsigned>(DtsHdComponentKind::lbr) ||
        (!unit.asset_slot && (selected.index || (unit.hd.static_fields && unit.hd.presentations[0].asset_masks[0] != 1))))
        return {.error = "expected one standalone LBR component", .failure = Failure::unsupported};

    if (!state_) state_ = std::make_unique<State>();
    if (const auto error = state_->layout.configure(unit.hd, selected); !error.empty())
        return {.error = error, .failure = Failure::unsupported};
    const auto& component = selected.components[0];
    try {
        auto result = state_->render(unit, bytes.subspan(unit.exss_offset + component.byte_offset, component.byte_count),
                                     component.header_bytes, mix_, order_, lfe_bits_);
        failed_ = false;
        return result;
    } catch (std::string_view error) {
        return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt,
                .error_offset = unit.exss_offset + component.byte_offset};
    }
}

} // namespace ooa::dts
