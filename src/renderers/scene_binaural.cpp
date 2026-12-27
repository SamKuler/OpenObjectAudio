// SPDX-License-Identifier: Apache-2.0
#include "scene_binaural.hpp"
#include "layout_mix.hpp"
#include "sh_binaural.hpp"
#include "../nominal_speaker.hpp"

extern "C" {
#include <oar.h>
}
#include <absl/base/log_severity.h>
#include <absl/log/globals.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <limits>
#include <mutex>
#include <numbers>
#include <optional>
#include <set>
#include <utility>

namespace ooa {
namespace {

using Planes = std::vector<std::vector<float>>;

// liboar's binaural renderer: the rate of its filters and the block lengths it
// accepts.
constexpr std::uint32_t oar_rate = 48000, min_block = 32, max_block = 16384;
constexpr std::size_t lfe_feed = 3, feeds = 16;
constexpr std::uint32_t bed_id = 1, lfe_id = 2;

Speaker speaker(SpeakerRole role, double azimuth, double elevation = 0) {
    return {role, PolarPosition{azimuth, elevation, 1.0}, 0};
}

// liboar's binaural renderer logs every element it adds through Abseil at
// INFO level; warnings and errors still reach the host's stderr.
void quiet_backend_logs() {
    static std::once_flag once;
    std::call_once(once, [] { absl::SetMinLogLevel(absl::LogSeverityAtLeast::kWarning); });
}

bool has_loudspeaker(const SpeakerLayout& layout, SpeakerRole role) {
    return std::any_of(layout.begin(), layout.end(), [&](const Speaker& speaker) { return speaker.role == role; });
}

// The frame as the virtual loudspeakers take it, or null when it already is:
// codec-invalid samples silenced, and bed channels without a loudspeaker of
// their role as point objects in their direction, a second LFE as the LFE.
struct Adapted {
    std::shared_ptr<const SceneFrame> frame;
    std::optional<ElementId> missing_speaker; // A bed channel without any direction.
};

Adapted adapt(const SceneFrame& frame, const SpeakerLayout& layout) {
    const auto& source = frame.data();
    const auto& info = source.info;
    const std::uint32_t begin = info.codec_valid.begin.value_or(0);
    const std::uint32_t end = info.codec_valid.end.value_or(info.sample_count);
    const bool silence = begin != 0 || end != info.sample_count;
    const auto routed = [&](const SceneElement& element) {
        const auto* bed = std::get_if<DirectSpeakers>(&element.content);
        if (!bed) return true;
        for (std::size_t i = 0; i < bed->layout.size(); ++i)
            if (!has_loudspeaker(layout, bed->playback_role(i))) return false;
        return true;
    };
    if (!silence && std::all_of(source.elements.begin(), source.elements.end(), routed)) return {};

    auto data = source;
    if (silence)
        for (auto& plane : data.planes) {
            std::fill(plane.samples.begin(), plane.samples.begin() + begin, 0.0f);
            std::fill(plane.samples.begin() + end, plane.samples.end(), 0.0f);
        }
    std::set<ElementId> used;
    for (const auto& element : source.elements) used.insert(element.id);
    std::uint64_t next = UINT64_MAX;
    const auto unused_id = [&] {
        while (used.contains(ElementId{next})) --next;
        return ElementId{next--};
    };
    data.elements.clear();
    for (const auto& element : source.elements) {
        if (routed(element)) {
            data.elements.push_back(element);
            continue;
        }
        auto bed = std::get<DirectSpeakers>(element.content);
        const auto original = bed;
        bed.layout.clear();
        bed.signals.clear();
        for (std::size_t i = 0; i < original.layout.size(); ++i) {
            const auto role = original.playback_role(i);
            const auto signal = original.signals[i];
            if (has_loudspeaker(layout, role)) {
                bed.layout.push_back(original.layout[i]);
                bed.signals.push_back(signal);
            } else if (role == SpeakerRole::lfe2) {
                data.elements.push_back({unused_id(), DirectSpeakers{{{SpeakerRole::lfe, std::nullopt, 0}},
                                                                     {signal},
                                                                     SurroundReference::as_labelled,
                                                                     original.iamf_gains}});
            } else if (const auto direction = detail::bed_direction(original.layout[i], role)) {
                const AdmPolarState state{direction->azimuth, direction->elevation};
                data.elements.push_back({unused_id(), MonoObject{signal, AdmPolarRamp{info.start_sample, info.start_sample,
                                                                                     state, state},
                                                                 {}, original.iamf_gains}});
            } else {
                return {nullptr, element.id};
            }
        }
        if (!bed.layout.empty()) data.elements.push_back({element.id, std::move(bed)});
    }
    return {detail::routed_frame(frame, data).frame, {}};
}

} // namespace

namespace {

// Effective rotation at a block boundary. Inside liboar's identity dead
// zone the preceding turn determines which rotation a new filter adopts.
struct Orientation {
    HeadPose reached;
    std::optional<HeadPose> approach;
};

// One instance of liboar's binaural renderer, with one filter set: the
// virtual loudspeakers and the LFE in, two ears out.
struct Instance {
    const BinauralFilterSet* filters;
    std::uint32_t block;
    // External sets render through the library's engine, liboar's own sets
    // through liboar.
    const detail::ShFilterBank* bank;
    oar_t* oar{};
    std::unique_ptr<detail::ShBinauralEngine> engine;
    // One slot for the block being collected, preceded by any retained
    // complete blocks in ring order. The separate LFE follows the bed.
    const std::size_t stride;
    std::vector<float> blocks;
    std::size_t current{}; // Offset in floats.
    // Dormant checkpoints keep a writable partial block and share immutable
    // history. Only non-silent speaker blocks require PCM storage.
    struct History {
        std::size_t size, current;
        std::vector<std::size_t> offsets;
        std::vector<float> samples;
    };
    std::shared_ptr<const History> saved;
    std::vector<float> out;
    bool started{};                   // A block was rendered.
    std::uint32_t group{};
    // Route before the direct delay and diffuse FIR, so both histories
    // stay with the filter set that received each source sample.
    std::unique_ptr<EarRenderer> scene;
    Planes input;
    std::uint64_t input_end{}; // Last accepted frame end plus its scene tail.

    Instance(const BinauralFilterSet& set, std::uint32_t block_samples, const detail::ShFilterBank* filter_bank)
        : filters(&set), block(block_samples), bank(filter_bank), stride((feeds + 1) * block), blocks(stride),
          out(2 * std::size_t{block}) {}
    ~Instance() {
        if (oar) oar_destroy(oar);
    }
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    [[nodiscard]] bool built() const noexcept { return oar || engine; }

    bool build() {
        if (bank) {
            // The feeds in collect() order: the 9.1.6 loudspeakers at liboar's
            // directions, its silent LFE1 included, then the LFE source.
            std::array<std::array<double, 2>, feeds + 1> directions{};
            const auto layout = SceneBinauralRenderer::virtual_layout();
            for (std::size_t c = 0; c < feeds; ++c)
                directions[c] = c == lfe_feed ? std::array<double, 2>{45, -30}
                                              : std::array<double, 2>{layout[c].position->azimuth,
                                                                      layout[c].position->elevation};
            directions[feeds] = {0, -30};
            engine = std::make_unique<detail::ShBinauralEngine>(*bank, directions, block);
            return true;
        }
        quiet_backend_logs();
        oar_config_t config{ck_oar_layout_binaural, block, oar_rate};
        oar = oar_create(&config);
        if (!oar) return false;
        oar_enable_limiter(oar, 0);
        oar_enable_loudness_processor(oar, 0);
        const int id = oar_add_audio_group(oar);
        group = static_cast<std::uint32_t>(id);
        oar_audio_element_config_t speakers{};
        speakers.type = ck_channel_based;
        speakers.cbc.layout = ck_oar_layout_916;
        speakers.parameters.flags = def_parameter_set_flag_iamf_element_rendering_config;
        speakers.parameters.element_rendering_config.headphones_rendering_mode = ck_world_locked;
        speakers.parameters.element_rendering_config.binaural_filter_profile =
            static_cast<oar_binaural_filter_profile_t>(filters->iamf_profile);
        oar_audio_element_config_t low{};
        low.type = ck_object_based;
        low.obc.num_objects = 1;
        low.parameters = speakers.parameters;
        return id >= 0 && oar_add_audio_element(oar, group, bed_id, &speakers) == ck_oar_ok &&
               oar_add_audio_element(oar, group, lfe_id, &low) == ck_oar_ok &&
               oar_get_number_of_output_channels(oar) == 2;
    }

    // Copies count samples of the feeds from `at` on, silence beyond their
    // length, to the block from `filled` on.
    void collect(const Planes& input, std::size_t at, std::uint32_t filled, std::uint32_t count) {
        for (std::size_t c = 0; c < feeds; ++c) {
            // liboar's own LFE channel of this layout, to the front left
            // below, stays silent.
            auto* dst = blocks.data() + current + (c == lfe_feed ? feeds : c) * block + filled;
            if (input[c].size() > at)
                std::copy_n(input[c].data() + at, std::min<std::size_t>(count, input[c].size() - at), dst);
        }
    }

    // The pose the head reaches at the end of the next block.
    bool turn(const HeadPose& pose) {
        if (engine) {
            engine->turn(pose);
            return true;
        }
        oar_metadata_t rotation{};
        rotation.type = ck_metadata_head_rotation;
        rotation.head_rotation = quaternion_t{static_cast<float>(pose.w), static_cast<float>(pose.x),
                                              static_cast<float>(pose.y), static_cast<float>(pose.z)};
        rotation.duration = static_cast<int>(block);
        return oar_enable_head_tracking(oar, 1) == ck_oar_ok && oar_update_metadata(oar, group, &rotation) == ck_oar_ok;
    }

    bool filter(float* samples) {
        if (engine) {
            engine->process(samples, out.data());
            return true;
        }
        oar_metadata_t position{};
        position.type = ck_metadata_object_positions;
        position.object_positions.param_type = ck_param_constant;
        position.object_positions.position_type = ck_polar;
        position.object_positions.num_objects = 1;
        position.object_positions.polar_positions[0] = polar_t{0.0f, -30.0f, 1.0f};
        position.duration = static_cast<int>(block);
        oar_audio_block_t bed_block{samples, static_cast<std::uint32_t>(feeds), block};
        oar_audio_block_t lfe_block{samples + feeds * block, 1, block};
        oar_audio_block_t out_block{out.data(), 2, block};
        return oar_update_audio_element_data(oar, bed_id, &bed_block) == ck_oar_ok &&
               oar_update_audio_element_metadata(oar, lfe_id, &position) == ck_oar_ok &&
               oar_update_audio_element_data(oar, lfe_id, &lfe_block) == ck_oar_ok &&
               oar_render(oar, &out_block) == ck_oar_ok;
    }

    // liboar snaps its first block to the target. Establish the starting
    // orientation on silence, both for new filters and for history replay.
    bool prime(const Orientation& start) {
        std::vector<float> silence(stride);
        if (start.approach && (!turn(*start.approach) || !filter(silence.data()))) return false;
        return turn(start.reached) && filter(silence.data());
    }

    // One input block per FIR partition reconstructs liboar's last inverse
    // FFT, including the overlap starting at sample `block`.
    // The already mixed samples waiting for delivery live in Backend::ready.
    bool render(bool retain) {
        if (!filter(blocks.data() + current)) return false;
        started = true;
        if (retain) {
            const auto partitions = (filters->length + block - 1) / block;
            const auto capacity = (partitions + 1) * stride;
            current = (current + stride) % capacity;
            if (current == blocks.size()) {
                blocks.reserve(capacity);
                blocks.resize(current + stride);
                return true;
            }
        }
        std::fill_n(blocks.data() + current, stride, 0.0f);
        return true;
    }

    void capture(const Instance& source) {
        // collect() may append to the partial block before restore().
        // Give it a private slot until the next block reaches the filter.
        std::copy_n(source.blocks.data() + source.current, stride, blocks.data());
        if (source.blocks.size() == stride) {
            saved = source.saved;
            return;
        }
        auto history = std::make_shared<History>();
        history->size = source.blocks.size();
        history->current = source.current;
        for (std::size_t offset = 0; offset < history->size; offset += block) {
            if (offset >= source.current && offset < source.current + stride) continue;
            const auto* samples = source.blocks.data() + offset;
            if (std::any_of(samples, samples + block, [](float x) { return std::bit_cast<std::uint32_t>(x) != 0; }))
                history->offsets.push_back(offset);
        }
        history->samples.reserve(history->offsets.size() * block);
        for (const auto offset : history->offsets) {
            const auto* samples = source.blocks.data() + offset;
            history->samples.insert(history->samples.end(), samples, samples + block);
        }
        saved = std::move(history);
    }

    bool restore(const std::deque<Orientation>& motion) {
        if (!build()) return false;
        if (saved) {
            // Until the ring is full the current slot is always last.
            // Preserving it lets a resumed worker keep growing its history.
            current = saved->current;
            std::vector<float> ring(saved->size);
            std::copy_n(blocks.data(), stride, ring.data() + current);
            blocks.swap(ring);
            for (std::size_t i = 0; i < saved->offsets.size(); ++i)
                std::copy_n(saved->samples.data() + i * block, block, blocks.data() + saved->offsets[i]);
            saved.reset();
        }
        // The slot after the current one holds the oldest complete block.
        for (auto offset = stride; offset < blocks.size(); offset += stride) {
            // Filters share a clock but keep different lengths of PCM.
            // A leading run may predate the first submitted pose.
            const auto age = (blocks.size() - offset) / stride;
            if (age < motion.size()) {
                const auto start = motion.size() - age - 1;
                if (offset == stride && !prime(motion[start])) return false;
                if (!turn(motion[start + 1].reached)) return false;
            }
            if (!filter(blocks.data() + (current + offset) % blocks.size())) return false;
        }
        return true;
    }
};

} // namespace

// The filter sets in use behind a queue: the feeds of any number of samples
// enter the selected set, whole blocks render through every set, and as many
// samples leave, block - 1 samples late. Filtering is linear and constant in
// time, so the sum of the sets is each sound through the set it entered; a
// set that is selected again while it rings continues.
struct SceneBinauralRenderer::Backend {
    std::uint32_t block;
    const BinauralFilterSet* selected;
    // The last accepted frame's panner, independent of the selected ear filters.
    const EarRenderer* previous_scene{};
    std::shared_ptr<const detail::LayoutMixHistory> mix_history;
    bool retain_bed_history{};
    std::vector<std::unique_ptr<Instance>> instances; // At most one for a set.
    std::vector<std::shared_ptr<const ExternalBinauralFilters>> externals;
    std::uint64_t position{};  // Feed samples taken.
    std::uint32_t filled{};    // Of them, in the block being collected.
    Planes ready;              // Rendered samples not yet delivered, per ear.
    detail::HeadTrajectory head;
    std::int64_t origin{};     // First input frame's sample, before delay compensation.
    std::uint32_t delay{};
    Orientation orientation;
    bool retain_head_poses{};
    // One starting boundary and the end of each retained tracked block.
    std::deque<Orientation> motion;

    Backend(std::vector<std::shared_ptr<const ExternalBinauralFilters>> external, std::string_view name,
            std::uint32_t block_samples)
        : block(block_samples), externals(std::move(external)) {
        selected = lookup(name);
        ready.resize(2);
    }

    const BinauralFilterSet* lookup(std::string_view name) const noexcept {
        if (const auto* set = find_binaural_filter_set(name)) return set;
        for (const auto& external : externals)
            if (external->set().name == name) return &external->set();
        return nullptr;
    }
    // The ear filters of an external set, null for liboar's.
    const detail::ShFilterBank* bank(const BinauralFilterSet& set) const noexcept {
        for (const auto& external : externals)
            if (&external->set() == &set) return &external->bank();
        return nullptr;
    }

    void clear() noexcept {
        previous_scene = nullptr;
        mix_history.reset();
        instances.clear();
        position = 0;
        filled = 0;
        orientation = {};
        motion.clear();
    }
    Instance* find(const BinauralFilterSet& set) noexcept {
        for (auto& instance : instances)
            if (instance->filters == &set) return instance.get();
        return nullptr;
    }
    // Whether the set has an instance, building one if needed.
    bool prepare(const BinauralFilterSet& set, std::unique_ptr<EarRenderer> scene) {
        auto instance = std::make_unique<Instance>(set, block, bank(set));
        instance->scene = std::move(scene);
        if (!instance->build()) return false;
        instances.push_back(std::move(instance));
        return true;
    }

    // Selecting a set without sending input does not extend a response.
    std::uint32_t remaining() const noexcept {
        std::uint64_t end = position;
        for (const auto& instance : instances)
            if (instance->input_end) end = std::max(end, instance->input_end + instance->filters->length - 1);
        return static_cast<std::uint32_t>(end - position);
    }

    std::int64_t media_sample(std::uint64_t offset) const noexcept {
        if (offset >= delay) return detail::sample_after(origin, offset - delay);
        const auto before = static_cast<std::int64_t>(delay - offset);
        return std::max(origin, INT64_MIN + before) - before;
    }

    // liboar defers sub-degree turns. A newly activated filter must start
    // at the same effective rotation as the running instances.
    void advance_pose(std::uint64_t offset) {
        auto& [reached, approach] = orientation;
        const auto pose = head.advance(media_sample(offset));
        const auto dot = pose.w * reached.w + pose.x * reached.x + pose.y * reached.y + pose.z * reached.z;
        // liboar evaluates its one-degree threshold on float quaternions.
        // Keep borderline turns deferred on every instance so a double
        // comparison cannot advance the stored pose ahead of the backend.
        const auto threshold = std::cos(1.0001 * std::numbers::pi / 360);
        const bool near_identity = std::abs(pose.w) > threshold;
        if (std::abs(dot) > threshold || (near_identity && std::abs(reached.w) > threshold)) return;
        // A rotation near identity can be reached from a larger rotation,
        // even though a fresh liboar instance would skip it from rest.
        if (near_identity) approach = reached;
        else approach.reset();
        reached = pose;
    }

    // Renders the collected block through every set and queues the sum.
    RenderError render_block() {
        for (auto& instance : instances)
            if (!instance->built() && !instance->restore(motion)) return RenderError::backend_failure;
        if (!head.empty()) {
            // At the start of the stream the head is already in its pose.
            if (position == block) advance_pose(0);
            const auto start = orientation;
            advance_pose(position);
            for (auto& instance : instances) {
                if (!instance->started && !instance->prime(start)) return RenderError::backend_failure;
                if (!instance->turn(orientation.reached)) return RenderError::backend_failure;
            }
            if (retain_head_poses) {
                if (motion.empty()) motion.push_back(start);
                motion.push_back(orientation);
            }
        }
        const bool retain = retain_bed_history && (head.empty() || retain_head_poses);
        std::size_t boundaries = 0;
        for (std::size_t i = 0; i < instances.size(); ++i) {
            if (!instances[i]->render(retain)) return RenderError::backend_failure;
            if (!motion.empty()) boundaries = std::max(boundaries, instances[i]->blocks.size() / instances[i]->stride);
            for (std::size_t ear = 0; ear < 2; ++ear) {
                const auto* samples = instances[i]->out.data() + ear * block;
                if (i == 0)
                    ready[ear].insert(ready[ear].end(), samples, samples + block);
                else
                    std::transform(samples, samples + block, ready[ear].end() - block, ready[ear].end() - block,
                                   [](float x, float sum) { return sum + x; });
            }
        }
        while (motion.size() > boundaries) motion.pop_front();
        for (const auto& ear : ready)
            if (!std::all_of(ear.end() - block, ear.end(), [](float x) { return std::isfinite(x); }))
                return RenderError::numeric_overflow;
        filled = 0;
        return RenderError::none;
    }

    // Takes count samples of the feeds, silence beyond their length, and
    // delivers as many output samples.
    RenderError render(std::uint32_t count, Planes& ears) {
        if (position == 0)
            for (auto& ear : ready) ear.assign(block - 1, 0.0f);
        for (std::uint32_t at = 0; at < count;) {
            const auto n = std::min(count - at, block - filled);
            for (auto& instance : instances)
                if (!instance->input.empty()) instance->collect(instance->input, at, filled, n);
            at += n;
            filled += n;
            position += n;
            if (filled == block)
                if (const auto error = render_block(); error != RenderError::none) return error;
        }
        for (auto& instance : instances) instance->input.clear();
        std::erase_if(instances, [&](const auto& instance) {
            // A partial block still holds unrendered input, even after
            // more than a short filter's length of silence was collected.
            return instance->filters != selected &&
                   instance->input_end + instance->filters->length - 1 <= position - filled;
        });
        ears.resize(2);
        for (std::size_t ear = 0; ear < 2; ++ear) {
            const auto end = ready[ear].begin() + count;
            ears[ear].assign(ready[ear].begin(), end);
            ready[ear].erase(ready[ear].begin(), end);
        }
        return RenderError::none;
    }
};

SceneBinauralRenderer::SceneBinauralRenderer(const SceneBinauralConfig& config)
    : layout_(virtual_layout()), options_(config.rendered_bed ? std::nullopt : std::optional{config.options}),
      backend_(std::make_unique<Backend>(config.external_filters, config.filters, config.block_samples)),
      epoch_(config.epoch) {
    backend_->retain_bed_history = config.retain_bed_history || config.retain_head_poses;
    backend_->retain_head_poses = config.retain_head_poses;
}

SceneBinauralRenderer::~SceneBinauralRenderer() = default;

std::unique_ptr<SceneBinauralRenderer> SceneBinauralRenderer::clone(std::uint64_t new_epoch) const {
    const auto& source = *backend_;
    if (!source.retain_bed_history || drained_ || broken_) return {};
    if (!source.head.empty() && !source.retain_head_poses) return {};
    SceneBinauralConfig config{.sample_rate = filters().sample_rate, .block_samples = source.block, .epoch = new_epoch,
                               .options = options_.value_or(EarRendererOptions{}), .filters = std::string(filters().name),
                               .rendered_bed = !options_, .retain_bed_history = true,
                               .retain_head_poses = source.retain_head_poses, .external_filters = source.externals};
    auto copy = std::unique_ptr<SceneBinauralRenderer>(new SceneBinauralRenderer(config));
    copy->scene_delay_ = scene_delay_;
    copy->scene_tail_ = scene_tail_;
    copy->next_sample_ = next_sample_;
    copy->rendered_ = rendered_;
    auto& target = *copy->backend_;
    target.mix_history = source.mix_history;
    target.position = source.position;
    target.filled = source.filled;
    target.ready = source.ready;
    target.head = backend_->head.snapshot();
    target.orientation = source.orientation;
    target.motion = source.motion;
    target.origin = source.origin;
    target.delay = source.delay;
    for (const auto& active : source.instances) {
        auto instance = std::make_unique<Instance>(*active->filters, source.block, active->bank);
        if (active->scene) {
            instance->scene = active->scene->clone(new_epoch);
            if (active->scene.get() == source.previous_scene) target.previous_scene = instance->scene.get();
        }
        instance->capture(*active);
        instance->started = active->started;
        instance->input_end = active->input_end;
        target.instances.push_back(std::move(instance));
    }
    return copy;
}

SpeakerLayout SceneBinauralRenderer::virtual_layout() {
    using R = SpeakerRole;
    return {speaker(R::wide_left, 60),          speaker(R::wide_right, -60),
            speaker(R::centre, 0),              Speaker{R::lfe, std::nullopt, 0},
            speaker(R::rear_left, 135),         speaker(R::rear_right, -135),
            speaker(R::front_left, 30),         speaker(R::front_right, -30),
            speaker(R::side_left, 90),          speaker(R::side_right, -90),
            speaker(R::top_front_left, 45, 45), speaker(R::top_front_right, -45, 45),
            speaker(R::top_rear_left, 135, 45), speaker(R::top_rear_right, -135, 45),
            speaker(R::top_side_left, 90, 45),  speaker(R::top_side_right, -90, 45)};
}

SceneBinauralSetup SceneBinauralRenderer::create(const SceneBinauralConfig& config) {
    if (config.sample_rate != oar_rate && !(config.rendered_bed && config.sample_rate == 96000))
        return {RenderError::invalid_sample_rate, {}};
    if (config.block_samples < min_block || config.block_samples > max_block)
        return {RenderError::invalid_block_length, {}};
    for (std::size_t i = 0; i < config.external_filters.size(); ++i) {
        const auto& external = config.external_filters[i];
        if (!external || !external->valid() || find_binaural_filter_set(external->set().name))
            return {RenderError::unknown_binaural_filters, {}};
        for (std::size_t j = 0; j < i; ++j)
            if (config.external_filters[j]->set().name == external->set().name)
                return {RenderError::unknown_binaural_filters, {}};
    }
    auto renderer = std::unique_ptr<SceneBinauralRenderer>(new SceneBinauralRenderer(config));
    if (!renderer->backend_->selected) return {RenderError::unknown_binaural_filters, {}};
    if (renderer->filters().sample_rate != config.sample_rate) return {RenderError::invalid_sample_rate, {}};
    if (auto error = renderer->prepare_filters(); error != RenderError::none) return {error, {}};
    return {RenderError::none, std::move(renderer)};
}

RenderError SceneBinauralRenderer::prepare_filters() {
    if (backend_->find(filters())) return RenderError::none;
    std::unique_ptr<EarRenderer> scene;
    if (options_) {
        auto setup = EarRenderer::create(layout_, oar_rate, epoch_, *options_);
        if (!setup.renderer) return setup.error;
        if (!setup.renderer->supports_objects()) return RenderError::unsupported_object_layout;
        scene = std::move(setup.renderer);
        scene_delay_ = scene->delay_samples();
        scene_tail_ = scene->tail_samples();
    }
    return backend_->prepare(filters(), std::move(scene)) ? RenderError::none : RenderError::backend_failure;
}

RenderError SceneBinauralRenderer::check_frame(const FrameInfo& info) const noexcept {
    if (broken_) return RenderError::backend_failure;
    if (drained_) return RenderError::drained;
    if (info.epoch != epoch_) return RenderError::epoch_mismatch;
    if (info.sample_rate != filters().sample_rate) return RenderError::sample_rate_mismatch;
    if (rendered_ && info.start_sample != next_sample_) return RenderError::discontinuity;
    if (info.start_sample > std::numeric_limits<std::int64_t>::max() - info.sample_count - tail_samples())
        return RenderError::invalid_block_length;
    return RenderError::none;
}

RenderResult SceneBinauralRenderer::process_bed(RenderedAudio&& bed) {
    if (options_) return {RenderError::invalid_layout, {}};
    const auto& info = bed.info;
    if (auto error = check_frame(info); error != RenderError::none) return {error, {}};
    const auto begin = info.codec_valid.begin.value_or(0);
    const auto end = info.codec_valid.end.value_or(info.sample_count);
    if (!info.sample_count || begin > end || end > info.sample_count) return {RenderError::invalid_block_length, {}};
    if (bed.layout.empty() || bed.layout.size() != bed.planes.size()) return {RenderError::invalid_layout, {}};

    // Leave unused feeds empty. collect() takes silence there, including
    // when this frame shares its first block with the previous frame.
    Planes input(layout_.size());
    for (std::size_t i = 0; i < bed.layout.size(); ++i) {
        const auto it = std::ranges::find(layout_, bed.layout[i].role, &Speaker::role);
        if (it == layout_.end()) return {RenderError::missing_speaker, {}};
        auto& feed = input[static_cast<std::size_t>(it - layout_.begin())];
        if (!feed.empty()) return {RenderError::invalid_layout, {}};
        auto& plane = bed.planes[i];
        if (plane.size() != info.sample_count) return {RenderError::invalid_block_length, {}};
        std::fill(plane.begin(), plane.begin() + begin, 0.0f);
        std::fill(plane.begin() + end, plane.end(), 0.0f);
        feed = std::move(plane);
    }
    if (auto error = prepare_filters(); error != RenderError::none) return {error, {}};
    auto& current = *backend_->find(filters());
    broken_ = true;
    current.input = std::move(input);
    current.input_end = backend_->position + info.sample_count;
    return render_ears(info);
}

RenderResult SceneBinauralRenderer::process_with_levels(const SceneFrame& frame, detail::MixLevels* levels) {
    if (!options_) return {RenderError::invalid_layout, {}};
    const auto& info = frame.data().info;
    if (auto error = check_frame(info); error != RenderError::none) return {error, {}};
    auto mixed = detail::apply_layout_mixes(frame, layout_, backend_->mix_history.get(), true);
    if (mixed.error != RenderError::none) return {mixed.error, {}};
    const auto& source = mixed.frame ? *mixed.frame : frame;
    const auto adapted = adapt(source, layout_);
    if (adapted.missing_speaker) return {RenderError::missing_speaker, {}, adapted.missing_speaker};
    if (auto error = prepare_filters(); error != RenderError::none) return {error, {}};
    auto& current = *backend_->find(filters());
    const auto* previous = backend_->previous_scene ? backend_->previous_scene : current.scene.get();
    // Select for the two ears, irrespective of the virtual speaker layout.
    auto result = current.scene->process_continuing(adapted.frame ? *adapted.frame : source, *previous,
                                                    frame.output_gain(2), levels);
    if (!result.audio) return result;
    backend_->mix_history = std::move(mixed.history);
    backend_->previous_scene = current.scene.get();
    broken_ = true; // Once the selected path advances, a later failure requires reset.
    current.input = std::move(result.audio->planes);
    current.input_end = backend_->position + info.sample_count + scene_tail_;
    for (auto& instance : backend_->instances) {
        if (instance.get() == &current || !instance->input_end) continue;
        if (instance->input_end <= backend_->position) {
            instance->scene->reset(epoch_);
            continue;
        }
        auto silent = SceneFrame::create({info, {}, {}, {}});
        auto ringing = instance->scene->process(*silent.frame);
        if (!ringing.audio) return {ringing.error, {}};
        instance->input = std::move(ringing.audio->planes);
    }
    return render_ears(info);
}

RenderResult SceneBinauralRenderer::render_ears(const FrameInfo& info) {
    if (!rendered_) {
        backend_->origin = info.start_sample;
        backend_->delay = scene_delay_;
    }
    Planes ears;
    if (const auto error = backend_->render(info.sample_count, ears); error != RenderError::none)
        return {error, {}};
    broken_ = false;
    rendered_ = true;
    next_sample_ = info.start_sample + info.sample_count;
    return {RenderError::none, RenderedAudio{info, {}, std::move(ears)}};
}

std::uint32_t SceneBinauralRenderer::delay_samples() const noexcept {
    return scene_delay_ + backend_->block - 1;
}

std::uint32_t SceneBinauralRenderer::tail_samples() const noexcept {
    return scene_tail_ + filters().length - 1 + backend_->block - 1;
}

std::uint32_t SceneBinauralRenderer::pending_tail_samples() const noexcept {
    if (!rendered_ || drained_ || broken_) return 0;
    return backend_->remaining() + backend_->block - 1;
}

const BinauralFilterSet& SceneBinauralRenderer::filters() const noexcept { return *backend_->selected; }

RenderError SceneBinauralRenderer::select_filters(std::string_view name) {
    const auto* set = backend_->lookup(name);
    if (!set) return RenderError::unknown_binaural_filters;
    if (set->sample_rate != filters().sample_rate) return RenderError::invalid_sample_rate;
    if (!rendered_ && set != backend_->selected) backend_->clear();
    backend_->selected = set;
    return RenderError::none;
}

void SceneBinauralRenderer::drain() noexcept {
    drained_ = true;
    backend_->clear();
}

RenderError SceneBinauralRenderer::add_head_pose(std::int64_t sample, const HeadPose& pose) {
    return backend_->head.add(sample, pose) ? RenderError::none : RenderError::invalid_head_pose;
}

RenderResult SceneBinauralRenderer::flush() {
    if (drained_) return {RenderError::drained, {}};
    if (broken_) return {RenderError::backend_failure, {}};
    if (!rendered_) {
        drain();
        return {RenderError::none, {}};
    }
    broken_ = true;
    const auto tail = backend_->remaining() + backend_->block - 1;
    for (auto& instance : backend_->instances) {
        if (instance->input_end <= backend_->position) continue;
        auto scene_tail = instance->scene->flush();
        if (scene_tail.error != RenderError::none) return {scene_tail.error, {}};
        if (scene_tail.audio) instance->input = std::move(scene_tail.audio->planes);
    }
    Planes ears;
    if (const auto error = backend_->render(tail, ears);
        error != RenderError::none)
        return {error, {}};
    broken_ = false;
    drain();
    return {RenderError::none, RenderedAudio{{epoch_, filters().sample_rate, next_sample_, tail, {}}, {}, std::move(ears)}};
}

void SceneBinauralRenderer::reset(std::uint64_t new_epoch) noexcept {
    epoch_ = new_epoch;
    backend_->clear(); // The next frame builds a new instance.
    backend_->head.clear();
    next_sample_ = 0;
    rendered_ = drained_ = broken_ = false;
}

} // namespace ooa
