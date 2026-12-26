// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "asf_decoder.hpp"
#include "frame_clock.hpp"

#include <deque>
#include <optional>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

// A version-1 presentation with a main and an associated audio channel
// group: presentation_config 2, or 5 with one main-type and one
// associated-type content classifier (Part 2 tables 53 and 54). Each group
// has one local audio substream at a common sample rate. Both groups are
// decoded on every frame, so a mode change keeps both histories. The output
// uses the combined presentation layout and order (pres_ch_mode,
// §6.3.3.1.27) and mixes after the group gains of §4.8.4, the main scaling
// and user gain of §4.8.3.17 and the mono panning of §5.10.2.3.
class AssociatedMix {
public:
    AssociatedMix();
    enum class Mode : unsigned char { main, associated, combined };

    // Part 2 table 56, in the channel order shared by mixing and export.
    enum class Label : unsigned char { L, R, C, Ls, Rs, LFE, Lb, Rb, Lw, Rw, Tfl, Tfr };
    [[nodiscard]] static std::vector<Label> labels(unsigned channel_mode);

    struct Result {
        std::string_view error{};
        std::vector<float> pcm{}; // Interleaved in the presentation layout. Empty during priming.
        // Metadata of the completed input codec frame, valid when !assembling().
        // Dialogue and EMDF cover both groups.
        InputMetadata input{};
        unsigned main_group{}, associated_group{}; // Positions in the presentation.
    };

    // Each transmission AU keeps its own mode and user gain, including
    // changes inside a codec frame. PCM leaves in whole codec frames.
    void set_mode(Mode mode) noexcept { mode_ = mode; }
    // g_assoc in [-inf, 0] dB. Larger values and NaN select 0 dB.
    void set_associated_gain_db(double db) noexcept;

    [[nodiscard]] Result decode(const AsfDecoder::Input& input, bool multichannel = true, bool seven_channel = true);
    [[nodiscard]] bool assembling() const noexcept { return main_.assembling(); }
    // Each call drains one resampler tail of both groups.
    [[nodiscard]] std::vector<float> finish();

    [[nodiscard]] unsigned channels() const noexcept { return static_cast<unsigned>(layout_.size()); }
    [[nodiscard]] unsigned channel_mode() const noexcept { return presentation_mode_; }
    [[nodiscard]] unsigned associated_channels() const noexcept { return associated_.channels(); }
    [[nodiscard]] unsigned sample_rate() const noexcept { return main_.sample_rate(); }
    [[nodiscard]] unsigned frame_rate_index() const noexcept { return main_.frame_rate_index(); }
    [[nodiscard]] unsigned transmission_index() const noexcept { return main_.transmission_index(); }
    [[nodiscard]] std::optional<unsigned> associated_classifier() const noexcept { return classifier_; }

    // Clockwise speaker angles of the horizontal-plane subset (table 33)
    // for a presentation channel mode. LFE and heights are absent.
    struct Speaker {
        unsigned channel;
        double degrees;
    };
    [[nodiscard]] static std::vector<Speaker> horizontal(unsigned channel_mode);
    // §5.10.2.3 gains of a mono signal at pan_associated degrees, one per
    // output channel of the presentation.
    [[nodiscard]] static std::vector<double> pan(unsigned channel_mode, double degrees);

private:
    struct Gains {
        unsigned start; // Sample offset in the codec frame.
        Mode mode;
        double user_gain;
        // Each speaker receives at most one signal from each group.
        struct Source { unsigned channel{}; double gain{}; };
        struct SpeakerMix { Source main, associated; };
        std::vector<SpeakerMix> speakers{};
    };
    using Envelope = std::vector<Gains>;
    void apply_metadata(Gains& gains, const InputMetadata& input) const;
    std::vector<float> mix(const Envelope& envelope, const std::vector<float>& main,
                           const std::vector<float>& associated) const;

    AsfDecoder main_, associated_;
    FrameClock clock_;
    unsigned frame_samples_{}, main_group_{}, associated_group_{};
    std::deque<Envelope> pending_; // One per codec frame through assembly and lookahead.
    unsigned presentation_mode_{};
    std::vector<Label> layout_;
    std::optional<unsigned> classifier_;
    Mode mode_{Mode::combined};
    double associated_gain_{1.0};
};

} // namespace ooa::ac4
