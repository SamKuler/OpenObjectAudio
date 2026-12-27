// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace ooa {

// The configuration owns its ID list or selectable presentation ordinal.
// The optional adjustment span is borrowed until dts_create returns.
inline ooa_dts_config dts_uhd_config(std::span<const std::uint8_t> object_ids = {},
                                     std::uint32_t source_index = 0, std::uint32_t scale = 0,
                                     std::optional<std::uint32_t> presentation = std::nullopt,
                                     std::uint32_t new_points = 0, std::uint32_t bed_order = 0,
                                     std::span<const ooa_dts_uhd_adjustment> adjustments = {}) {
    ooa_dts_config input{};
    input.struct_size = sizeof(input);
    input.presentation = OOA_DTS_UHD_OBJECTS;
    input.input_mode = OOA_ACCESS_UNIT;
    input.required_flags = source_index | scale | new_points | bed_order;
    if (!adjustments.empty()) {
        if (adjustments.size() > 224) throw std::invalid_argument("too many DTS-UHD adjustments");
        input.required_flags |= OOA_DTS_UHD_ADJUSTMENTS;
        input.uhd_adjustments = {adjustments.data(), static_cast<std::uint32_t>(adjustments.size()),
                                 sizeof(ooa_dts_uhd_adjustment)};
    }
    if (presentation) {
        input.required_flags |= OOA_DTS_SELECT_UHD_PRESENTATION;
        input.uhd_presentation = *presentation;
    }
    if (!object_ids.empty()) {
        if (object_ids.size() > OOA_DTS_MAX_OBJECT_IDS)
            throw std::invalid_argument("too many DTS-UHD object IDs");
        input.required_flags |= OOA_DTS_SELECT_OBJECTS;
        input.object_count = static_cast<std::uint32_t>(object_ids.size());
        std::copy(object_ids.begin(), object_ids.end(), input.object_ids);
    }
    return input;
}

namespace detail {

struct DtsUhdSeekCost { std::uint64_t preroll_frames, bytes_read; };
struct DtsHdSeekCost { std::uint64_t preroll_frames, bytes_read, decoder_preroll_frames; };

// Each position target depends on the static ExSS fields in force at its AU.
// Store that starting packet directly, including across later static headers.
struct DtsHdHistory {
    std::size_t last_static{};
    std::array<std::optional<std::size_t>, 5> positions{};
    bool d4{};

    std::size_t append(std::size_t packet, const ooa_dts_info& info) {
        if (info.hd_au_flags & OOA_DTS_HD_STATIC_FIELDS) last_static = packet;
        const bool independent = info.hd_declarations == 5;
        // D1 pairs end on coded rows. D4 points keep independent targets
        // across coded rows, until a change of declaration family.
        if (d4 != independent || (!independent && !info.hd_position_mask)) positions = {};
        d4 = independent;
        auto first = last_static;
        for (std::size_t i = 0; i < positions.size(); ++i) {
            if (positions[i]) first = std::min(first, *positions[i]);
            if (info.hd_position_mask & (1u << i)) positions[i] = last_static;
        }
        return first;
    }
};

// Worker-side index over complete immutable AUs in decode order. The caller
// owns the byte source; both range and checkpoint positions count PCM frames
// from its first indexed AU, before container edits. Use serial calls.
template<bool Hd>
class DtsSeekIndex {
    using Reader = std::unique_ptr<ooa_dts_reader, decltype(ooa_api_v1::dts_destroy)>;
    using Renderer = std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)>;
    struct Worker {
        Reader reader{nullptr, nullptr};
        Renderer renderer{nullptr, nullptr};
    };
    struct Packet { std::uint64_t offset; std::uint32_t size; bool residual{}; };
    struct Restart {
        std::size_t packet;
        std::int64_t sample;
        std::uint64_t byte;
    };
    struct Point {
        std::uint64_t frame;
        std::size_t packet;
        Worker worker;
        Restart restart{};
    };
    struct UhdRows {
        std::vector<ooa_dts_uhd_object> objects;
        std::vector<ooa_dts_uhd_static_metadata> metadata;

        // Rebind each array to an owned copy of the known entry prefixes.
        template<class T> static void copy(ooa_array& rows, std::vector<T>& dst) {
            dst.resize(rows.count);
            auto* src = static_cast<const std::byte*>(rows.data);
            for (auto& row : dst) {
                std::memcpy(&row, src, sizeof(row));
                row.struct_size = sizeof(row);
                src += rows.stride;
            }
            rows = dst.empty() ? ooa_array{} : ooa_array{dst.data(), rows.count, sizeof(T)};
        }
    };
    struct Scratch {
        std::vector<float> pcm;
        UhdRows rows;
        std::vector<float*> planes;
        std::vector<std::uint32_t> strides;

        ooa_audio_buffer prepare(std::uint32_t frames, std::uint32_t channels) {
            pcm.resize(std::size_t(frames) * channels);
            planes.resize(channels);
            strides.assign(channels, channels);
            for (std::uint32_t c = 0; c < channels; ++c) planes[c] = pcm.data() + c;
            return {sizeof(ooa_audio_buffer), channels, frames, planes.data(), strides.data()};
        }
    };

protected:
    DtsSeekIndex(ooa_render_config config, const ooa_dts_config& input,
                 std::uint64_t interval, std::size_t max_checkpoints)
        : DtsSeekIndex(config, input, interval, max_checkpoints, [](unsigned minor, ooa_api_v1& api) {
            return ooa_get_api(1, minor, sizeof(api), &api);
        }) {}

    template<class Bind>
    DtsSeekIndex(ooa_render_config config, const ooa_dts_config& input,
                 std::uint64_t interval, std::size_t max_checkpoints, Bind bind)
        : input_(input), interval_(interval), limit_(max_checkpoints), rate_(config.sample_rate) {
        if (!interval || !max_checkpoints || config.profile != OOA_SCENE_PROFILE)
            throw std::invalid_argument("expected a scene target and positive checkpoint settings");
        if (input.struct_size < offsetof(ooa_dts_config, source_byte_offset) + sizeof(input.source_byte_offset) ||
            input.input_mode != OOA_ACCESS_UNIT)
            throw std::invalid_argument("expected DTS access units and reader origins");
        unsigned minor = 10;
        if constexpr (!Hd) {
            if (input.presentation == OOA_DTS_NATIVE_ACE_V1) {
                minor = input.required_flags & OOA_DTS_ACE_ENVELOPE_V1 ? 98 :
                        input.required_flags & OOA_DTS_ACE_CHANNEL_MASK ? 81 :
                        input.required_flags & OOA_DTS_UHD_BED_MASK_ORDER ? 67 : 23;
                if (rate_ != 48000 && (rate_ != 44100 || config.layout == OOA_BINAURAL))
                    throw std::invalid_argument("expected 44.1 or 48 kHz ACE, 48 kHz for binaural");
            } else if (input.presentation != OOA_DTS_UHD_OBJECTS) {
                throw std::invalid_argument("expected DTS-UHD objects or native ACE");
            } else if (input.required_flags & OOA_DTS_UHD_ADJUSTMENTS) minor = 36;
            else if (input.required_flags & OOA_DTS_UHD_BED_MASK_ORDER) minor = 31;
            else if (input.required_flags & (OOA_DTS_UHD_NEW_POINT_DEFAULTS | OOA_DTS_UHD_NEW_POINT_START)) minor = 29;
            else if (input.required_flags & OOA_DTS_SELECT_UHD_PRESENTATION) minor = 28;
            else if (input.required_flags & (OOA_DTS_UHD_SCALE_TABLE_25 | OOA_DTS_UHD_SCALE_TEXT_19)) minor = 27;
            else if (input.required_flags & (OOA_DTS_UHD_INDEX_LAST | OOA_DTS_UHD_INDEX_COUNT)) minor = 26;
            else if (input.required_flags & OOA_DTS_SELECT_OBJECTS) minor = 11;
        }
        const bool hra = Hd && input.presentation == OOA_DTS_NATIVE_HRA_V1;
        const bool dual = Hd && (input.presentation == OOA_DTS_NATIVE_MONO_A_V1 ||
                                 input.presentation == OOA_DTS_NATIVE_MONO_B_V1);
        const bool core = dual || (Hd && input.presentation == OOA_DTS_NATIVE_CORE_V1);
        const bool es = Hd && input.presentation == OOA_DTS_NATIVE_ES_V1;
        const bool x96 = Hd && input.presentation == OOA_DTS_NATIVE_96_24_V1;
        const bool embedded = Hd && input.presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1;
        const bool express = embedded || (Hd && input.presentation == OOA_DTS_NATIVE_EXPRESS_V1);
        const bool xll = Hd && input.presentation == OOA_DTS_NATIVE_XLL_V1;
        const bool ma = Hd && input.presentation == OOA_DTS_NATIVE_XLL_CORE_V1;
        const bool heights = Hd && input.presentation == OOA_DTS_NATIVE_FIXED_HEIGHTS_V1;
        const bool mix = Hd && input.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1;
        const bool automatic = Hd && input.presentation == OOA_DTS_NATIVE_AUTO_V1;
        const bool channel_bed = core || es || x96 || hra || express || xll || ma || heights || mix || automatic;
        const bool native_objects = Hd && input.presentation == OOA_DTS_NATIVE_HD_OBJECTS_V1;
        if constexpr (Hd) {
            if (channel_bed) {
                if (core || es || hra) {
                    minor = dual ? 41 : hra ? 20 : es ? 19 : 18;
                    constexpr std::array rates{8000u, 11025u, 12000u, 16000u, 22050u, 24000u, 32000u, 44100u, 48000u};
                    const bool doubled = hra && (rate_ == 88200 || rate_ == 96000);
                    if (!doubled && std::ranges::find(rates, rate_) == rates.end())
                        throw std::invalid_argument(hra ? "invalid DTS-HD HRA sample rate" : "invalid DTS Core sample rate");
                } else if (x96) {
                    minor = 19;
                    if (rate_ != 88200 && rate_ != 96000)
                        throw std::invalid_argument("expected 88.2 or 96 kHz DTS 96/24 output");
                } else if (heights) {
                    minor = 18;
                    if (rate_ != 48000) throw std::invalid_argument("fixed DTS:X heights require 48 kHz");
                } else if (express || xll || ma || mix || automatic) {
                    minor = automatic ? 101 : mix ? 43 : ma ? 18 : xll ? 25 : 21;
                    if (embedded) minor = 40;
                    else if (express && (input.required_flags & (OOA_DTS_EXPRESS_LFE16 | OOA_DTS_EXPRESS_LFE24)))
                        minor = 128;
                    else if (express && input.required_flags == OOA_DTS_SELECT_EXPRESS_PRESENTATION) minor = 24;
                    constexpr std::array rates{8000u, 12000u, 16000u, 22050u, 24000u, 32000u, 44100u, 48000u,
                                               64000u, 88200u, 96000u, 128000u, 176400u, 192000u};
                    // An external Core can set the primary clock to 11.025 kHz,
                    // which has no ExSS asset sample-rate code.
                    const bool external_core = (mix || automatic) && rate_ == 11025;
                    if ((express && rate_ > 48000) ||
                        (!external_core && std::ranges::find(rates, rate_) == rates.end()))
                        throw std::invalid_argument(express ? "invalid DTS Express sample rate" :
                                                    automatic ? "invalid native DTS sample rate" :
                                                    mix ? "invalid DTS-HD mix sample rate" : "invalid DTS XLL sample rate");
                }
                if (config.layout == OOA_BINAURAL && rate_ != 48000)
                    throw std::invalid_argument("binaural rendering takes 48 kHz");
            } else {
                minor = native_objects ? 17 : 16;
                if (rate_ != 48000 || (!native_objects && input.presentation != OOA_DTS_HD_MODE1_V1 &&
                                      input.presentation != OOA_DTS_HD_OBJECTS_V1))
                    throw std::invalid_argument("expected 48 kHz DTS-HD object access units and reader origins");
            }
        }
        if (Hd && (input.required_flags & OOA_DTS_SELECT_EXSS_PRESENTATION)) minor = std::max(minor, 42u);
        if (mix && (input.required_flags & OOA_DTS_EXSS_MIX_DRC_PERCENT)) minor = 44;
        if (mix && (input.required_flags & OOA_DTS_EXSS_MIX_RESAMPLE)) minor = 49;
        check(bind(minor, api_));
        if constexpr (Hd) {
            // Native channel readers always restore filter history from
            // a clone. Only object profiles can replay 512-sample AUs.
            if (channel_bed && !api_.dts_clone) throw Error(OOA_ABI_MISMATCH);
            if ((core || es || x96 || ma || heights || mix) && !decoder_clone_supported(OOA_DTS_NATIVE_CORE))
                throw std::invalid_argument("native Core seek requires decoder snapshots");
            if (automatic && !decoder_clone_supported(OOA_DTS_NATIVE_AUTO))
                throw std::invalid_argument("native DTS auto seek requires decoder snapshots");
            if (xll && !decoder_clone_supported(OOA_DTS_NATIVE_XLL))
                throw std::invalid_argument("standalone XLL seek requires decoder snapshots");
            // Legacy object selectors can run against older readers that
            // expose preroll but do not advertise decoder snapshots.
            if (!channel_bed && !decoder_clone_supported(native_objects ? OOA_DTS_NATIVE_CORE : 0))
                history_.emplace();
        } else if (input.presentation == OOA_DTS_NATIVE_ACE_V1 && !decoder_clone_supported(OOA_DTS_NATIVE_ACE)) {
            throw std::invalid_argument("ACE seek requires decoder snapshots");
        }
        input_.epoch = config.epoch;
        live_.reader = create(input_);
        if constexpr (!Hd) input_.uhd_adjustments = {}; // No borrowed span survives creation.
        track_head_ = (config.required_flags & OOA_RENDER_CLONE_HEAD_POSES) != 0;
        config.required_flags |= OOA_SCENE_CLONEABLE;
        ooa_renderer* renderer{};
        check(api_.renderer_create(&config, &renderer));
        live_.renderer = Renderer(renderer, api_.renderer_destroy);
        if (config.layout == OOA_BINAURAL) channels_ = 2;
        else {
            for (;;) {
                ooa_speaker_view view{};
                view.struct_size = sizeof(view);
                const auto status = api_.renderer_speaker(renderer, channels_, &view);
                if (status == OOA_INVALID_ARGUMENT) break;
                check(status);
                speakers_.push_back(view.speaker);
                ++channels_;
            }
        }
    }

public:
    using Cost = std::conditional_t<Hd, DtsHdSeekCost, DtsUhdSeekCost>;

    struct Error : std::runtime_error {
        ooa_status status;
        ooa_diagnostic diagnostic;
        std::optional<std::uint64_t> packet_offset;

        explicit Error(ooa_status code, ooa_diagnostic d = {}, std::optional<std::uint64_t> offset = {})
            : std::runtime_error(d.message ? std::string(d.message) +
                  (offset ? " in AU at byte " + std::to_string(*offset) : "")
                  : (Hd ? "DTS-HD worker status " : "DTS-UHD worker status ") + std::to_string(code)),
              status(code), diagnostic(d), packet_offset(offset) {
            diagnostic.message = nullptr; // The reader owns the original string.
        }
    };

    // Owned rows describe the last delivered AU, including delivery by finish().
    // Range reads and lookahead without output leave them intact.
    [[nodiscard]] const ooa_dts_info& last_uhd_info() const noexcept requires (!Hd) { return last_uhd_; }

    // Counts describe delivered PCM. A physical AU enters the index
    // immediately, even while a Core group, mix or ACE lookahead is pending.
    struct PacketInfo { std::uint32_t sample_count, signal_count; };

    // ABI 1.97. Set OOA_RENDER_CLONE_HEAD_POSES for binaural output and
    // queue the trajectory on the decoded sample clock before the first AU.
    // Every checkpoint must see the same interpolation endpoints.
    void add_head_pose(const ooa_head_pose& pose) {
        require_live();
        if (!track_head_) throw std::logic_error("DTS head poses require OOA_RENDER_CLONE_HEAD_POSES");
        if (!packets_.empty()) throw std::logic_error("DTS head poses must precede append");
        check(api_.renderer_add_head_pose(live_.renderer.get(), &pose));
    }

    // Prime a cloneable reader before its first indexed AU. As with
    // dts_preroll, the supplied byte and sample origins refer to the first
    // regular AU. Preroll packets never enter the range address space.
    void preroll(std::uint64_t offset, std::span<const std::uint8_t> packet) {
        require_live();
        if (!packets_.empty()) throw std::logic_error("DTS preroll must precede append");
        if (history_) throw std::logic_error("DTS preroll requires a cloneable reader");
        if constexpr (!Hd) {
            if (input_.presentation == OOA_DTS_UHD_OBJECTS && api_.abi_minor < 39)
                throw std::logic_error("DTS-UHD object preroll requires ABI 1.39");
        }
        if (packet.empty() || packet.size() > UINT32_MAX)
            throw std::invalid_argument("invalid DTS preroll access unit");
        const auto status = api_.dts_preroll(live_.reader.get(), packet.data(), static_cast<std::uint32_t>(packet.size()));
        if (status != OOA_OK) {
            auto worker = std::move(live_);
            check_packet(status, worker.reader, offset);
        }
    }

    // The visitor borrows (result, interleaved block, first, count).
    // Sequential delivery includes the leading delay and full filter tail.
    // A decoder or renderer error ends the build, not a read of its valid prefix.
    // An optional container check sees both decoded views before rendering.
    // For delayed delivery, supply the same check to finish().
    template<class Visit, class Check = std::nullptr_t>
    PacketInfo append(std::uint64_t offset, std::span<const std::uint8_t> packet, Visit&& visit,
                      Check&& validate = nullptr) {
        require_live();
        if (packet.empty() || packet.size() > UINT32_MAX || offset > UINT64_MAX - packet.size())
            throw std::invalid_argument(Hd ? "invalid DTS-HD access unit extent" : "invalid DTS-UHD access unit extent");
        // Capture pending XLL bytes and Core filter history at output zero.
        if (points_.empty() || (limit_ > 1 && frames_ - points_.back().frame >= interval_)) save();
        ooa_frame_info decoded{};
        ooa_render_result result{};
        ooa_dts_info info{};
        try {
            const bool inspect = !Hd || history_ || !std::is_same_v<std::remove_cvref_t<Check>, std::nullptr_t>;
            result = process(live_, offset, packet, scratch_, decoded, inspect ? &info : nullptr, validate);
            Packet entry{offset, static_cast<std::uint32_t>(packet.size())};
            if (history_) {
                const auto first = history_->append(packets_.size(), info);
                if (points_.back().packet == packets_.size())
                    points_.back().restart = {first, decoded.start_sample, decoded.source_byte_offset};
                entry.residual = (info.hd_au_flags & OOA_DTS_HD_CORE_RESIDUAL) != 0;
            }
            packets_.push_back(entry);
        } catch (...) {
            live_ = {};
            throw;
        }
        return record(decoded, result, info, visit);
    }

    PacketInfo append(std::uint64_t offset, std::span<const std::uint8_t> packet) {
        return append(offset, packet, [](const auto&...) {});
    }

    template<class Visit, class Check = std::nullptr_t> void finish(Visit&& visit, Check&& validate = nullptr) {
        require_live();
        auto worker = std::move(live_);
        finish_decoder(worker, scratch_, [&](const auto& decoded, const auto& result, const auto& info) {
            record(decoded, result, info, visit);
        }, validate);
        auto result = drain_renderer(worker, scratch_);
        finished_ = true;
        if (result.output_frames)
            visit(std::as_const(result), std::span<const float>(scratch_.pcm), 0u, result.output_frames);
    }

    void finish() { finish([](const auto&...) {}); }

    std::uint64_t decoded_frames() const noexcept { return frames_; }
    std::uint64_t frames() const noexcept { return finished_ ? frames_ : frames_ - std::min<std::uint64_t>(frames_, delay_); }
    std::uint32_t sample_rate() const noexcept { return rate_; }
    std::uint32_t channels() const noexcept { return channels_; }
    std::uint32_t delay_samples() const noexcept { return delay_; }
    std::size_t checkpoints() const noexcept { return points_.size(); }
    std::span<const ooa_speaker> speakers() const noexcept { return speakers_; } // Empty for ears.
    std::uint64_t checkpoint_frame(std::uint64_t start) const { return locate(start).frame; }

    // read_at(offset, bytes) fills the entire AU or throws. Only the requested
    // PCM is selected: take count frames at first * channels() in each block.
    // The block itself retains the renderer clock and may include a filter tail.
    template<class ReadAt, class Visit>
    Cost read(std::uint64_t start, std::uint64_t count, std::uint64_t epoch,
              ReadAt&& read_at, Visit&& visit) const {
        const auto& point = locate(start);
        if (!count || count > frames() - start) throw std::out_of_range("range_out_of_bounds");
        auto worker = clone(point.worker, epoch);
        Cost cost{};
        cost.preroll_frames = start - point.frame;
        auto skip = cost.preroll_frames + delay_;
        Scratch scratch;
        const auto deliver = [&](const ooa_render_result& result) {
            const auto first = static_cast<std::uint32_t>(std::min<std::uint64_t>(skip, result.output_frames));
            skip -= first;
            const auto take = static_cast<std::uint32_t>(std::min<std::uint64_t>(count, result.output_frames - first));
            if (take) visit(result, std::span<const float>(scratch.pcm), first, take);
            count -= take;
        };
        std::vector<std::uint8_t> bytes;
        const auto load = [&](std::size_t i) -> std::span<const std::uint8_t> {
            const auto& p = packets_[i];
            bytes.resize(p.size);
            read_at(p.offset, std::span(bytes));
            cost.bytes_read += p.size;
            return bytes;
        };
        if constexpr (Hd) {
            if (history_) worker.reader = restore(point, start + count, epoch, load, cost);
        }
        for (auto i = point.packet; count && i < packets_.size(); ++i) {
            ooa_frame_info decoded{};
            deliver(process(worker, packets_[i].offset, load(i), scratch, decoded));
        }
        if (count) finish_decoder(worker, scratch, [&](const auto&, const auto& result, const auto&) { deliver(result); });
        if (count) deliver(drain_renderer(worker, scratch));
        if (count) throw std::runtime_error(Hd ? "short DTS-HD replay" : "short DTS-UHD replay");
        return cost;
    }

private:
    ooa_api_v1 api_{};
    ooa_dts_config input_{};
    std::optional<DtsHdHistory> history_; // Only readers that require AU replay.
    Worker live_;
    Scratch scratch_;
    std::vector<Packet> packets_;
    std::vector<Point> points_;
    std::vector<ooa_speaker> speakers_;
    std::uint64_t interval_, frames_{};
    std::size_t limit_;
    std::uint32_t rate_, channels_{}, delay_{};
    bool finished_{}, track_head_{};
    ooa_dts_info last_uhd_{};
    UhdRows last_rows_;

    void require_live() const {
        if (!live_.reader) throw std::logic_error(Hd ? "DTS-HD index closed" : "DTS-UHD index closed");
    }

    static void check(ooa_status status) {
        if (status != OOA_OK) throw Error(status);
    }

    void check_packet(ooa_status status, const Reader& reader, std::optional<std::uint64_t> offset = {}) const {
        if (status == OOA_OK) return;
        ooa_diagnostic d{};
        d.struct_size = sizeof(d);
        if (api_.dts_diagnostic(reader.get(), &d) == OOA_OK) {
            // A group can fail on a later fragment. Clones retain the
            // indexed AU numbering, while history replay restarts at zero.
            if (!history_ && d.au_known && d.access_unit < packets_.size())
                offset = packets_[static_cast<std::size_t>(d.access_unit)].offset;
            throw Error(status, d, offset);
        }
        throw Error(status, {}, offset);
    }

    Reader create(const ooa_dts_config& input) const {
        ooa_dts_reader* reader{};
        check(api_.dts_create(&input, &reader));
        return Reader(reader, api_.dts_destroy);
    }

    bool decoder_clone_supported(std::uint32_t decoder) const {
        if (!api_.dts_clone || (decoder && api_.abi_minor < 18)) return false;
        ooa_capability_query query{};
        query.struct_size = sizeof(query);
        query.feature = OOA_CAP_DTS_DECODE;
        query.required_flags = decoder | OOA_SCENE_CLONEABLE;
        ooa_capability_info info{};
        info.struct_size = sizeof(info);
        return api_.query_capability(&query, &info) == OOA_OK && info.supported;
    }

    Worker clone(const Worker& source, std::uint64_t epoch) const {
        Worker result;
        if (!history_) {
            ooa_dts_reader* reader{};
            check(api_.dts_clone(source.reader.get(), epoch, &reader));
            result.reader = Reader(reader, api_.dts_destroy);
        }
        ooa_renderer* renderer{};
        check(api_.renderer_clone(source.renderer.get(), epoch, &renderer));
        result.renderer = Renderer(renderer, api_.renderer_destroy);
        return result;
    }

    template<class Load>
    Reader restore(const Point& point, std::uint64_t end, std::uint64_t epoch, Load& load, Cost& cost) const {
        // HD object profiles deliver exactly 512 samples per AU. A Core
        // residual anywhere in the replay, including decoder history and
        // renderer lookahead, requires the full Core history from the origin.
        constexpr std::uint64_t samples = 512;
        end += std::min<std::uint64_t>(delay_, frames_ - end);
        auto first = point.restart.packet;
        for (auto i = first; i <= (end - 1) / samples; ++i) {
            if (packets_[i].residual) {
                first = 0;
                break;
            }
        }
        auto input = input_;
        input.epoch = epoch;
        input.start_sample = point.restart.sample;
        input.source_byte_offset = point.restart.byte;
        auto reader = create(input);
        for (auto i = first; i < point.packet;) {
            const auto bytes = load(i);
            const auto status = api_.dts_preroll(reader.get(), bytes.data(), packets_[i].size);
            cost.decoder_preroll_frames += samples;
            // A cold positional fold can exceed the PCM range without the
            // preceding gain ramp. Retry the validated prefix once in full.
            if (status == OOA_CORRUPT && first) {
                reader = create(input);
                first = i = 0;
                continue;
            }
            check_packet(status, reader, packets_[i].offset);
            ++i;
        }
        return reader;
    }

    const Point& locate(std::uint64_t frame) const {
        if (frame >= frames()) throw std::out_of_range("range_out_of_bounds");
        return *std::prev(std::upper_bound(points_.begin(), points_.end(), frame,
            [](std::uint64_t f, const Point& p) { return f < p.frame; }));
    }

    void save() {
        if (points_.size() == limit_) {
            // Keep the origin and every second snapshot, including for
            // irregular frame lengths. Never evict all early seek points.
            interval_ *= 2;
            std::size_t keep = 1;
            for (std::size_t i = 2; i < points_.size(); i += 2)
                points_[keep++] = std::move(points_[i]);
            points_.resize(keep);
            if (frames_ - points_.back().frame < interval_) return;
        }
        points_.push_back({frames_, packets_.size(), clone(live_, 0)});
    }

    template<class Visit>
    PacketInfo record(const ooa_frame_info& decoded, const ooa_render_result& result, const ooa_dts_info& info,
                      Visit& visit) {
        if (!decoded.sample_count) return {};
        if constexpr (!Hd) {
            std::swap(last_rows_, scratch_.rows);
            last_uhd_ = info;
        }
        frames_ += decoded.sample_count;
        delay_ = result.delay_samples;
        visit(result, std::span<const float>(scratch_.pcm), 0u, result.output_frames);
        return {decoded.sample_count, decoded.signal_count};
    }

    template<class Check = std::nullptr_t>
    ooa_render_result process(Worker& worker, std::uint64_t offset, std::span<const std::uint8_t> packet,
                              Scratch& scratch, ooa_frame_info& decoded, ooa_dts_info* info = nullptr,
                              Check&& validate = nullptr) const {
        ooa_frame* raw{};
        std::uint32_t used{};
        const auto status = api_.dts_push(worker.reader.get(), packet.data(),
                                           static_cast<std::uint32_t>(packet.size()), &used, &raw);
        // An ACE checkpoint after AU i holds i's samples pending the next AU.
        // Its packet cursor can be one AU ahead of the rendered clock.
        if (status == OOA_NEED_INPUT && used == packet.size() && !history_ &&
            (Hd || input_.presentation == OOA_DTS_NATIVE_ACE_V1)) return {};
        check_packet(status, worker.reader, offset);
        return render(worker, raw, scratch, decoded, info, validate);
    }

    template<class Check>
    ooa_render_result render(Worker& worker, ooa_frame* raw, Scratch& scratch, ooa_frame_info& decoded,
                             ooa_dts_info* info, Check& validate) const {
        std::unique_ptr<ooa_frame, decltype(api_.frame_release)> frame(raw, api_.frame_release);
        decoded.struct_size = sizeof(decoded);
        check(api_.frame_info(raw, &decoded));
        if (info) {
            info->struct_size = sizeof(*info);
            check(api_.dts_frame_info(raw, info));
            if constexpr (!std::is_same_v<std::remove_cvref_t<Check>, std::nullptr_t>)
                validate(std::as_const(decoded), std::as_const(*info));
            if constexpr (!Hd) {
                UhdRows::copy(info->uhd_objects, scratch.rows.objects);
                UhdRows::copy(info->uhd_static_metadata, scratch.rows.metadata);
            }
        }
        auto buffer = scratch.prepare(decoded.sample_count, channels_);
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        check(api_.renderer_process(worker.renderer.get(), raw, &buffer, &result));
        return result;
    }

    // A delayed mix or ACE reader still owns PCM at EOF. Feed it through the same
    // renderer before draining any binaural filter tail.
    template<class Visit, class Check = std::nullptr_t>
    void finish_decoder(Worker& worker, Scratch& scratch, Visit&& deliver, Check&& validate = nullptr) const {
        for (;;) {
            ooa_frame* raw{};
            const auto status = api_.dts_finish(worker.reader.get(), &raw);
            if (status == OOA_END) return;
            check_packet(status, worker.reader);
            ooa_frame_info decoded{};
            ooa_dts_info info{};
            constexpr bool inspect = !Hd || !std::is_same_v<std::remove_cvref_t<Check>, std::nullptr_t>;
            const auto result = render(worker, raw, scratch, decoded, inspect ? &info : nullptr, validate);
            deliver(decoded, result, info);
        }
    }

    ooa_render_result drain_renderer(Worker& worker, Scratch& scratch) const {
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        const auto status = api_.renderer_drain(worker.renderer.get(), &result);
        if (status == OOA_END) return result;
        if (status != OOA_NEED_OUTPUT) check(status);
        auto buffer = scratch.prepare(result.required_frames, channels_);
        check(api_.renderer_drain_audio(worker.renderer.get(), &buffer, &result));
        return result;
    }
};

} // namespace detail

// ABI 1.10. Clone both workers at each checkpoint. Packet offsets can refer
// directly to interleaved MP4 samples in the caller's source. With ABI
// 1.39, preroll can retain XLL and object history before frame zero.
class DtsUhdSeekIndex : public detail::DtsSeekIndex<false> {
public:
    // For an ACE mix, select OOA_DTS_NATIVE_ACE_V1 with OOA_ACCESS_UNIT.
    // The reader supplies the origins and binding. The renderer sets the epoch.
    DtsUhdSeekIndex(ooa_render_config config, const ooa_dts_config& reader,
                    std::uint64_t interval = 24000, std::size_t max_checkpoints = 128)
        : DtsSeekIndex(config, reader, interval, max_checkpoints) {}

    explicit DtsUhdSeekIndex(ooa_render_config config, std::uint64_t interval = 24000,
                             std::size_t max_checkpoints = 128, std::span<const std::uint8_t> object_ids = {},
                             std::uint32_t source_index = 0, std::uint32_t scale = 0,
                             std::optional<std::uint32_t> presentation = std::nullopt, std::uint32_t new_points = 0,
                             std::uint32_t bed_order = 0,
                             std::span<const ooa_dts_uhd_adjustment> adjustments = {})
        : DtsSeekIndex(config, dts_uhd_config(object_ids, source_index, scale, presentation, new_points, bed_order,
                                            adjustments),
                       interval, max_checkpoints) {}
};

// ABI 1.16. The renderer sets the epoch. The HD reader supplies the
// sample and byte origins of the first AU. ABI 1.18 native readers with clone
// support resume alongside the renderer with zero decoder_preroll_frames,
// including Core-backed XLL beds and fixed 7.1.4.
// ABI 1.20 native HRA requires clones and uses the output clock (Core
// rate, or 88.2/96 kHz with X96). ABI 1.21 native Express snapshots include
// tonal and residual tails. ABI 1.24 also retains explicit Express
// presentation selection at every checkpoint. ABI 1.25 standalone XLL
// snapshots include pending contributions. ABI 1.43 mix snapshots retain
// each asset's history and the previous gains. ABI 1.49 resampling retains
// the pending group and conversion history at the primary asset's clock.
// Scene binaural requires 48 kHz.
// Mode 1 and HD Objects use decoder snapshots when OOA_CAP_DTS_DECODE
// advertises OOA_SCENE_CLONEABLE. Older readers rebuild decoder history
// separately. Cost counts all bytes and decoder preroll submissions,
// including a retry. preroll_frames starts at the renderer checkpoint.
class DtsHdSeekIndex : public detail::DtsSeekIndex<true> {
public:
    DtsHdSeekIndex(ooa_render_config config, const ooa_dts_config& reader,
                   std::uint64_t interval = 24000, std::size_t max_checkpoints = 128)
        : DtsSeekIndex(config, reader, interval, max_checkpoints) {}

    // File adapters can use the host's core without linking a second copy.
    DtsHdSeekIndex(const ooa_api_v1& core, ooa_render_config config, const ooa_dts_config& reader,
                   std::uint64_t interval = 24000, std::size_t max_checkpoints = 128)
        : DtsSeekIndex(config, reader, interval, max_checkpoints, [&](unsigned minor, ooa_api_v1& api) {
            if (core.abi_major != 1 || core.abi_minor < minor ||
                core.written_size < offsetof(ooa_api_v1, dts_preroll) + sizeof(core.dts_preroll) ||
                !core.query_capability || !core.dts_create || !core.dts_destroy || !core.dts_push ||
                !core.dts_finish || !core.dts_diagnostic || !core.dts_frame_info ||
                !core.dts_preroll || !core.frame_info || !core.frame_release || !core.renderer_create ||
                !core.renderer_destroy || !core.renderer_clone ||
                (config.layout != OOA_BINAURAL && !core.renderer_speaker) ||
                !core.renderer_process || !core.renderer_drain || !core.renderer_drain_audio ||
                ((config.required_flags & OOA_RENDER_CLONE_HEAD_POSES) && !core.renderer_add_head_pose))
                return OOA_ABI_MISMATCH;
            api = core;
            return OOA_OK;
        }) {}
};

} // namespace ooa
