// SPDX-License-Identifier: Apache-2.0
#include <ooa/mpegh_td.hpp>

#include <array>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <impeghd_api.h>
#include <impeghd_memory_standards.h>

namespace ooa::mpegh {
namespace {

bool supported(const MpeghConfig& c) {
    if (c.profile_level != 0x0b || c.sample_rate != 32000 || c.frame_length_index != 1 ||
        c.receiver_delay_compensation || c.groups.size() != 1 || c.groups.front().type ||
        c.groups.front().layout || c.channel_elements.size() != 1 || c.element_lengths ||
        !c.config_extensions.empty()) return false;

    const auto& element = c.channel_elements.front();
    using Type = MpeghChannelElement::Type;
    if (!((c.reference_layout.cicp == 1 && element.type == Type::single) ||
          (c.reference_layout.cicp == 2 && element.type == Type::pair))) return false;
    if (!element.plain && !element.full_band_lpd_only) return false;

    // The mode bits must immediately follow usacIndependencyFlag.
    return c.element_extensions.empty() ||
           (c.element_extensions.size() == 1 && c.fill_elements.size() == 1 &&
            c.fill_elements.front().preceding_elements == 1);
}

} // namespace

struct TdDecoder::State {
    ia_input_config input{};
    ia_output_config output{};
    std::array<float, 1536 * 2> samples{};
    unsigned channels{};
    bool started{};

    ~State() { ia_mpegh_dec_delete(&output); }

    void load(std::span<const std::uint8_t> bytes) {
        input.num_inp_bytes = static_cast<WORD32>(bytes.size());
        std::memcpy(output.mem_info_table[IA_MEMTYPE_INPUT].mem_ptr, bytes.data(), bytes.size());
    }
};

TdDecoder::TdDecoder(Clock clock) : clock_(clock) {}
TdDecoder::~TdDecoder() = default;

unsigned TdDecoder::channels() const noexcept { return state_ ? state_->channels : 0; }

std::string_view TdDecoder::configure(std::span<const std::uint8_t> bytes) {
    state_.reset();
    const auto event = inspect_mpegh_config(bytes);
    if (!event.error.empty()) return event.error;
    const auto& c = *event.config;
    if (!supported(c)) return "unsupported MPEG-H TD configuration";
    if (bytes.back() & ((1u << (bytes.size() * 8 - c.syntax_bits)) - 1))
        return "invalid MPEG-H configuration padding";

    auto state = std::make_unique<State>();
    state->channels = c.groups.front().signals;
    auto& in = state->input;
    auto& out = state->output;
    in.ui_raw_flag = 1;
    in.ui_pcm_wd_sz = 24;
    in.i_preset_id = -1;
    if (clock_ == Clock::playback) {
        in.enable_resamp = 1;
        in.out_samp_freq = sample_rate();
    }
    out.malloc_mpegh = [](UWORD32 size, UWORD32 alignment) {
        return std::malloc(static_cast<std::size_t>(size) + alignment);
    };
    out.free_mpegh = std::free;
    if (ia_mpegh_dec_create(&in, &out)) return "MPEG-H TD backend allocation failed";
    state->load(bytes);
    if (ia_mpegh_dec_init(out.pv_ia_process_api_obj, &in, &out) || !out.ui_init_done ||
        out.i_bytes_consumed != in.num_inp_bytes || out.i_samp_freq != static_cast<int>(sample_rate()) ||
        out.i_num_chan != static_cast<int>(state->channels))
        return "MPEG-H TD backend rejected configuration";
    state_ = std::move(state);
    return {};
}

TdBlock TdDecoder::decode(std::span<const std::uint8_t> frame, MpeghTruncation trim) {
    if (!state_) return {"MPEG-H TD requires a configuration"};
    // The backend mutates prediction history as it reads. Only a complete
    // decode can publish this history to the next access unit.
    auto state = std::move(state_);
    auto& out = state->output;
    if (frame.empty() || frame.size() > out.ui_inp_buf_size) return {"invalid MPEG-H TD access unit size"};
    if (!state->started && !(frame.front() & 0x80)) return {"dependent MPEG-H TD entry point"};
    unsigned skip = trim.active ? trim.samples : 0;
    if (skip > 1536) return {"MPEG-H truncation exceeds frame"};
    if (clock_ == Clock::core) {
        if (skip % 3) return {"MPEG-H truncation requires 48 kHz output"};
        skip = skip / 3 * 2;
    }
    state->load(frame);
    const auto error = ia_mpegh_dec_execute(out.pv_ia_process_api_obj, &state->input, &out);
    if (error) return {"MPEG-H TD backend rejected access unit", error};
    const auto count = frame_samples() * state->channels;
    if (out.i_bytes_consumed != state->input.num_inp_bytes ||
        out.num_out_bytes != static_cast<int>(3 * count))
        return {"incomplete MPEG-H TD access unit"};

    // Keep the complete predictor and resampler histories even when the
    // 48 kHz truncation interval removes an entire access unit.
    const auto* pcm = static_cast<const std::uint8_t*>(out.mem_info_table[IA_MEMTYPE_OUTPUT].mem_ptr);
    const auto first = trim.from_begin ? skip * state->channels : 0;
    const auto retained = count - skip * state->channels;
    for (unsigned i = 0; i < retained; ++i) {
        const auto* s = pcm + 3 * (first + i);
        const int value = s[0] | (s[1] << 8) | (s[2] << 16);
        state->samples[i] = static_cast<float>((value ^ 0x800000) - 0x800000) / 8388608.f;
    }
    unsigned mask{};
    for (unsigned i = 0; i < state->channels; ++i)
        if (frame.front() & (0x40 >> i)) mask |= 1u << i;
    state->started = true;
    state_ = std::move(state);
    return {.td_mask = mask, .pcm = std::span(state_->samples).first(retained)};
}

} // namespace ooa::mpegh
