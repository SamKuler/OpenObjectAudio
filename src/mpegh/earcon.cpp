// SPDX-License-Identifier: Apache-2.0
#include <ooa/mpegh_earcon.hpp>

#include <ooa/bit_reader.hpp>

namespace ooa {
namespace {
using namespace std::string_view_literals;
using Pair = std::array<unsigned, 2>;

constexpr Pair speakers(unsigned channels) {
    return channels == 1 ? Pair{2, 0} : Pair{0, 1}; // Centre or left/right, ATSC Table A.6.1.
}

// ISO/IEC 23008-3, clause 28.2. ByteAlign() follows the whole payload.
class Payload {
    BitReader bits;

public:
    explicit Payload(const MhasPacket& packet) : bits(packet.payload) {}

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated MPEG-H earcon field"sv;
        return static_cast<unsigned>(value);
    }

    void end() const {
        if (bits.remaining_bits() >= 8) throw "trailing MPEG-H earcon data"sv;
    }

    void signal_ids(unsigned channels, const Pair& ids) {
        for (unsigned i = 0; i < channels; ++i)
            if (read(7) != ids[i]) throw "unsupported MPEG-H earcon signal order"sv;
    }

    void samples(MpeghEarconPcm& pcm, bool extract) {
        pcm.frames = read(16); // pcmVarFrameSize, per signal.
        const auto count = pcm.frames * pcm.channels;
        // Dropping the partial byte accounts for the trailing alignment bits.
        if (!count || bits.remaining_bits() / 8 != 2 * count)
            throw "invalid MPEG-H earcon PCM length"sv;
        if (!extract) return;
        pcm.samples.resize(count);
        for (auto& sample : pcm.samples) sample = static_cast<std::int16_t>(read(16));
    }
};
} // namespace

std::string_view MpeghEarcons::validate(const MhasPacket& packet, std::uint64_t offset) {
    return push(packet, offset, false).error;
}

MpeghEarconEvent MpeghEarcons::push(const MhasPacket& packet, std::uint64_t offset, bool extract) try {
    if (packet.type == 2 && packet.label <= 16) {
        if (stage_ != Stage::info) return {.error = "main frame interrupts MPEG-H earcon"};
        pcm_since_main_ = false;
    }
    if (packet.label != 2049) return {};

    Payload payload(packet);
    switch (packet.type) {
    case 19: { // PACTYP_EARCON
        if (stage_ != Stage::info || pcm_since_main_) return {.error = "unexpected MPEG-H earcon"};
        const auto channels = payload.read(7) + 1;
        if (channels > 2) return {.error = "unsupported MPEG-H earcon channel count"};
        Pair ids{};
        for (unsigned i = 0; i < channels; ++i) {
            if (!payload.read(1)) return {.error = "dependent MPEG-H earcon"};
            ids[i] = payload.read(7);
            // Active PCM, CICP position, no per-earcon gain or text label.
            if (payload.read(4) != 5 || !payload.read(1) || payload.read(2) != 0 ||
                payload.read(7) != speakers(channels)[i] || payload.read(2) != 0)
                return {.error = "unsupported MPEG-H earcon description"};
        }
        payload.end();
        if (channels == 2 && ids[0] == ids[1]) return {.error = "duplicate MPEG-H earcon ID"};
        if (gain_ && (channels != channels_ || ids != ids_))
            return {.error = "MPEG-H earcon description changed within sequence"};
        channels_ = channels;
        ids_ = ids;
        info_offset_ = offset;
        stage_ = Stage::config;
        break;
    }
    case 20: { // PACTYP_PCMCONFIG
        if (stage_ != Stage::config) return {.error = "unexpected MPEG-H earcon configuration"};
        if (payload.read(7) + 1 != channels_ || payload.read(1) || payload.read(5) != 3 ||
            payload.read(3) != 0 || payload.read(3) != 6)
            return {.error = "unsupported MPEG-H earcon PCM format"};
        payload.signal_ids(channels_, ids_);
        Gain gain{payload.read(8), payload.read(2)};
        if (gain.mode == 3) return {.error = "unsupported MPEG-H earcon attenuation"};
        if (gain.mode == 1) gain.attenuation = payload.read(8);
        payload.end();
        if (gain_ && *gain_ != gain) return {.error = "MPEG-H earcon configuration changed within sequence"};
        gain_ = gain;
        config_offset_ = offset;
        stage_ = Stage::data;
        break;
    }
    case 17: // A.6 end marker: active, from end, zero truncated samples.
        if (stage_ != Stage::data || payload.read(16) != 0x8000)
            return {.error = "invalid MPEG-H earcon end marker"};
        payload.end();
        stage_ = Stage::last_data;
        break;
    case 21: { // PACTYP_PCMDATA
        if (stage_ != Stage::data && stage_ != Stage::last_data)
            return {.error = "MPEG-H earcon PCM without configuration"};
        if (payload.read(7) + 1 != channels_) return {.error = "MPEG-H earcon signal count mismatch"};
        payload.signal_ids(channels_, ids_);
        MpeghEarconEvent event;
        auto& pcm = event.pcm.emplace();
        pcm.channels = channels_;
        pcm.signal_ids = ids_;
        pcm.speakers = speakers(channels_);
        pcm.loudness_code = gain_->loudness;
        if (gain_->mode == 1) pcm.attenuation_code = gain_->attenuation;
        if (gain_->mode == 2) pcm.attenuation_code = payload.read(8);
        pcm.last = stage_ == Stage::last_data;
        pcm.info_offset = info_offset_;
        pcm.config_offset = config_offset_;
        pcm.data_offset = offset;
        payload.samples(pcm, extract);
        if (pcm.last) gain_.reset();
        pcm_since_main_ = true;
        stage_ = Stage::info;
        return event;
    }
    }
    return {};
} catch (std::string_view error) {
    return {.error = error};
}

std::string_view MpeghEarcons::finish_frame() const noexcept {
    if (stage_ != Stage::info) return "incomplete MPEG-H earcon frame";
    return {};
}

std::string_view MpeghEarcons::finish() const noexcept {
    if (const auto error = finish_frame(); !error.empty()) return error;
    if (gain_) return "missing MPEG-H earcon end marker";
    return {};
}
} // namespace ooa
