// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_point_rem.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace ooa;
using namespace dts_uhd_fixture::group_data;
using dts_uhd_fixture::Bits;
namespace fixture = dts_uhd_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr double right_gain = 23170.0 / 32768;

#ifdef OOA_TEST_EAR_RENDERER
const auto layout = make_layout(LayoutPreset::surround_5_1);

void check_pcm(EarRenderer& renderer, const SceneFrame& frame, unsigned start, auto expected) {
    const auto rendered = renderer.process(frame);
    CHECK(rendered.audio && rendered.audio->planes.size() == layout.size());
    CHECK(rendered.audio->info.start_sample == start && rendered.audio->info.sample_count == 512);
    for (std::size_t c = 0; c < layout.size(); ++c) {
        const auto& plane = rendered.audio->planes[c];
        CHECK(plane.size() == 512);
        for (unsigned t = 0; t < 512; ++t) {
            const double value = expected(layout[c].role, start + t) / 32768.0;
            CHECK(std::abs(plane[t] - value) < 1e-6);
        }
    }
}
#endif

void check_waveforms(const SceneFrame& frame, unsigned start) {
    const auto& data = frame.data();
    CHECK(data.info.start_sample == start && data.info.sample_count == 512);
    CHECK(data.info.sample_rate == 48000 && data.planes.size() == 2);
    for (unsigned channel : {0u, 1u}) {
        const auto* plane = frame.plane(SignalId{769 + channel});
        CHECK(plane && plane->samples.size() == 512);
        for (unsigned t = 0; t < 512; ++t)
            CHECK(plane->samples[t] == fixture::sample(channel, start + t) / 32768.0);
    }
}

void shared_alternatives() {
    const auto bytes = fixture::groups();
    std::span<const std::uint8_t> input{bytes};
    DtsUhdDirectoryProbe probe;
    DtsUhdObjects objects;
    DtsUhdSceneDecoder decoder;
#ifdef OOA_TEST_EAR_RENDERER
    auto setup = EarRenderer::create(layout, 48000, 1);
    CHECK(setup.renderer);
#endif
    for (unsigned i = 0; i < 4; ++i) {
        const auto au = probe.probe_frame(input, true);
        CHECK(au.status == DtsProbeStatus::frame_ready && au.frame.metadata.size() == 1);
        input = input.subspan(au.consumed_bytes);
        const auto md = objects.parse(au.frame.metadata.front().bytes, au.frame.sync_frame, au.frame.frame_duration);
        CHECK(md && md.sources.size() == 3);
        const unsigned start = i * 512;
        const auto result = decoder.decode(au.frame, 1, start);
        if (!result) throw std::runtime_error(std::string(result.error));
        const auto& data = result.frame->data();
        check_waveforms(*result.frame, start);
        CHECK(data.elements.size() == (i < 2 ? 2 : 1));

        // The child group's first reference occupies the least significant
        // bit. The last AU replaces both the ordering and number of references.
        const bool left = i == 0, right = i == 1 || i == 3, centre = i != 3;
        for (unsigned object_id : {7u, 11u, 15u}) {
            const bool active = object_id == 7 ? left : object_id == 11 ? right : centre;
            const unsigned channel = object_id == 15 ? 0 : 1;
            const auto s = std::ranges::find(md.sources, object_id, &DtsUhdSource::object_id);
            CHECK(s != md.sources.end() && s->active == active);
            CHECK(s->source_index == 0 && s->audio_chunk_index == 3 && s->waveform_index == channel);
            const ElementId element{1 + 256 * object_id};
            const auto e = std::ranges::find(data.elements, element, &SceneElement::id);
            CHECK((e != data.elements.end()) == active);
            if (!active) continue;
            const auto& object = std::get<MonoObject>(e->content);
            CHECK(object.signal == SignalId{769 + channel});
            const auto state = sample_physical(std::get<PhysicalRamp>(motion_at(object, start)), start);
            CHECK(state.gain == (object_id == 11 ? right_gain : 1.0));
            const double x = object_id == 7 ? -0.5 : object_id == 11 ? 0.5 : 0.0;
            CHECK(std::abs(state.position.x - x) < 1e-12 && state.position.y > 0.0 && state.position.z == 0.0);
        }
#ifdef OOA_TEST_EAR_RENDERER
        check_pcm(*setup.renderer, *result.frame, start, [=](SpeakerRole role, unsigned t) -> double {
            if (centre && role == SpeakerRole::centre) return fixture::sample(0, t);
            if (left && role == SpeakerRole::front_left) return fixture::sample(1, t);
            if (right && role == SpeakerRole::front_right) return right_gain * fixture::sample(1, t);
            return 0;
        });
#endif
    }
    CHECK(input.empty());
}

void concurrent_objects() {
    constexpr double lambda7 = 0.9978, lambda11 = 0.9999;
    constexpr double reduced_gain = 16423.0 / 32768;
    const auto bytes = fixture::shared();
    std::span<const std::uint8_t> input{bytes};
    DtsUhdDirectoryProbe probe;
    DtsUhdObjects objects;
    DtsUhdSceneDecoder decoder;
#ifdef OOA_TEST_EAR_RENDERER
    auto setup = EarRenderer::create(layout, 48000, 1);
    CHECK(setup.renderer);
#endif
    for (unsigned i = 0; i < 3; ++i) {
        const auto au = probe.probe_frame(input, true);
        CHECK(au.status == DtsProbeStatus::frame_ready && au.frame.sync_frame == (i == 0));
        CHECK(au.frame.metadata.size() == 1);
        input = input.subspan(au.consumed_bytes);
        const auto md = objects.parse(au.frame.metadata.front().bytes, au.frame.sync_frame, au.frame.frame_duration);
        CHECK(md && md.sources.size() == 3 && md.sources.front().object_id == (i == 1 ? 11u : 7u));
        const unsigned start = i * 512;
        const auto result = decoder.decode(au.frame, 1, start);
        if (!result) throw std::runtime_error(std::string(result.error));
        check_waveforms(*result.frame, start);
        const auto& elements = result.frame->data().elements;
        CHECK(elements.size() == 3);
        const auto check = [&](unsigned id, unsigned channel, unsigned code, double lambda, double x, double gain) {
            const auto s = std::ranges::find(md.sources, id, &DtsUhdSource::object_id);
            CHECK(s != md.sources.end() && s->active && s->smoothing_code == code);
            CHECK(s->source_index == 0 && s->audio_chunk_index == 3 && s->waveform_index == channel);
            const ElementId element{1 + 256 * id};
            const auto e = std::ranges::find(elements, element, &SceneElement::id);
            CHECK(e != elements.end() && std::abs(result.frame->gain_smoothing(element) - lambda) < 1e-12);
            const auto& object = std::get<MonoObject>(e->content);
            CHECK(object.signal == SignalId{769 + channel});
            const auto state = sample_physical(std::get<PhysicalRamp>(motion_at(object, start)), start);
            CHECK(state.gain == gain && std::abs(state.position.x - x) < 1e-12);
            CHECK(state.position.y > 0 && state.position.z == 0);
        };
        check(7, 1, 22, lambda7, -0.5, i == 0 ? 1.0 : reduced_gain);
        check(11, 1, 31, lambda11, i == 0 ? 0.5 : -0.5, i == 0 ? right_gain : 1.0);
        check(15, 0, 0, 0.0, 0.0, 1.0);
#ifdef OOA_TEST_EAR_RENDERER
        // TS 103 584 §5.2.4. Superpose the two step responses on FL.
        // Object 11's old FR feed decays independently after the move.
        check_pcm(*setup.renderer, *result.frame, start, [](SpeakerRole role, unsigned t) -> double {
            const auto step = [t](double lambda, unsigned at) {
                return t < at ? 0.0 : 1.0 - std::pow(lambda, t - at + 1);
            };
            if (role == SpeakerRole::front_left) {
                const double left7 = step(lambda7, 0) + (reduced_gain - 1.0) * step(lambda7, 512);
                return (left7 + step(lambda11, 512)) * fixture::sample(1, t);
            }
            if (role == SpeakerRole::front_right)
                return right_gain * (step(lambda11, 0) - step(lambda11, 512)) * fixture::sample(1, t);
            if (role == SpeakerRole::centre) return fixture::sample(0, t);
            return 0;
        });
#endif
    }
    CHECK(input.empty());
}

void static_membership() {
    auto first = header(true, {5, 6, 240});
    source(first, 0, {100}, 60, false, false);
    source(first, 1, {140}, 60, false);
    first.put(2, 3); members(first, {5, 6}, 1); first.put(1, 0);
    DtsUhdObjects objects;
    const auto initial = objects.parse(first.data, true, 512);
    CHECK(initial && initial.sources.size() == 2 && initial.sources[0].active && !initial.sources[1].active);

    auto next = header(false, {6, 5});
    next.put(5, 0b11000); // Object 6 active, holding all parameters.
    next.put(4, 0b1011); next.put(6, 54); // Object 5 inactive, update gain.
    next.put(1, 1); next.put(8, 140); next.put(2, 0); // Move to FR.
    const auto moved = objects.parse(next.data, false, 512);
    CHECK(moved && moved.sources.size() == 2 && !moved.sources[0].active && moved.sources[1].active);
    const auto& changed = moved.sources[1];
    CHECK(changed.object_id == 5 && changed.points.size() == 1);
    CHECK(changed.points[0].gain == right_gain && changed.points[0].azimuth_degrees == 30);

    auto missing = header(false, {5});
    missing.put(5, 0b11000);
    DtsUhdObjects copy(objects);
    CHECK(!copy.parse({}, false, 512));
    CHECK(!objects.parse(missing.data, false, 512)); // Member 6 is masked off but still required.
    CHECK(!objects.parse(next.data, false, 512));
    CHECK(objects.parse(first.data, true, 512));
}

void overlap_and_mask_history() {
    // §7.3.2: reverse packing order. Group 250 overrides group 224.
    DtsUhdObjects objects;
    for (unsigned fixed = 0; fixed < 4; ++fixed) {
        auto first = header(true, {7, 250, 224});
        source(first, 0, {120});
        first.put(1, fixed & 1); first.put(1, 1); members(first, {7}, 0); first.put(1, 0);
        first.put(1, fixed >> 1); first.put(1, 1); members(first, {7}, 1); first.put(1, 0);
        const auto sync = objects.parse(first.data, true, 512);
        CHECK(sync && sync.sources.size() == 1 && !sync.sources.front().active);
        // Static groups keep their packing position. Two dynamic groups
        // can swap precedence by swapping their order in the next AU.
        Bits update;
        if (fixed == 0) {
            update = header(false, {224, 250});
            update.put(8, 0x88); // Reverse order, hold both masks.
        } else if (fixed != 3) {
            update = header(false, {fixed == 1 ? 224u : 250u});
            update.put(4, 0b1000);
        }
        const auto next = objects.parse(update.data, false, 512);
        CHECK(next && next.sources.size() == 1 && next.sources.front().active == (fixed == 0));
    }

    // Within a group the last write wins. A referenced object's own
    // activity is ignored even with its group inactive (§7.8.11.1).
    auto duplicate = header(true, {7, 224});
    source(duplicate, 0, {120});
    duplicate.put(2, 1); members(duplicate, {7, 7}, 1); duplicate.put(1, 0);
    const auto masked = objects.parse(duplicate.data, true, 512);
    CHECK(masked && masked.sources.size() == 1 && !masked.sources.front().active);
    auto change = header(false, {224});
    change.put(3, 0b101); change.put(2, 2); change.put(1, 0);
    const auto enabled = objects.parse(change.data, false, 512);
    CHECK(enabled && enabled.sources.size() == 1 && enabled.sources.front().active);
    auto inactive = header(false, {224});
    inactive.put(4, 0);
    const auto disabled = objects.parse(inactive.data, false, 512);
    CHECK(disabled && disabled.sources.size() == 1 && !disabled.sources.front().active);
}

void group_lifetime() {
    auto first = header(true, {7, 224});
    source(first, 0, {120}, 60, false);
    first.put(2, 1); members(first, {7}, 0); first.put(1, 0);
    DtsUhdObjects objects;
    const auto sync = objects.parse(first.data, true, 512);
    CHECK(sync && sync.sources.size() == 1 && !sync.sources.front().active);
    auto reversed = header(false, {224, 7});
    reversed.put(4, 0b1000); reversed.put(5, 0b11000);
    DtsUhdObjects copy(objects);
    CHECK(!copy.parse(reversed.data, false, 512)); // Held reference points forward.

    auto alone = header(false, {7});
    alone.put(5, 0b11000);
    const auto ungrouped = objects.parse(alone.data, false, 512);
    CHECK(ungrouped && ungrouped.sources.size() == 1 && ungrouped.sources.front().active);
    auto rejoin = header(false, {7, 224});
    rejoin.put(5, 0b11000);
    rejoin.put(2, 3); members(rejoin, {7}, 0); rejoin.put(1, 0); // New static definition.
    const auto regrouped = objects.parse(rejoin.data, false, 512);
    CHECK(regrouped && regrouped.sources.size() == 1 && !regrouped.sources.front().active);
    CHECK(!objects.parse(rejoin.data, false, 512)); // Static group is sent only once.
}

void inherited_parent() {
    auto first = header(true, {7, 11, 224, 255});
    source(first, 0, {100}); source(first, 1, {140});
    first.put(2, 0); members(first, {7}, 1); first.put(1, 0);
    first.put(2, 2); members(first, {224}, 1); first.put(1, 0); // Inactive static parent.
    DtsUhdObjects objects;
    const auto initial = objects.parse(first.data, true, 512);
    CHECK(initial && initial.sources.size() == 2 && !initial.sources[0].active && initial.sources[1].active);

    // Insert an unrelated group before 224 and a new ancestor after it.
    // The inherited parent must still sit between child 224 and ancestor 226.
    auto inserted = header(false, {225, 224, 226});
    inserted.put(2, 1); members(inserted, {11}, 0); inserted.put(1, 0);
    inserted.put(4, 0); // Child stays inactive until enabled by its parent.
    inserted.put(2, 1); members(inserted, {255}, 1); inserted.put(1, 0);
    const auto next = objects.parse(inserted.data, false, 512);
    CHECK(next && next.sources.size() == 2);
    for (const auto& s : next.sources) CHECK(s.active == (s.object_id == 7));
    auto dropped = header(false, {225, 224});
    dropped.put(8, 0x80); // Drop 226, returning 255 to its inactive default.
    const auto silent = objects.parse(dropped.data, false, 512);
    CHECK(silent && silent.sources.size() == 2 && !silent.sources[0].active && !silent.sources[1].active);
    auto missing = header(false, {225});
    missing.put(4, 0b1000);
    CHECK(!objects.parse(missing.data, false, 512)); // Inactive parent 255 still refers to 224.
}

struct GroupStream {
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    std::vector<uhd_fixture::Presentation> presentations{{}};
    unsigned sample{};

    DtsUhdSceneResult next(std::vector<fixture::Bytes> chunks) {
        const bool sync = sample == 0;
        auto [common, set] = fixture::xll(512, sample);
        const auto bytes = uhd_fixture::frame(sync, std::move(chunks),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true, 512, 2, 0, presentations, true);
        const auto au = probe.probe_frame(bytes, true);
        CHECK(au.status == DtsProbeStatus::frame_ready);
        auto scene = decoder.decode(au.frame, 1, sample);
        sample += 512;
        return scene;
    }

    void expect_front_pair(std::vector<fixture::Bytes> chunks, bool audible) {
        const auto scene = next(std::move(chunks));
        CHECK(scene && scene.frame->data().elements.size() == (audible ? 2u : 0u));
#ifdef OOA_TEST_EAR_RENDERER
        auto setup = EarRenderer::create(layout, 48000, 1);
        CHECK(setup.renderer);
        check_pcm(*setup.renderer, *scene.frame, sample - 512, [audible](SpeakerRole role, unsigned t) {
            if (audible && role == SpeakerRole::front_left) return fixture::sample(0, t);
            if (audible && role == SpeakerRole::front_right) return fixture::sample(1, t);
            return 0;
        });
#endif
    }
};

// Replace the all-renderers flag of a fixture with a Table 7-18 header.
void for_renderer(Bits& md, bool extended, const Bits& entry, int length_delta = 0) {
    md.put(2, extended);
    const auto size = static_cast<int>(entry.count) - 1 + length_delta;
    uhd_fixture::variable(md, static_cast<unsigned>(size - 1), {8, 10, 12, 14});
    for (unsigned i = 1; i < entry.count; ++i)
        md.put(1, entry.data[i / 8] >> (7 - i % 8));
}

// The two renderer descriptions for ID 7 have independent waveforms,
// gains and directions. Only the extended one sends -A to centre. A static
// group keeps it active while another chunk supplies a common object on B.
void renderer_variants() {
    Bits basic, extended;
    source(basic, 1, {100}, 60, false);
    extended.put(3, 0b100); // Dynamic, inactive outside the group.
    extended.put(3, 6); extended.put(3, 7); extended.put(1, 0);
    uhd_fixture::variable(extended, 3, {1, 4, 4, 8});
    extended.put(8, 0); // Waveform 0, no interaction, one point.
    extended.put(2, 2); // REM.
    extended.put(2, 3); extended.put(6, 54);
    extended.put(2, 1); extended.put(8, 140); extended.put(1, 0);
    fixture::point_rem_data::mono_exception(extended, 3);
    extended.put(2, 3); extended.put(5, 0); extended.put(1, 0);
    auto pair = header(true, {7, 7, 224});
    for_renderer(pair, false, basic);
    for_renderer(pair, true, extended);
    pair.put(2, 3); members(pair, {7}, 1); pair.put(1, 0);
    auto other = header(true, {11});
    source(other, 1, {140});

    // Reverse the renderer order. Only the gain changes in the extended
    // version. The next AU omits the basic version and holds the matrix.
    auto reverse = header(false, {7, 7});
    Bits change, stay;
    change.put(4, 0b1011); change.put(6, 48); change.put(4, 0);
    stay.put(5, 0b11000);
    for_renderer(reverse, true, change);
    for_renderer(reverse, false, stay);
    auto single = header(false, {7});
    for_renderer(single, true, stay);
    for (bool explicit_ids : {false, true}) {
        GroupStream stream;
        if (explicit_ids) stream.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(224).set(11));
#ifdef OOA_TEST_EAR_RENDERER
        auto output = EarRenderer::create(layout, 48000, 1).renderer;
        CHECK(output);
#endif
        for (unsigned au = 0; au < 3; ++au) {
            const auto scene = au == 0 ? stream.next({pair.data, other.data})
                                       : stream.next({au == 1 ? reverse.data : single.data});
            if (!scene) throw std::runtime_error(std::string(scene.error));
            CHECK(scene.metadata.properties.size() == 2 && scene.frame->data().elements.size() == 2);
            const auto& point = scene.frame->data().elements.front();
            CHECK(point.id == ElementId{1 + 256 * 7} && std::get<MonoObject>(point.content).signal == SignalId{769});
            CHECK(point.layout_mixes.size() == 1 && point.layout_mixes.front().terms.size() == 1);
            const auto gain = (au ? 16423.0 : 23170.0) / 32768;
            CHECK(point.layout_mixes.front().terms[0].gain == -gain);
#ifdef OOA_TEST_EAR_RENDERER
            check_pcm(*output, *scene.frame, 512 * au, [gain](SpeakerRole role, unsigned t) -> double {
                if (role == SpeakerRole::centre) return -gain * fixture::sample(0, t);
                if (role == SpeakerRole::front_right) return fixture::sample(1, t);
                return 0;
            });
#endif
        }
    }
    // The basic variant keeps updating after a static extended entry.
    // Both headers are required to distinguish a split pair from a duplicate.
    auto basic_chunk = header(true, {7});
    for_renderer(basic_chunk, false, basic);
    auto fixed_chunk = header(true, {7, 11});
    Bits fixed;
    source(fixed, 0, {100});
    for_renderer(fixed_chunk, true, fixed);
    source(fixed_chunk, 1, {140});
    auto basic_update = header(false, {7});
    for_renderer(basic_update, false, stay);
    GroupStream fork;
    fork.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(7).set(11));
    // An unrelated basic-only object remains in the catalogue.
    auto unrelated = header(true, {15});
    for_renderer(unrelated, false, basic);
    fork.expect_front_pair({fixed_chunk.data, basic_chunk.data, unrelated.data}, true);
    fork.expect_front_pair({basic_update.data}, true);

    // A dependent AP's second packed entry is the static extended one.
    // Updating only the first (basic) entry must preserve its activation.
    GroupStream masked;
    masked.presentations.resize(2);
    masked.presentations[0].selectable = false;
    masked.presentations[1].dependencies = masked.presentations[1].explicit_lists = 1;
    masked.presentations[1].object_masks[0] = 2;
    auto dependent = header(false, {7, 7});
    dependent.put(1, 0);
    for_renderer(dependent, false, basic);
    for_renderer(dependent, true, fixed);
    Bits main;
    main.put(8, 1); uhd_fixture::variable(main, 1, {0, 2, 4, 4});
    main.put(4, 0); id(main, 11); main.put(6, 0);
    source(main, 1, {140});
    masked.expect_front_pair({dependent.data, main.data}, true);
    masked.expect_front_pair({basic_update.data}, true);

    // An explicitly excluded basic-only ID may occupy the same chunk.
    auto local = header(true, {7, 11, 15});
    source(local, 0, {100}); source(local, 1, {140});
    for_renderer(local, false, basic);
    GroupStream selected;
    selected.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(7).set(11));
    selected.expect_front_pair({local.data}, true);
    auto lower = header(false, {15, 7});
    lower.put(1, 0);
    for_renderer(lower, false, basic);
    source(lower, 0, {100});
    GroupStream dependency;
    dependency.presentations = masked.presentations;
    dependency.expect_front_pair({lower.data, main.data}, true);
    GroupStream required;
    required.presentations = masked.presentations;
    required.presentations[1].object_masks[0] = 1;
    CHECK(required.next({lower.data, main.data}).error == "unsupported_dts_uhd_renderer_type");

    for (int delta : {-1, 1}) {
        auto bad = header(true, {7, 11});
        for_renderer(bad, true, extended, delta);
        source(bad, 1, {140});
        CHECK(!DtsUhdObjects{}.parse(bad.data, true, 512));
    }
    CHECK(DtsUhdObjects{}.parse(basic_chunk.data, true, 512).error == "unsupported_dts_uhd_renderer_type");
    auto overrun = header(true, {7, 7});
    for_renderer(overrun, true, extended);
    for_renderer(overrun, false, basic, 2048);
    CHECK(DtsUhdObjects{}.parse(overrun.data, true, 512).error == "short_dts_uhd_object_metadata");
    auto duplicate = header(true, {7, 7});
    for_renderer(duplicate, true, extended);
    for_renderer(duplicate, true, extended);
    CHECK(DtsUhdObjects{}.parse(duplicate.data, true, 512).error == "duplicate_dts_uhd_object");
}

// Each renderer consumes a different waveform. B remains a raw input
// throughout the lifetime of its basic record and never enters the mix.
void renderer_waveforms() {
    for (bool fixed_basic : {false, true}) {
        Bits basic, extended, hold;
        source(basic, 1, {140}, 60, fixed_basic);
        source(extended, 0, {100}, 60, !fixed_basic);
        auto pair = header(true, {7, 7});
        for_renderer(pair, false, basic);
        for_renderer(pair, true, extended);
        auto update = header(false, {7});
        hold.put(5, 0b11000);
        for_renderer(update, fixed_basic, hold);
        GroupStream stream;
        for (auto* md : {&pair, &update}) {
            const auto scene = stream.next({md->data});
            CHECK(scene && scene.waveform_count == 2 && scene.frame->data().elements.size() == 1);
            CHECK(scene.metadata.sources.size() == 1 && scene.metadata.sources.front().waveform_index == 0);
            check_waveforms(*scene.frame, stream.sample - 512);
#ifdef OOA_TEST_EAR_RENDERER
            auto output = EarRenderer::create(layout, 48000, 1);
            CHECK(output.renderer);
            check_pcm(*output.renderer, *scene.frame, stream.sample - 512, [](SpeakerRole role, unsigned t) {
                return role == SpeakerRole::front_left ? fixture::sample(0, t) : 0;
            });
#endif
        }
        if (fixed_basic) {
            auto common = header(false, {7});
            common.put(5, 0b11000);
            CHECK(stream.next({common.data}).error == "duplicate_dts_uhd_object");
        } else CHECK(stream.next({}).error == "unbound_dts_uhd_waveform");
    }

    // A fixed common definition reserves both renderer slots, including
    // when that object is excluded from an explicit selection.
    GroupStream explicit_ids;
    explicit_ids.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(7).set(11));
    auto all = header(true, {7, 11, 15});
    source(all, 0, {100}); source(all, 1, {140}); source(all, 1, {120});
    explicit_ids.expect_front_pair({all.data}, true);
    auto conflict = header(false, {15});
    Bits hold;
    hold.put(5, 0b11000);
    for_renderer(conflict, false, hold);
    CHECK(explicit_ids.next({conflict.data}).error == "duplicate_dts_uhd_object");

    // A third signal in the same chunk still needs a real owner.
    auto pair = header(true, {7, 7});
    for (unsigned ch : {0u, 1u}) {
        Bits record;
        record.put(3, 0b111); record.put(3, 6); record.put(3, 7); record.put(1, 0);
        uhd_fixture::variable(record, 3, {1, 4, 4, 8});
        record.put(4, ch); record.put(6, 0); // One point, ordinary positioning.
        record.put(5, 0); // Default gain and direction. Hold for tick 2.
        record.put(2, 3); record.put(5, 0); record.put(1, 0);
        for_renderer(pair, ch == 0, record);
    }
    for (unsigned channels : {2u, 3u}) {
        auto [common, set] = fixture::hoa_xll(channels);
        const auto bytes = uhd_fixture::frame(true, {pair.data}, {{2, 0x40, common}, {3, 0x41, set}},
                                              true, 1024, 2, 0, {{}}, true);
        const auto au = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
        CHECK(au.status == DtsProbeStatus::frame_ready);
        const auto scene = DtsUhdSceneDecoder{}.decode(au.frame, 1, 0);
        if (channels == 2) CHECK(scene && scene.waveform_count == 2);
        else CHECK(scene.error == "unbound_dts_uhd_waveform");
    }
}

void partitioned_group_priority() {
    // The two chunks exchange places. Static 224 must still precede
    // its parent, or win a shared-member conflict by Table 7-3.
    auto right = header(true, {11, 226});
    source(right, 1, {140});
    right.put(2, 1); members(right, {11}, 1); right.put(1, 0);
    auto hold_right = header(false, {226}), hold_left = header(false, {225});
    hold_right.put(4, 0b1000); hold_left.put(4, 0b1000);
    for (bool shared : {false, true}) {
        auto left = header(true, {7, 224, 225});
        source(left, 0, {100});
        left.put(2, shared ? 3 : 2); members(left, {7}, 1); left.put(1, 0);
        left.put(2, 1); members(left, {shared ? 7u : 224u}, !shared); left.put(1, 0);
        GroupStream stream;
        stream.expect_front_pair({right.data, left.data}, true);
        stream.expect_front_pair({hold_left.data, hold_right.data}, true);
    }

    // Dynamic 224 temporarily targets 11. Restoring its original mask
    // must mute 7 again, even after the two groups stopped sharing it.
    auto pair = header(true, {7, 11, 224, 225});
    source(pair, 0, {100}, 60, true, false); source(pair, 1, {140}, 60, true, false);
    pair.put(2, 1); members(pair, {7}, 0); pair.put(1, 0);
    pair.put(2, 3); members(pair, {7}, 1); pair.put(1, 0);
    auto quiet = header(true, {15}); source(quiet, 1, {120}, 60, true, false);
    GroupStream stream;
    stream.expect_front_pair({pair.data, quiet.data}, false);
    for (unsigned id : {11u, 7u}) {
        auto change = header(false, {224});
        change.put(2, 3); members(change, {id}, id == 11); change.put(1, 0);
        stream.expect_front_pair({change.data}, id == 11);
    }
}

void partitioned_group_members() {
    // Omitted static groups 224 and 225 connect their dynamic members
    // through parent 226. The two leaves must stay in one physical chunk.
    auto tree = header(true, {7, 11, 224, 225, 226});
    source(tree, 0, {100}, 60, false); source(tree, 1, {140}, 60, false);
    tree.put(2, 2); members(tree, {7}, 1); tree.put(1, 0);
    tree.put(2, 2); members(tree, {11}, 1); tree.put(1, 0);
    tree.put(2, 3); members(tree, {224, 225}, 3); tree.put(1, 0);
    auto left = header(false, {7}), right = header(false, {11});
    left.put(5, 0b11000); right.put(5, 0b11000);
    GroupStream nested;
    CHECK(nested.next({tree.data}));
    CHECK(nested.next({left.data, right.data}).error == "invalid_dts_uhd_group_reference");

    // A new static definition in a different chunk cannot inherit the
    // previous occupant's association with 224 after ID 7 was retired.
    auto first = header(true, {7, 11, 224});
    source(first, 0, {100}, 60, false); source(first, 0, {120});
    first.put(2, 1); members(first, {11}, 1); first.put(1, 0);
    auto extra = header(true, {15}); source(extra, 1, {140});
    auto hold = header(false, {224}); hold.put(4, 8);
    auto fresh = header(false, {7}); source(fresh, 1, {140});
    auto change = header(false, {224});
    change.put(2, 3); members(change, {7}, 1); change.put(1, 0);
    GroupStream reuse;
    CHECK(reuse.next({first.data, extra.data}));
    CHECK(reuse.next({hold.data}));
    CHECK(reuse.next({hold.data, fresh.data}));
    CHECK(reuse.next({change.data}).error == "unsupported_dts_uhd_group_partition");
}

void mask_width() {
    // §7.8.9.3 caps a group at 32 even though the last variable-length
    // tier has enough code space for 34. Exercise bit 31 and long IDs.
    for (unsigned count : {32u, 33u}) {
        auto md = header(true, {7, 223, 255});
        source(md, 0, {100}); source(md, 1, {140});
        md.put(2, 1);
        uhd_fixture::variable(md, count - 1, {1, 3, 3, 4});
        for (unsigned i = 0; i < count; ++i) id(md, i == 31 ? 223 : 7);
        if (count == 33) md.put(1, 0);
        md.put(32, 0x80000000); md.put(1, 0);
        const auto parsed = DtsUhdObjects{}.parse(md.data, true, 512);
        if (count == 33) CHECK(!parsed && parsed.sources.empty());
        else CHECK(parsed && parsed.sources.size() == 2 && !parsed.sources[0].active && parsed.sources[1].active);
    }
}

void multipoint_mask() {
    // All three points of object 7 use the same bit. Holding the mask
    // keeps object 11 muted and later keeps both objects muted.
    auto triplet = header(true, {7, 11, 224});
    source(triplet, 1, {100, 120, 140});
    source(triplet, 0, {120});
    triplet.put(2, 1); members(triplet, {11, 7}, 2); triplet.put(1, 0);
    auto hold = header(false, {224});
    hold.put(4, 0b1000); // Active, same members and mask, no extension.
    auto off = header(false, {224});
    off.put(3, 0b101); off.put(2, 0); off.put(1, 0);
    DtsUhdDirectoryProbe probe;
    DtsUhdObjects objects;
    DtsUhdSceneDecoder decoder;
#ifdef OOA_TEST_EAR_RENDERER
    auto setup = EarRenderer::create(layout, 48000, 1);
    CHECK(setup.renderer);
#endif
    unsigned i = 0;
    for (const auto* md : {&triplet, &hold, &off, &hold}) {
        const auto bytes = access_unit(md->data, i);
        const auto au = probe.probe_frame(bytes, true);
        CHECK(au.status == DtsProbeStatus::frame_ready);
        const auto parsed = objects.parse(md->data, i == 0, 512);
        CHECK(parsed && parsed.sources.size() == 4);
        for (const auto& s : parsed.sources) CHECK(s.active == (i < 2 && s.object_id == 7));
        const auto scene = decoder.decode(au.frame, 1, 512 * i);
        CHECK(scene && scene.frame->data().planes.size() == 2);
        const auto& elements = scene.frame->data().elements;
        CHECK(elements.size() == (i < 2 ? 3 : 0));
        for (const auto& e : elements) CHECK(std::get<MonoObject>(e.content).signal == SignalId{770});
#ifdef OOA_TEST_EAR_RENDERER
        check_pcm(*setup.renderer, *scene.frame, 512 * i, [i](SpeakerRole role, unsigned t) {
            using enum SpeakerRole;
            const bool front = role == front_left || role == centre || role == front_right;
            return i < 2 && front ? fixture::sample(1, t) : 0;
        });
#endif
        ++i;
    }
}

void invalid_definitions() {
    const auto reject = [](const Bits& md) {
        DtsUhdObjects objects;
        const auto parsed = objects.parse(md.data, true, 512);
        CHECK(!parsed && !parsed.error.empty() && parsed.sources.empty());
        const auto bytes = access_unit(md.data, 0);
        DtsUhdDirectoryProbe probe;
        const auto au = probe.probe_frame(bytes, true);
        CHECK(au.status == DtsProbeStatus::frame_ready);
        const auto scene = DtsUhdSceneDecoder{}.decode(au.frame, 1, 0);
        CHECK(!scene && scene.stage == DtsUhdSceneStage::metadata);
    };
    for (unsigned reference : {11u, 42u, 224u}) { // Forward, dangling, self.
        auto md = header(true, {7, 224, 11});
        source(md, 0, {100});
        md.put(2, 0); members(md, {reference}, 1); md.put(1, 0); // Inactive group.
        source(md, 1, {140});
        reject(md);
    }
    auto duplicate_id = header(true, {7, 224, 224});
    source(duplicate_id, 0, {120});
    for (unsigned mask : {0u, 1u}) {
        duplicate_id.put(2, 1); members(duplicate_id, {7}, mask); duplicate_id.put(1, 0);
    }
    reject(duplicate_id);
    auto short_extension = header(true, {7, 224});
    source(short_extension, 0, {120});
    short_extension.put(2, 1); members(short_extension, {7}, 0); short_extension.put(1, 1);
    uhd_fixture::variable(short_extension, 159, {5, 7, 9, 11});
    short_extension.put(8, 0xaa);
    reject(short_extension);
}

void rejected_bindings() {
    // The two active objects cover both XLL channels. A third, masked
    // object's reference to channel 2 must still resolve.
    auto md = header(true, {7, 11, 15, 224});
    source(md, 0, {100}); source(md, 1, {140}); source(md, 2, {120});
    md.put(2, 1); members(md, {15}, 0); md.put(1, 0);
    const auto invalid = access_unit(std::move(md.data), 0);
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    const auto unbound = probe.probe_frame(invalid, true);
    CHECK(unbound.status == DtsProbeStatus::frame_ready);
    const auto missing = decoder.decode(unbound.frame, 1, 0);
    CHECK(!missing && missing.stage == DtsUhdSceneStage::binding && missing.error == "missing_dts_uhd_object_waveform");
}
} // namespace

int main() try {
    shared_alternatives();
    concurrent_objects();
    static_membership();
    overlap_and_mask_history();
    group_lifetime();
    inherited_parent();
    renderer_variants();
    renderer_waveforms();
    partitioned_group_priority();
    partitioned_group_members();
    mask_width();
    multipoint_mask();
    invalid_definitions();
    rejected_bindings();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
