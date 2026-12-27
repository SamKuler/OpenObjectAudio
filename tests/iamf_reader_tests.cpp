// SPDX-License-Identifier: Apache-2.0
// Behaviour of the IAMF adapter on authored LPCM streams: pre-render element
// PCM and identity, parameter subblock times, scene binding, chunking, reset,
// end of stream, and rejection of malformed or unsupported input.
#include "fixtures/iamf_stream.hpp"
#include "../src/iamf/obu.hpp"
#include "ooa/iamf_reader.hpp"

#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <variant>

using namespace iamf_fixture;
using namespace ooa;

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr unsigned frame = 480;
constexpr unsigned frames = 4;
constexpr unsigned object_element_id = 10, bed_element_id = 20;
constexpr unsigned position_id = 40, object_gain_id = 30, bed_gain_id = 31, output_gain_id = 32;

struct Options {
    std::vector<unsigned> object_substreams{0, 1}; // object 0, object 1
    std::int16_t object_gain_q78 = 0;
    std::optional<GainSubblock> object_gain_block;
    unsigned first_subblock = frame / 2; // samples of the first (STEP) subblock
    unsigned second_animation = 3;       // INTER_LINEAR; 0 holds the target as a STEP
    std::string_view codec = "ipcm";
    std::uint32_t sample_rate = 48000;
    unsigned primary_profile = 4;
    bool mix_presentation = true;
    unsigned element_codec = 1;
    unsigned object_id = object_element_id;
    std::optional<unsigned> mixed_object_element; // Element ID the mix presentation names
    unsigned bed_id = bed_element_id;
    unsigned position = position_id;
    unsigned position_rate = 48000;
    // Position subblocks of unit u on the position clock; empty: the default above.
    std::function<std::vector<PolarSubblock>(unsigned)> positions;
    std::optional<Bytes> sequence_extension, codec_extension;
    bool layered_bed = false; // stereo base layer plus a 5.1 enhancement layer
    bool omit_last_bed = false;
    std::vector<std::pair<std::string_view, std::string_view>> labels; // of mix presentation 100
    bool second_presentation = false; // mix presentation 200: the bed alone
};

// Objects carry signals 0 and 1, the stereo bed signals 2 and 3; each signal
// has its own frequency and polarity. Object positions step to (30 + 10 u, 0)
// for the first subblock of unit u, then move linearly to (-60 - u, 15).
Bytes stream(const Options& o = {}) {
    Bytes out;
    const auto header = ia_sequence_header(o.primary_profile, o.primary_profile);
    append(out, o.sequence_extension ? with_extension(header, *o.sequence_extension) : header);
    const auto codec = lpcm_codec_config(1, frame, 16, o.sample_rate, o.codec);
    append(out, o.codec_extension ? with_extension(codec, *o.codec_extension) : codec);
    append(out, object_element(o.object_id, o.element_codec, o.object_substreams));
    if (o.layered_bed)
        append(out, layered_channel_element(o.bed_id, 1, {2, 3, 4, 5}, {{1, 1, 1}, {2, 3, 1}}));
    else
        append(out, channel_element(o.bed_id, 1, {2}, 1, 1));
    if (o.mix_presentation)
        append(out, mix_presentation_obu(100, 48000,
                                         {{o.mixed_object_element.value_or(o.object_id), object_gain_id,
                                           o.object_gain_q78, o.position, {{30, 0, 127}, {-30, 0, 127}},
                                           o.position_rate},
                                          {o.bed_id, bed_gain_id, 0, {}, {}}},
                                         output_gain_id, o.labels));
    if (o.second_presentation)
        append(out, mix_presentation_obu(200, 48000, {{o.bed_id, 50, -6 * 256, {}, {}}}, 51));
    const unsigned ticks = frame * o.position_rate / 48000;
    for (unsigned u = 0; u < frames; ++u) {
        append(out, obu(temporal_delimiter, {}));
        std::vector<PolarSubblock> blocks;
        if (o.positions) {
            blocks = o.positions(u);
        } else {
            const Polar step{30 + 10 * int(u), 0, 127}, target{-60 - int(u), 15, 100};
            const unsigned first = o.first_subblock * o.position_rate / 48000;
            blocks = {{first, 0, {step, {-step.azimuth, 0, 127}}},
                      {ticks - first, o.second_animation, {target, {-target.azimuth, 15, 100}}}};
        }
        append(out, polar_block(o.position, blocks));
        if (o.object_gain_block) append(out, gain_block(object_gain_id, {*o.object_gain_block}));
        for (unsigned object = 0; object < 2; ++object) {
            std::vector<std::int16_t> pcm(frame);
            for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(object, std::int64_t(u) * frame + n);
            append(out, lpcm_frame(object, pcm));
        }
        if (o.omit_last_bed && u + 1 == frames) break;
        std::vector<std::int16_t> stereo(2 * frame);
        for (unsigned n = 0; n < frame; ++n) {
            stereo[2 * n] = o.layered_bed ? 0 : tone(2, std::int64_t(u) * frame + n);
            stereo[2 * n + 1] = o.layered_bed ? 0 : tone(3, std::int64_t(u) * frame + n);
        }
        append(out, lpcm_frame(2, stereo));
        if (o.layered_bed) { // The enhancement layer alone carries identifiable signals.
            std::vector<std::int16_t> pair(2 * frame), mono(frame);
            for (unsigned n = 0; n < frame; ++n) pair[2 * n] = pair[2 * n + 1] = mono[n] = tone(7, n);
            append(out, lpcm_frame(3, pair));
            append(out, lpcm_frame(4, mono));
            append(out, lpcm_frame(5, mono));
        }
    }
    return out;
}

std::vector<IamfFrame> drain(IamfReader& reader) {
    std::vector<IamfFrame> result;
    while (auto f = reader.pop()) result.push_back(std::move(*f));
    return result;
}

std::vector<IamfFrame> decode(IamfReader& reader, const Bytes& bytes, std::size_t chunk = 0) {
    std::vector<IamfFrame> result;
    if (!chunk) chunk = bytes.size();
    std::mt19937 random(7);
    for (std::size_t at = 0; at < bytes.size();) {
        const auto size = chunk == 1000000 ? 1 + random() % 97 : chunk;
        const auto n = std::min(size, bytes.size() - at);
        const auto status = reader.push(std::span(bytes).subspan(at, n));
        CHECK(status == IamfStatus::ok || status == IamfStatus::need_input);
        at += n;
        for (auto& f : drain(reader)) result.push_back(std::move(f));
    }
    const auto status = reader.finish();
    CHECK(status == IamfStatus::ok || status == IamfStatus::end_of_stream);
    for (auto& f : drain(reader)) result.push_back(std::move(f));
    return result;
}

std::vector<IamfFrame> decode(const Bytes& bytes, std::size_t chunk = 0, IamfReaderConfig config = {}) {
    IamfReader reader(config);
    return decode(reader, bytes, chunk);
}

const IamfElementFrame& element(const IamfFrame& f, unsigned id) {
    for (const auto& e : f.elements)
        if (e.element_id == id) return e;
    throw std::runtime_error("missing element");
}

void test_element_pcm_and_identity() {
    IamfReader reader;
    const auto result = decode(reader, stream());
    CHECK(reader.mix_presentation_id() == 100u);
    const auto& infos = reader.elements();
    CHECK(infos.size() == 2);
    CHECK(infos[0].id == object_element_id && infos[0].type == IamfElementType::object_based &&
          infos[0].channels == 2 && infos[0].position_parameter_id == position_id &&
          infos[0].mix_gain_parameter_id == object_gain_id && !infos[0].loudspeaker_layout);
    CHECK(infos[1].id == bed_element_id && infos[1].type == IamfElementType::channel_based &&
          infos[1].channels == 2 && infos[1].loudspeaker_layout == 1u && !infos[1].position_parameter_id);
    CHECK(result.size() == frames);
    for (unsigned u = 0; u < frames; ++u) {
        const auto& f = result[u];
        CHECK(f.unit == u && f.info.start_sample == std::int64_t(u) * frame && f.info.sample_count == frame &&
              f.info.sample_rate == 48000 && !f.info.codec_valid.begin);
        unsigned signal = 0;
        for (unsigned id : {object_element_id, bed_element_id}) {
            const auto& e = element(f, id);
            CHECK(e.planes.size() == 2);
            for (unsigned c = 0; c < 2; ++c, ++signal) {
                CHECK(e.planes[c].id == iamf_signal_id(id, c));
                for (unsigned n = 0; n < frame; ++n)
                    CHECK(e.planes[c].samples[n] == tone(signal, std::int64_t(u) * frame + n) / 32768.0f);
            }
        }
    }
    // Object identity follows the element's substream order.
    const auto swapped = decode(stream({.object_substreams = {1, 0}}));
    const auto& objects = element(swapped[0], object_element_id).planes;
    CHECK(objects[0].samples[1] == tone(1, 1) / 32768.0f && objects[1].samples[1] == tone(0, 1) / 32768.0f);
}

// A parameter block carries an ID, so every use must agree on its syntax
// and clock, including references in a different mix presentation.
void test_parameter_identity() {
    const auto check = [](Bytes prefix, const Bytes& definition) {
        const auto at = prefix.size();
        append(prefix, definition);
        IamfDiagnostic d;
        IamfDescriptors catalogue;
        CHECK(describe_iamf(prefix, true, catalogue, d) == IamfStatus::invalid_data);
        CHECK(d.byte_offset == at && d.stage == IamfStage::obu);
        IamfReader reader;
        const auto bytes = std::span(prefix);
        CHECK(reader.push(bytes.first(at + 1)) == IamfStatus::need_input);
        CHECK(reader.push(bytes.subspan(at + 1)) == IamfStatus::invalid_data);
        CHECK(reader.diagnostic().byte_offset == at && !reader.pop());
        reader.reset();
        CHECK(decode(reader, stream()).size() == frames);
    };
    Bytes sequence = ia_sequence_header();
    append(sequence, lpcm_codec_config(1, frame));
    append(sequence, layered_channel_element(10, 1, {0, 1, 2, 3}, {{1, 1, 1}, {2, 3, 1}},
                                             ScalableParameters{0, 48000, frame, 0, 0, 51}));
    append(sequence, object_element(20, 1, {4}));
    check(sequence, mix_presentation_obu(100, 48000, {{10, 0}}, 30));
    check(sequence, mix_presentation_obu(100, 48000, {{10, 30}}, 51));
    append(sequence, mix_presentation_obu(100, 48000, {{10, 30}}, 31));
    check(sequence, mix_presentation_obu(101, 24000, {{10, 30}}, 32));
    check(sequence, mix_presentation_obu(102, 48000, {{20, 32, 0, 31, {{0, 0, 127}}}}, 33));
}

// Element ID 0 and position parameter ID 0 are valid IAMF IDs.
void test_zero_element_and_parameter_ids() {
    IamfReader reader;
    const auto result = decode(reader, stream({.second_animation = 0, .object_id = 0, .bed_id = 1, .position = 0}));
    const auto& infos = reader.elements();
    CHECK(infos.size() == 2 && infos[0].id == 0 && infos[0].position_parameter_id == 0u && infos[1].id == 1);
    CHECK(result.size() == frames);
    std::set<std::uint64_t> signals;
    for (const auto& f : result) {
        const auto& objects = element(f, 0);
        CHECK(objects.position && objects.position->id == 0 && objects.position->subblocks.size() == 2);
        for (unsigned c = 0; c < 2; ++c) {
            CHECK(objects.planes[c].id == iamf_signal_id(0, c) && objects.planes[c].id != SignalId{});
            for (unsigned n = 0; n < frame; ++n)
                CHECK(objects.planes[c].samples[n] == tone(c, std::int64_t(f.unit) * frame + n) / 32768.0f);
        }
        CHECK(f.scene && !f.binding_error);
        const auto& data = f.scene->data();
        CHECK(data.planes.size() == 4 && data.elements.size() == 3);
        std::set<std::uint64_t> ids;
        for (const auto& plane : data.planes) signals.insert(static_cast<std::uint64_t>(plane.id));
        for (const auto& e : data.elements) ids.insert(static_cast<std::uint64_t>(e.id));
        CHECK(ids.size() == 3 && !ids.contains(0));
        const auto& object = std::get<MonoObject>(data.elements[0].content);
        CHECK(data.elements[0].id == iamf_element_id(0, 0) && object.signal == iamf_signal_id(0, 0) &&
              std::get<IamfPositionRamp>(object.initial).values[0].start == 30 + 10.0 * double(f.unit));
    }
    CHECK(signals.size() == 4 && !signals.contains(0));
}

void test_parameter_times_and_scene_binding() {
    const auto result = decode(stream());
    for (unsigned u = 0; u < frames; ++u) {
        const auto& e = element(result[u], object_element_id);
        CHECK(e.position && e.position->type == IamfParameterType::polar && e.position->rate == 48000 &&
              e.position->subblocks.size() == 2);
        const auto& [step, move] = std::pair(e.position->subblocks[0], e.position->subblocks[1]);
        const std::int64_t start = std::int64_t(u) * frame;
        CHECK(step.begin_sample == start && step.end_sample == start + frame / 2 && step.block_start_sample == start &&
              step.begin_tick == 0 && step.duration_ticks == frame / 2 && step.animation == IamfAnimation::step);
        CHECK(move.begin_sample == start + frame / 2 && move.end_sample == start + frame &&
              move.block_start_sample == start && move.begin_tick == frame / 2 && move.duration_ticks == frame / 2 &&
              move.animation == IamfAnimation::linear);
        CHECK(step.values[0][0].start == 30 + 10.0 * u && step.values[1][0].start == -(30 + 10.0 * u));
        // INTER_LINEAR starts where the previous subblock ended.
        CHECK(move.values[0][0].start == 30 + 10.0 * u && move.values[0][0].end == -60.0 - u &&
              move.values[0][1].end == 15 && std::abs(move.values[0][2].end - 100 / 127.0) < 1e-6);
        CHECK(e.mix_gain.defaulted && e.mix_gain.id == object_gain_id);
        // Each object takes one IAMF position ramp per subblock, with the
        // subblock's own times: the step, then the move along the great circle.
        const auto& scene = result[u].scene;
        CHECK(scene && !result[u].binding_error);
        const auto& object = std::get<MonoObject>(scene->data().elements[1].content);
        CHECK(object.signal == iamf_signal_id(object_element_id, 1) && object.updates.size() == 1 &&
              object.iamf_gains.empty());
        const auto& held = std::get<IamfPositionRamp>(object.initial);
        const auto& moving = std::get<IamfPositionRamp>(object.updates[0]);
        CHECK(held.coordinates == IamfCoordinates::polar && held.begin_sample == start &&
              held.end_sample == start + frame / 2 && held.values[0].shape == IamfCurveShape::step &&
              held.values[0].start == -(30 + 10.0 * u));
        CHECK(moving.begin_sample == start + frame / 2 && moving.end_sample == start + frame &&
              moving.values[0].shape == IamfCurveShape::linear && moving.values[0].start == -(30 + 10.0 * u) &&
              moving.values[0].end == 60.0 + u && moving.values[1].end == 15 &&
              std::abs(moving.values[2].end - 100 / 127.0) < 1e-6);
        // Halfway along, the direction lies on the great circle, not between the azimuths.
        const auto halfway = iamf_position_at(moving, start + 3 * frame / 4);
        CHECK(std::abs(halfway[2] - (1 + 100 / 127.0) / 2) < 1e-6 && halfway[1] > 7.5);
    }
    // Held positions bind: each object starts at the step position, then steps to the target.
    const auto held = decode(stream({.second_animation = 0}));
    for (unsigned u = 0; u < frames; ++u) {
        const auto& scene = held[u].scene;
        CHECK(scene && !held[u].binding_error);
        const auto& data = scene->data();
        CHECK(data.planes.size() == 4 && data.elements.size() == 3);
        const auto& object = std::get<MonoObject>(data.elements[0].content);
        CHECK(data.elements[0].id == iamf_element_id(object_element_id, 0) &&
              object.signal == iamf_signal_id(object_element_id, 0));
        const auto& initial = std::get<IamfPositionRamp>(object.initial);
        CHECK(initial.begin_sample == std::int64_t(u) * frame && initial.values[0].start == 30 + 10.0 * u &&
              initial.values[0].shape == IamfCurveShape::step);
        CHECK(object.updates.size() == 1);
        const auto& update = std::get<IamfPositionRamp>(object.updates[0]);
        CHECK(update.begin_sample == std::int64_t(u) * frame + frame / 2 && update.values[0].start == -60.0 - u &&
              update.values[1].start == 15 && update.values[0].shape == IamfCurveShape::step);
        const auto& bed = std::get<DirectSpeakers>(data.elements[2].content);
        CHECK(bed.layout.size() == 2 && bed.layout[0].role == SpeakerRole::front_left &&
              bed.signals[1] == iamf_signal_id(bed_element_id, 1));
    }
    // Moving the boundary between the subblocks moves the update.
    const auto shifted = decode(stream({.first_subblock = frame / 4, .second_animation = 0}));
    const auto& object = std::get<MonoObject>(shifted[1].scene->data().elements[0].content);
    CHECK(std::get<IamfPositionRamp>(object.updates[0]).begin_sample == frame + frame / 4);
    // A constant element gain enters each object once, as a track in dB.
    const auto quieter = decode(stream({.object_gain_q78 = -6 * 256, .second_animation = 0}));
    const auto& gained = std::get<MonoObject>(quieter[0].scene->data().elements[0].content);
    CHECK(gained.iamf_gains.size() == 1 && gained.iamf_gains[0].size() == 1 &&
          gained.iamf_gains[0][0].gain_db.shape == IamfCurveShape::step && gained.iamf_gains[0][0].gain_db.start == -6);
    CHECK(iamf_gain_db_at(gained.iamf_gains[0], frame - 1) == -6);
    // An animated element gain binds as its subblock: 0 dB to -12 dB over the unit.
    const auto animated = decode(stream({.object_gain_block = GainSubblock{frame, 1, 0, -12 * 256}, .second_animation = 0}));
    CHECK(animated[0].scene && !animated[0].binding_error);
    const auto& gain = element(animated[0], object_element_id).mix_gain;
    CHECK(!gain.defaulted && gain.subblocks.size() == 1 && gain.subblocks[0].animation == IamfAnimation::linear &&
          gain.subblocks[0].values[0][0].end == -12);
    const auto& ramped = std::get<MonoObject>(animated[0].scene->data().elements[0].content);
    CHECK(ramped.iamf_gains.size() == 1 && ramped.iamf_gains[0][0].gain_db.shape == IamfCurveShape::linear &&
          ramped.iamf_gains[0][0].begin_sample == 0 && ramped.iamf_gains[0][0].end_sample == frame);
    CHECK(iamf_gain_db_at(ramped.iamf_gains[0], frame / 2) == -6);
    CHECK(element(animated[0], object_element_id).planes[0].samples == element(result[0], object_element_id).planes[0].samples);
}

// One channel element of each IAMF loudspeaker layout 0 to 8 (IAMF section
// 3.6.1), coded as IAMF orders substreams (section 3.6.2.3): the coupled
// pairs, then centre and LFE. Channel k, in the order of the layout's
// loudspeaker list as liboar takes it, carries tone k. Each bed binds with
// every plane on its own loudspeaker and the element's -6 dB mix gain as a
// track; a binaural element (layout 9) does not bind.
void test_named_beds() {
    using enum SpeakerRole;
    struct Layout {
        unsigned code;
        std::vector<unsigned> coded; // Output position of each coded channel.
        unsigned coupled;
        std::vector<SpeakerRole> roles;
    };
    const std::vector<SpeakerRole> five{front_left, front_right, centre, lfe, surround_left, surround_right};
    const std::vector<SpeakerRole> seven{front_left, front_right, centre, lfe, side_left, side_right, rear_left, rear_right};
    auto with = [](std::vector<SpeakerRole> base, std::initializer_list<SpeakerRole> more) {
        base.insert(base.end(), more);
        return base;
    };
    const std::vector<Layout> layouts{
        {0, {0}, 0, {centre}},
        {1, {0, 1}, 1, {front_left, front_right}},
        {2, {0, 1, 4, 5, 2, 3}, 2, five},
        {3, {0, 1, 4, 5, 6, 7, 2, 3}, 3, with(five, {top_front_left, top_front_right})},
        {4, {0, 1, 4, 5, 6, 7, 8, 9, 2, 3}, 4, with(five, {top_front_left, top_front_right, top_rear_left, top_rear_right})},
        {5, {0, 1, 4, 5, 6, 7, 2, 3}, 3, seven},
        {6, {0, 1, 4, 5, 6, 7, 8, 9, 2, 3}, 4, with(seven, {top_front_left, top_front_right})},
        {7, {0, 1, 4, 5, 6, 7, 8, 9, 10, 11, 2, 3}, 5,
         with(seven, {top_front_left, top_front_right, top_rear_left, top_rear_right})},
        {8, {0, 1, 4, 5, 2, 3}, 2, {front_left, front_right, centre, lfe, top_front_left, top_front_right}},
        {9, {0, 1}, 1, {}}, // Binaural.
    };
    for (const auto& layout : layouts) {
        const unsigned substreams = unsigned(layout.coded.size()) - layout.coupled;
        std::vector<unsigned> ids(substreams);
        for (unsigned i = 0; i < substreams; ++i) ids[i] = i;
        Bytes bytes;
        append(bytes, ia_sequence_header());
        append(bytes, lpcm_codec_config(1, frame));
        append(bytes, channel_element(20, 1, ids, layout.code, layout.coupled));
        append(bytes, mix_presentation_obu(100, 48000, {{20, 31, -6 * 256, {}, {}}}, 32));
        for (unsigned u = 0; u < 2; ++u) {
            append(bytes, obu(temporal_delimiter, {}));
            std::size_t channel = 0;
            for (unsigned i = 0; i < substreams; ++i) {
                const unsigned width = i < layout.coupled ? 2 : 1;
                std::vector<std::int16_t> pcm(width * frame);
                for (unsigned n = 0; n < frame; ++n)
                    for (unsigned w = 0; w < width; ++w)
                        pcm[width * n + w] = tone(layout.coded[channel + w], std::int64_t(u) * frame + n);
                append(bytes, lpcm_frame(i, pcm));
                channel += width;
            }
        }
        const auto result = decode(bytes);
        CHECK(result.size() == 2);
        for (const auto& f : result) {
            const auto& planes = element(f, 20).planes;
            CHECK(planes.size() == layout.coded.size());
            for (std::size_t k = 0; k < planes.size(); ++k)
                for (unsigned n = 0; n < frame; n += 7)
                    CHECK(planes[k].samples[n] == tone(unsigned(k), std::int64_t(f.unit) * frame + n) / 32768.0f);
            if (layout.roles.empty()) {
                CHECK(!f.scene && f.binding_error && f.binding_error->stage == IamfStage::binding &&
                      f.binding_error->status == IamfStatus::unsupported && f.binding_error->element_id == 20);
                continue;
            }
            CHECK(f.scene && !f.binding_error);
            const auto& bed = std::get<DirectSpeakers>(f.scene->data().elements[0].content);
            CHECK(bed.layout.size() == layout.roles.size());
            for (std::size_t k = 0; k < layout.roles.size(); ++k)
                CHECK(bed.layout[k].role == layout.roles[k] && bed.signals[k] == iamf_signal_id(20, unsigned(k)));
            CHECK(bed.iamf_gains.size() == 1 && bed.iamf_gains[0].size() == 1 &&
                  bed.iamf_gains[0][0].gain_db.shape == IamfCurveShape::step && bed.iamf_gains[0][0].gain_db.start == -6);
        }
    }
}

// Two mono substreams can add up to two channels too. Neither that split
// nor a binaural layer in a scalable stream represents a coupled ear pair.
void test_binaural_layout_declarations() {
    for (const auto& element : {channel_element(20, 1, {0, 1}, 9, 0),
                                layered_channel_element(20, 1, {0, 1}, {{0, 1, 0}, {9, 1, 0}}),
                                layered_channel_element(20, 1, {0, 1, 2, 3}, {{9, 1, 1}, {2, 3, 1}})}) {
        auto bytes = ia_sequence_header();
        append(bytes, lpcm_codec_config(1, frame));
        const auto offset = bytes.size();
        append(bytes, element);
        append(bytes, mix_presentation_obu(100, 48000, {{20, 31, 0, {}, {}}}, 32));
        IamfDescriptors descriptors;
        IamfDiagnostic d;
        CHECK(describe_iamf(bytes, true, descriptors, d) == IamfStatus::invalid_data);
        CHECK(d.stage == IamfStage::obu && d.byte_offset == offset && d.element_id == 20);
    }
}

// Scene-based elements (IAMF section 3.6.3) bind as HOA scenes: plane k is
// ACN k with its order and degree, SN3D, the mix gain as an IAMF gain.
// First order with every channel from its own substream, and third order
// with sixteen channels from nine substreams in another order, five of them
// silent (channel_mapping 255).
void test_ambisonics() {
    // One coupled stream, two input columns. Q15 rows produce W = L/2,
    // Y = -R/2, Z = (L+R)/4 and X = (R-L)/2.
    auto projected = [](Bytes matrix) {
        Bytes payload{30, 1 << 5, 1, 1, 40, 0, 1, 4, 1, 1};
        append(payload, matrix);
        return obu(audio_element, payload);
    };
    auto with_element = [](const Bytes& el) {
        auto bytes = ia_sequence_header();
        append(bytes, lpcm_codec_config(1, frame));
        append(bytes, el);
        append(bytes, mix_presentation_obu(100, 48000, {{30, 31, -6 * 256, {}, {}}}, 32));
        append(bytes, obu(temporal_delimiter, {}));
        return bytes;
    };
    Bytes matrix;
    for (int q : {16384, 0, 8192, -16384, 0, -16384, 8192, 16384}) be16(matrix, std::uint16_t(q));
    auto input = with_element(projected(matrix));
    std::vector<std::int16_t> stereo;
    for (unsigned i = 0; i < frame; ++i) {
        stereo.push_back(tone(0, i));
        stereo.push_back(tone(1, i));
    }
    append(input, lpcm_frame(40, stereo));
    const auto projected_frames = decode(input);
    CHECK(projected_frames.size() == 1 && projected_frames.front().scene);
    const auto& projected_hoa = std::get<HoaScene>(projected_frames.front().scene->data().elements.at(0).content);
    CHECK(projected_hoa.components.size() == 4 && projected_hoa.iamf_gains.at(0).at(0).gain_db.start == -6);
    const auto& projected_pcm = element(projected_frames.front(), 30).planes;
    for (unsigned i = 0; i < frame; ++i) {
        const auto l = tone(0, i) / 32768.0f, r = tone(1, i) / 32768.0f;
        unsigned k = 0;
        for (const auto want : {l / 2, -r / 2, (l + r) / 4, (r - l) / 2})
            CHECK(projected_pcm.at(k++).samples.at(i) == want);
    }
    matrix.pop_back();
    const auto reject = [&](const Bytes& invalid) {
        IamfDescriptors directory;
        IamfDiagnostic diag;
        const auto bytes = with_element(invalid);
        CHECK(describe_iamf(bytes, true, directory, diag) == IamfStatus::invalid_data);
        CHECK(diag.stage == IamfStage::obu && diag.element_id == 30 &&
              diag.byte_offset == ia_sequence_header().size() + lpcm_codec_config(1, frame).size());
        IamfReader reader;
        CHECK(reader.push(bytes) == IamfStatus::invalid_data && !reader.pop());
        const auto& d = reader.diagnostic();
        CHECK(d.message == diag.message && d.element_id == diag.element_id && d.byte_offset == diag.byte_offset);
        return diag.message;
    };
    const auto short_matrix = reject(projected(matrix));
    const auto bad_source = reject(ambisonics_element(30, 1, {40}, {0, 1, 255, 0}));
    CHECK(short_matrix.find("truncated") != std::string::npos);
    CHECK(bad_source.find("mapping") != std::string::npos && bad_source.find("truncated") == std::string::npos);

    struct Case {
        std::vector<std::uint8_t> mapping;
        unsigned substreams;
    };
    const std::vector<Case> cases{
        {{0, 1, 2, 3}, 4},
        {{8, 255, 7, 6, 5, 255, 4, 3, 2, 255, 1, 0, 255, 255, 3, 8}, 9},
    };
    for (const auto& c : cases) {
        std::vector<unsigned> ids(c.substreams);
        for (unsigned i = 0; i < c.substreams; ++i) ids[i] = 40 + i;
        Bytes bytes;
        append(bytes, ia_sequence_header());
        append(bytes, lpcm_codec_config(1, frame));
        append(bytes, ambisonics_element(30, 1, ids, c.mapping));
        append(bytes, mix_presentation_obu(100, 48000, {{30, 31, -6 * 256, {}, {}}}, 32));
        for (unsigned u = 0; u < 2; ++u) {
            append(bytes, obu(temporal_delimiter, {}));
            for (unsigned i = 0; i < c.substreams; ++i) {
                std::vector<std::int16_t> pcm(frame);
                for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(i, std::int64_t(u) * frame + n);
                append(bytes, lpcm_frame(40 + i, pcm));
            }
        }
        const auto result = decode(bytes);
        CHECK(result.size() == 2);
        for (const auto& f : result) {
            const auto& planes = element(f, 30).planes;
            CHECK(planes.size() == c.mapping.size());
            for (std::size_t k = 0; k < planes.size(); ++k) {
                CHECK(planes[k].id == iamf_signal_id(30, unsigned(k)));
                for (unsigned n = 0; n < frame; ++n) {
                    const float expected =
                        c.mapping[k] == 255 ? 0.0f : tone(c.mapping[k], std::int64_t(f.unit) * frame + n) / 32768.0f;
                    CHECK(planes[k].samples[n] == expected);
                }
            }
            CHECK(f.scene && !f.binding_error && f.scene->data().elements.size() == 1);
            const auto& element = f.scene->data().elements[0];
            CHECK(element.id == iamf_element_id(30, 0));
            const auto& hoa = std::get<HoaScene>(element.content);
            CHECK(hoa.normalization == HoaNormalization::sn3d && hoa.components.size() == c.mapping.size());
            for (std::uint32_t k = 0; k < hoa.components.size(); ++k) {
                const auto& component = hoa.components[k];
                const auto n = static_cast<std::uint32_t>(std::sqrt(double(k)));
                CHECK(component.signal == iamf_signal_id(30, k) && component.order == n &&
                      component.degree == std::int32_t(k) - std::int32_t(n * n + n));
            }
            CHECK(hoa.iamf_gains.size() == 1 && hoa.iamf_gains[0].size() == 1 &&
                  hoa.iamf_gains[0][0].gain_db.shape == IamfCurveShape::step && hoa.iamf_gains[0][0].gain_db.start == -6);
        }
    }
}

// Positions on a 32 kHz clock against 48 kHz audio: a subblock boundary at
// tick t applies from sample floor(t * 48000 / 32000) of its parameter block.
void test_parameter_clock_conversion() {
    const Polar left{30, 0, 127}, right{-30, 0, 127};
    auto moving = [&](unsigned) {
        return std::vector<PolarSubblock>{{1, 0, {left, right}}, {2, 3, {right, left}}, {317, 0, {right, left}}};
    };
    const auto bytes = stream({.position_rate = 32000, .positions = moving});
    const auto whole = decode(bytes);
    CHECK(whole.size() == frames);
    for (std::size_t chunk : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{1000000}}) {
        const auto result = chunk ? decode(bytes, chunk) : whole;
        for (unsigned u = 0; u < frames; ++u) {
            const auto& p = *element(result[u], object_element_id).position;
            const std::int64_t start = std::int64_t(u) * frame;
            CHECK(p.rate == 32000 && p.subblocks.size() == 3);
            // Ticks [0, 1), [1, 3), [3, 320) become samples [0, 1), [1, 4), [4, 480).
            const std::int64_t bounds[]{0, 1, 4, 480};
            for (unsigned s = 0; s < 3; ++s)
                CHECK(p.subblocks[s].begin_sample == start + bounds[s] && p.subblocks[s].end_sample == start + bounds[s + 1] &&
                      p.subblocks[s].block_start_sample == start);
            CHECK(p.subblocks[1].animation == IamfAnimation::linear && p.subblocks[1].values[0][0].start == 30 &&
                  p.subblocks[1].values[0][0].end == -30);
        }
    }
    // The step at tick 1 binds to sample 1 of each unit.
    auto stepping = [&](unsigned) { return std::vector<PolarSubblock>{{1, 0, {left, right}}, {319, 0, {right, left}}}; };
    const auto held = decode(stream({.position_rate = 32000, .positions = stepping}));
    for (unsigned u = 0; u < frames; ++u) {
        const auto& object = std::get<MonoObject>(held[u].scene->data().elements[0].content);
        CHECK(object.updates.size() == 1);
        const auto& update = std::get<IamfPositionRamp>(object.updates[0]);
        CHECK(update.begin_sample == std::int64_t(u) * frame + 1 && update.values[0].start == -30);
    }
}

bool same(const std::vector<IamfFrame>& a, const std::vector<IamfFrame>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].info.start_sample != b[i].info.start_sample || a[i].elements.size() != b[i].elements.size())
            return false;
        for (std::size_t e = 0; e < a[i].elements.size(); ++e) {
            const auto& x = a[i].elements[e];
            const auto& y = b[i].elements[e];
            if (x.element_id != y.element_id || x.planes.size() != y.planes.size()) return false;
            for (std::size_t c = 0; c < x.planes.size(); ++c)
                if (x.planes[c].id != y.planes[c].id || x.planes[c].samples != y.planes[c].samples) return false;
            if (x.position.has_value() != y.position.has_value()) return false;
            if (x.position) {
                if (x.position->subblocks.size() != y.position->subblocks.size()) return false;
                for (std::size_t s = 0; s < x.position->subblocks.size(); ++s)
                    if (x.position->subblocks[s].begin_sample != y.position->subblocks[s].begin_sample ||
                        x.position->subblocks[s].end_sample != y.position->subblocks[s].end_sample ||
                        x.position->subblocks[s].values[0][0].end != y.position->subblocks[s].values[0][0].end)
                        return false;
            }
        }
    }
    return true;
}

// LPCM at the rates IAMF allows besides 48 kHz, 16- to 32-bit: element PCM,
// unit times and the parameter subblocks of a 1 kHz clock, which land at
// floor(ticks * rate / 1000) (IAMF section 7.5), bound to the scene model.
// A rate IAMF does not allow LPCM is refused before decoding.
void test_sample_rates() {
    for (const auto& [rate, size] : {std::pair{16000u, 16u}, {32000u, 24u}, {44100u, 16u}, {96000u, 32u}}) {
        const auto r = rate_stream(rate, 3, size);
        IamfDescriptors described;
        IamfDiagnostic diagnostic;
        CHECK(describe_iamf(r.bytes, true, described, diagnostic) == IamfStatus::ok &&
              described.codecs[0].sample_rate == rate && described.codecs[0].sample_size == size);
        CHECK(!iamf_presentation_support(r.bytes));
        IamfReader reader;
        const auto decoded = decode(reader, r.bytes);
        CHECK(decoded.size() == 3 && reader.elements().size() == 2);
        for (const auto& e : reader.elements()) CHECK(e.sample_rate == rate && e.samples_per_frame == r.frame);
        // floor(3 * rate / 1000): 48, 96, 132 (of 132.3) and 288 samples.
        const auto step = std::int64_t(RateStream::step_ticks) * rate / RateStream::parameter_rate;
        for (unsigned u = 0; u < 3; ++u) {
            const auto& f = decoded[u];
            const std::int64_t first = std::int64_t(u) * r.frame, last = first + r.frame;
            CHECK(f.info.sample_rate == rate && f.info.sample_count == r.frame && f.info.start_sample == first);
            const auto& object = f.elements.at(0);
            const auto& bed = f.elements.at(1);
            CHECK(object.planes.size() == 1 && bed.planes.size() == 2);
            for (unsigned n = 0; n < r.frame; ++n) {
                CHECK(object.planes[0].samples[n] == float(tone(0, first + n)) / 32768.0f);
                CHECK(bed.planes[0].samples[n] == float(tone(1, first + n)) / 32768.0f);
                CHECK(bed.planes[1].samples[n] == float(tone(2, first + n)) / 32768.0f);
            }
            for (const auto* p : {&*object.position, &f.output_mix_gains.at(0)}) {
                CHECK(p->rate == RateStream::parameter_rate && p->subblocks.size() == 2);
                CHECK(p->subblocks[0].begin_sample == first && p->subblocks[0].end_sample == first + step &&
                      p->subblocks[1].begin_sample == first + step && p->subblocks[1].end_sample == last);
            }
            CHECK(f.scene);
            const auto& elements = f.scene->data().elements;
            const auto& mono = std::get<MonoObject>(elements.at(0).content);
            const auto& initial = std::get<IamfPositionRamp>(mono.initial);
            CHECK(initial.begin_sample == first && initial.end_sample == first + step &&
                  initial.values[0].shape == IamfCurveShape::step && initial.values[0].start == 30);
            const auto& move = std::get<IamfPositionRamp>(mono.updates.at(0));
            CHECK(move.begin_sample == first + step && move.end_sample == last &&
                  move.values[0].shape == IamfCurveShape::linear && move.values[0].start == 30 &&
                  move.values[0].end == -60 - int(u));
            // The output mix gain on both elements, the bed's -6 dB mix gain held.
            CHECK(mono.iamf_gains.size() == 1 && mono.iamf_gains[0].size() == 2 &&
                  mono.iamf_gains[0][1].begin_sample == first + step && mono.iamf_gains[0][1].gain_db.end == -12);
            const auto& beds = std::get<DirectSpeakers>(elements.at(1).content);
            CHECK(beds.iamf_gains.size() == 2 && beds.iamf_gains[0][0].gain_db.start == -6 &&
                  beds.iamf_gains[1].size() == 2 && beds.iamf_gains[1][1].begin_sample == first + step &&
                  beds.iamf_gains[1][1].gain_db.end == -12);
        }
    }
    const auto refused = iamf_presentation_support(rate_stream(22050, 1).bytes);
    CHECK(refused && refused->stage == IamfStage::codec && refused->status == IamfStatus::unsupported &&
          refused->element_id == 10u && refused->message == "sample rate 22050 Hz is not one IAMF allows for ipcm");
}

void test_chunking_reset_and_replay() {
    const auto bytes = stream();
    const auto whole = decode(bytes);
    for (std::size_t chunk : {std::size_t{1}, std::size_t{7}, std::size_t{1000000}})
        CHECK(same(decode(bytes, chunk), whole));
    IamfReader reader;
    const auto first = decode(reader, bytes, 13);
    reader.reset();
    CHECK(reader.elements().empty() && !reader.mix_presentation_id());
    CHECK(same(decode(reader, bytes), first));
    // After finish() the reader accepts nothing until reset.
    CHECK(reader.push(bytes) == IamfStatus::invalid_state);
}

// A 5.1 element uses two coupled and two mono substreams. A second
// presentation selects only the mono element trailing each unit.
void test_substream_trims() {
    const std::vector<std::int16_t> mono(frame, 1234), pair(2 * frame, 2345);
    for (bool delimiter : {false, true}) {
        auto prefix = ia_sequence_header();
        append(prefix, lpcm_codec_config(1, frame));
        append(prefix, channel_element(10, 1, {0, 1, 40, 41}, 2, 2));
        append(prefix, channel_element(20, 1, {2}, 0, 0));
        append(prefix, mix_presentation_obu(100, 48000, {{10, 30, 0, {}, {}}}, 32));
        append(prefix, mix_presentation_obu(200, 48000, {{20, 31, 0, {}, {}}}, 33));
        if (delimiter) append(prefix, obu(temporal_delimiter, {}));
        for (auto id : {0u, 1u, 40u, 41u}) append(prefix, lpcm_frame(id, id < 2 ? pair : mono, 0, 9));
        append(prefix, lpcm_frame(2, mono));
        if (delimiter) append(prefix, obu(temporal_delimiter, {}));
        append(prefix, lpcm_frame(0, pair, 7));

        auto good = prefix;
        append(good, lpcm_frame(1, pair, 7));
        append(good, lpcm_frame(40, mono, 7));
        append(good, lpcm_frame(41, mono, 7));
        append(good, lpcm_frame(2, mono));
        auto valid = decode(good, 7);
        CHECK(valid.size() == 2 && valid[0].info.codec_valid.begin == 9 &&
              valid[1].info.codec_valid.end == frame - 7 && valid[1].elements.at(0).planes.size() == 6);

        // Cancel a valid stream after only the first substream of the next unit.
        // Both reset and destruction must release its pending audio frame.
        {
            IamfReader reader;
            CHECK(reader.push(prefix) == IamfStatus::ok);
            CHECK(reader.pop() && !reader.pop());
            reader.reset();
            CHECK(same(decode(reader, good), valid));
            reader.reset();
            CHECK(reader.push(prefix) == IamfStatus::ok);
            CHECK(reader.pop() && !reader.pop());
        }

        // Implicit and explicit IDs, including a conflict at the very last
        // substream. The last two cases check both edges and their sum.
        for (const auto [bad_id, end, start] : {std::tuple{1u, 0u, 0u}, {40u, 0u, 0u}, {41u, 0u, 0u},
                                                {41u, 7u, 1u}, {41u, 7u, frame - 6}}) {
            auto bytes = prefix;
            std::size_t offset{};
            for (auto id : {1u, 40u, 41u}) {
                if (id == bad_id) offset = bytes.size();
                append(bytes, lpcm_frame(id, id < 2 ? pair : mono, id == bad_id ? end : 7, id == bad_id ? start : 0));
            }
            append(bytes, lpcm_frame(2, mono));
            const auto other = decode(bytes, 7, {.mix_presentation_id = 200});
            CHECK(other.size() == 2 && other.back().elements.at(0).planes.at(0).samples.at(0) == 1234 / 32768.0f);
            for (bool bounded : {false, true}) {
                for (auto chunk : {std::size_t{1}, bytes.size()}) {
                    IamfReader reader;
                    auto status = IamfStatus::need_input;
                    unsigned delivered = 0;
                    for (std::size_t at = 0; at < bytes.size();) {
                        auto n = std::min(chunk, bytes.size() - at);
                        const auto piece = std::span(bytes).subspan(at, n);
                        status = bounded ? reader.push_until_frame(piece, n) : reader.push(piece);
                        while (auto f = reader.pop()) {
                            CHECK(f->unit == 0 && f->info.codec_valid.begin == 9);
                            ++delivered;
                        }
                        if (status != IamfStatus::ok && status != IamfStatus::need_input) break;
                        CHECK(n > 0);
                        at += n;
                    }
                    CHECK(status == IamfStatus::invalid_data && delivered == 1);
                    const auto& d = reader.diagnostic();
                    CHECK(d.stage == IamfStage::obu && d.element_id == 10 && d.byte_offset == offset);
                    CHECK(d.message.find(start + end > frame ? "exceeds" : "inconsistent") != std::string::npos);
                    reader.reset();
                    CHECK(same(decode(reader, good), valid));
                }
            }
        }
    }
}

void test_trim_order() {
    Bytes head = ia_sequence_header();
    append(head, lpcm_codec_config(1, frame));
    append(head, channel_element(10, 1, {0}, 0, 0));
    append(head, mix_presentation_obu(100, 48000, {{10, 30, 0, {}, {}}}, 32));
    const std::vector<std::int16_t> pcm(frame, 2468);
    auto good = head;
    // Two whole pre-skip frames followed by one frame trimmed on both sides.
    append(good, lpcm_frame(0, pcm, 0, frame));
    append(good, lpcm_frame(0, pcm, 0, frame));
    append(good, lpcm_frame(0, pcm, 9, 17));
    const auto valid = decode(good, 7);
    CHECK(valid.size() == 3);
    CHECK(valid[0].info.codec_valid.begin == frame && valid[1].info.codec_valid.begin == frame);
    CHECK(valid[2].info.codec_valid.begin == 17 && valid[2].info.codec_valid.end == frame - 9);

    for (const auto [first_end, second_start] : {std::pair{0u, 1u}, {0u, frame}, {9u, 0u}, {frame, 0u}}) {
        auto bytes = head;
        append(bytes, lpcm_frame(0, pcm, first_end));
        const auto offset = bytes.size();
        append(bytes, lpcm_frame(0, pcm, 0, second_start));
        for (bool bounded : {false, true}) {
            IamfReader reader;
            if (bounded) {
                std::size_t accepted = 0;
                CHECK(reader.push_until_frame(bytes, accepted) == IamfStatus::ok && accepted == offset);
                const auto first = reader.pop();
                CHECK(first && first->unit == 0);
                CHECK(reader.push_until_frame(std::span(bytes).subspan(offset), accepted) == IamfStatus::invalid_data);
            } else {
                CHECK(reader.push(bytes) == IamfStatus::invalid_data);
                const auto first = reader.pop();
                CHECK(first && first->unit == 0);
            }
            const auto &d = reader.diagnostic();
            CHECK(!reader.pop() && d.stage == IamfStage::obu && d.byte_offset == offset && d.element_id == 10);
            reader.reset();
            CHECK(same(decode(reader, good), valid));
        }
    }
}

void test_offsets_without_delimiters(unsigned profile) {
    Bytes bytes = ia_sequence_header(profile, profile);
    append(bytes, lpcm_codec_config(1, frame));
    append(bytes, channel_element(10, 1, {0}, 0, 0));
    append(bytes, channel_element(20, 1, {1}, 0, 0));
    // A Metadata OBU before the first presentation is a descriptor.
    const auto metadata = obu(iamf_detail::obu_metadata, {1, 0xb5, 0, 0});
    append(bytes, metadata);
    append(bytes, mix_presentation_obu(100, 48000, {{10, 30, 0, {}, {}}}, 40));
    append(bytes, mix_presentation_obu(200, 48000, {{20, 31, 0, {}, {}}}, 41));
    const auto descriptor_bytes = bytes.size();
    // Reserved OBUs can lead the first unit. They are outside the
    // descriptors but precede the first recognized temporal data.
    append(bytes, obu(25, {0x35}));
    std::vector<std::size_t> offsets;
    for (unsigned u = 0; u < frames; ++u) {
        offsets.push_back(bytes.size());
        // In v2 the metadata starts the unit. Type 24 is reserved in v1.1.
        if (u == 0 || u == 3) {
            append(bytes, metadata);
            if (profile == 2) offsets.back() = bytes.size();
        }
        if (u % 2) append(bytes, gain_block(30, {{frame, 0, 0, 0}}));
        // Both substreams occur once. Each selection finishes first in
        // some units and has another presentation's audio trailing it.
        for (unsigned i = 0; i < 2; ++i) {
            const auto stream = (u + i) % 2;
            std::vector<std::int16_t> pcm(frame);
            for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(stream, std::int64_t(u) * frame + n);
            append(bytes, lpcm_frame(stream, pcm));
        }
    }
    IamfDescriptors descriptors;
    IamfDiagnostic d;
    CHECK(describe_iamf(bytes, false, descriptors, d) == IamfStatus::ok);
    CHECK(descriptors.descriptor_bytes == descriptor_bytes && descriptors.presentations.size() == 2);
    for (unsigned id : {100u, 200u})
        for (std::size_t chunk : {std::size_t{7}, bytes.size()}) {
            const auto decoded = decode(bytes, chunk, {.mix_presentation_id = id});
            CHECK(decoded.size() == offsets.size());
            for (std::size_t u = 0; u < decoded.size(); ++u) {
                CHECK(decoded[u].source_byte_offset == offsets[u]);
                const auto value = tone(id == 100 ? 0 : 1, std::int64_t(u * frame + 3));
                CHECK(decoded[u].elements.at(0).planes.at(0).samples[3] == value / 32768.f);
            }
        }
}

void test_implicit_units_with_omitted_unselected_audio() {
    auto bytes = ia_sequence_header();
    append(bytes, lpcm_codec_config(1, frame));
    append(bytes, channel_element(10, 1, {40}, 0, 0));
    append(bytes, channel_element(20, 1, {1}, 0, 0));
    append(bytes, mix_presentation_obu(100, 48000, {{10, 30, 0, {}, {}}}, 32));
    append(bytes, mix_presentation_obu(200, 48000, {{20, 31, 0, {}, {}}}, 33));
    std::vector<std::size_t> offsets;
    for (unsigned u = 0; u < 3; ++u) {
        offsets.push_back(bytes.size());
        if (u == 2) append(bytes, gain_block(30, {{frame, 0, -3 * 256}}));
        append(bytes, lpcm_frame(40, std::vector<std::int16_t>(frame, 100 + u)));
    }
    // A repeated explicit substream ID and a parameter after the audio
    // each open a new unit even if ID 1 of the other mix never arrived.
    for (auto chunk : {std::size_t{1}, bytes.size()}) {
        const auto decoded = decode(bytes, chunk, {.mix_presentation_id = 100});
        CHECK(decoded.size() == offsets.size());
        for (unsigned u = 0; u < decoded.size(); ++u) {
            CHECK(decoded[u].source_byte_offset == offsets[u]);
            CHECK(decoded[u].elements[0].planes[0].samples[0] == (100 + u) / 32768.0f);
        }
    }
}

void test_negative_media_origin() {
    // A preroll starting two units before media time zero crosses zero
    // during decoding. Parameter endpoints move by the same exact offset.
    constexpr std::int64_t origin = -2 * std::int64_t(frame);
    const auto plain = decode(stream());
    const auto shifted = decode(stream(), 7, {.start_sample = origin});
    CHECK(shifted.size() == plain.size());
    for (std::size_t i = 0; i < plain.size(); ++i) {
        CHECK(shifted[i].info.start_sample == plain[i].info.start_sample + origin);
        const auto& before = element(plain[i], object_element_id).position->subblocks;
        const auto& after = element(shifted[i], object_element_id).position->subblocks;
        CHECK(after.size() == before.size());
        for (std::size_t j = 0; j < before.size(); ++j) {
            CHECK(after[j].begin_sample == before[j].begin_sample + origin);
            CHECK(after[j].end_sample == before[j].end_sample + origin);
            CHECK(after[j].block_start_sample == before[j].block_start_sample + origin);
        }
    }
}

void test_sample_clock_failure_offset() {
    Bytes descriptors = ia_sequence_header();
    append(descriptors, lpcm_codec_config(1, frame));
    append(descriptors, channel_element(10, 1, {0}, 0, 0));
    append(descriptors, mix_presentation_obu(100, 48000, {{10, 30, 0, {}, {}}}, 40));
    for (bool delimiter : {false, true}) {
        Bytes unit;
        if (delimiter) append(unit, obu(temporal_delimiter, {}));
        append(unit, gain_block(30, {{frame, 0, 0, 0}}));
        append(unit, lpcm_frame(0, std::vector<std::int16_t>(frame)));
        Bytes bytes = descriptors;
        append(bytes, unit);
        const auto second_offset = bytes.size();
        append(bytes, unit);
        for (bool bounded : {false, true}) {
            for (auto chunk : {std::size_t{7}, bytes.size()}) {
                constexpr auto origin = std::numeric_limits<std::int64_t>::max() - frame;
                IamfReader reader({.start_sample = origin});
                auto status = IamfStatus::need_input;
                unsigned delivered = 0;
                for (std::size_t pos = 0; pos < bytes.size();) {
                    const auto piece = std::span(bytes).subspan(pos, std::min(chunk, bytes.size() - pos));
                    auto accepted = piece.size();
                    status = bounded ? reader.push_until_frame(piece, accepted) : reader.push(piece);
                    while (auto first = reader.pop()) {
                        CHECK(first->unit == 0 && first->info.start_sample == origin &&
                              first->source_byte_offset == descriptors.size());
                        ++delivered;
                    }
                    if (status != IamfStatus::need_input && status != IamfStatus::ok) break;
                    CHECK(accepted > 0);
                    pos += accepted;
                }
                const auto& d = reader.diagnostic();
                CHECK(delivered == 1 && status == IamfStatus::resource_limit && d.status == status);
                CHECK(d.stage == IamfStage::element && d.element_id == 10 && d.byte_offset == second_offset);
            }
        }
    }
}

// Extension headers sit inside obu_size before the payload; the descriptors
// behind them read as without them, and libiamf receives the OBUs unchanged.
void test_obu_extension_headers() {
    const auto plain = decode(stream());
    CHECK(same(decode(stream({.sequence_extension = Bytes{}, .codec_extension = Bytes{0xa5, 0x5a, 0x01}})), plain));
    CHECK(same(decode(stream({.sequence_extension = Bytes{0x12, 0x34}, .codec_extension = Bytes{}}), 7), plain));
    // An extension longer than the rest of the OBU is refused.
    Bytes bad = ia_sequence_header();
    append(bad, Bytes{static_cast<std::uint8_t>(obu_type_byte(codec_config) | 1), 2, 5, 0});
    IamfReader reader;
    CHECK(reader.push(bad) == IamfStatus::invalid_data);
    const auto& d = reader.diagnostic();
    CHECK(d.stage == IamfStage::obu && d.status == IamfStatus::invalid_data && d.byte_offset == 8 &&
          d.message.find("extension") != std::string::npos);
}

// The end of the stream: complete, cut inside an OBU, or after complete OBUs
// but without the last unit's bed substream. Units decoded before stay available.
void test_end_of_stream() {
    {
        IamfReader reader;
        CHECK(decode(reader, stream()).size() == frames);
    }
    const auto good = stream();
    for (const auto& bytes : {Bytes(good.begin(), good.end() - 3), stream({.omit_last_bed = true})}) {
        IamfReader reader;
        const auto status = reader.push(bytes);
        CHECK(status == IamfStatus::ok);
        CHECK(reader.finish() == IamfStatus::invalid_data);
        const auto& d = reader.diagnostic();
        CHECK(d.stage == IamfStage::obu && d.status == IamfStatus::invalid_data);
        const auto result = drain(reader);
        CHECK(result.size() == frames - 1);
        for (unsigned u = 0; u + 1 < frames; ++u)
            CHECK(result[u].unit == u && element(result[u], bed_element_id).planes[0].samples[5] ==
                                             tone(2, std::int64_t(u) * frame + 5) / 32768.0f);
        if (bytes.size() != good.size() - 3)
            CHECK(d.message.find("missing substreams 2") != std::string::npos && d.byte_offset < bytes.size());
    }
}

// The descriptors as written, whatever this library decodes, and the choice of
// mix presentation.
void test_descriptors_and_selection() {
    const auto bytes = stream({.labels = {{"en-us", "objects and bed"}, {"fr-fr", "objets et lit"}},
                               .second_presentation = true});
    IamfDescriptors d;
    IamfDiagnostic diagnostic;
    CHECK(describe_iamf(bytes, false, d, diagnostic) == IamfStatus::ok);
    CHECK(d.primary_profile == 4 && d.additional_profile == 4 && (bytes[d.descriptor_bytes] >> 3) == temporal_delimiter);
    CHECK(d.codecs.size() == 1 && d.codecs[0].id == 1 && d.codecs[0].codec == "ipcm" && d.codecs[0].sample_rate == 48000u &&
          d.codecs[0].sample_size == 16u && d.codecs[0].samples_per_frame == frame);
    CHECK(d.elements.size() == 2);
    const auto& object = d.elements[0];
    CHECK(object.id == object_element_id && object.type == IamfElementType::object_based && object.channels == 2 &&
          object.substreams == (std::vector<std::uint32_t>{0, 1}) && object.codec_config_id == 1);
    const auto& bed = d.elements[1];
    CHECK(bed.id == bed_element_id && bed.type == IamfElementType::channel_based && bed.layers == 1 &&
          bed.loudspeaker_layout == 1u && bed.channels == 2 && bed.substreams == std::vector<std::uint32_t>{2});
    CHECK(d.presentations.size() == 2);
    const auto& first = d.presentations[0];
    CHECK(first.id == 100 && first.annotations.size() == 2 && first.annotations[0].language == "en-us" &&
          first.annotations[0].text == "objects and bed" && first.annotations[1].text == "objets et lit");
    CHECK(first.sub_mixes.size() == 1 && first.sub_mixes[0].elements.size() == 2 &&
          first.sub_mixes[0].elements[0].element_id == object_element_id &&
          first.sub_mixes[0].elements[0].annotations == (std::vector<std::string>{"element 10", "element 10"}) &&
          first.sub_mixes[0].elements[0].mix_gain_parameter_id == object_gain_id &&
          first.sub_mixes[0].output_mix_gain_parameter_id == output_gain_id);
    CHECK(first.sub_mixes[0].layouts.size() == 1 && first.sub_mixes[0].layouts[0].layout_type == 2 &&
          first.sub_mixes[0].layouts[0].sound_system == 0u);
    const auto& second = d.presentations[1];
    CHECK(second.id == 200 && second.annotations.empty() && second.sub_mixes[0].elements.size() == 1 &&
          second.sub_mixes[0].elements[0].element_id == bed_element_id &&
          second.sub_mixes[0].elements[0].default_mix_gain_db == -6);
    // A prefix that stops inside the descriptors needs more input; at the end it is truncation.
    for (std::size_t n : {std::size_t{1}, std::size_t{7}, std::size_t(d.descriptor_bytes - 1)}) {
        IamfDescriptors partial;
        CHECK(describe_iamf(std::span(bytes).first(n), false, partial, diagnostic) == IamfStatus::need_input);
        CHECK(describe_iamf(std::span(bytes).first(n), true, partial, diagnostic) == IamfStatus::invalid_data);
    }
    CHECK(!iamf_presentation_support(bytes, {.mix_presentation_id = 100}) &&
          !iamf_presentation_support(bytes, {.mix_presentation_id = 200}));
    const auto absent = iamf_presentation_support(bytes, {.mix_presentation_id = 7});
    CHECK(absent && absent->status == IamfStatus::not_found);
    // Each presentation decodes its own elements.
    for (std::uint32_t id : {100u, 200u}) {
        IamfReader reader({.mix_presentation_id = id});
        const auto decoded = decode(reader, bytes);
        CHECK(reader.mix_presentation_id() == id && decoded.size() == frames);
        CHECK(reader.elements().size() == (id == 100 ? 2u : 1u) && decoded[0].elements.size() == reader.elements().size());
    }
    // A presentation the stream does not carry is refused, not replaced by another.
    IamfReader missing({.mix_presentation_id = 7});
    auto status = missing.push(bytes);
    if (status == IamfStatus::ok || status == IamfStatus::need_input) status = missing.finish();
    CHECK(status == IamfStatus::not_found && missing.diagnostic().message.find("7") != std::string::npos);
    // Codecs and rates the reader refuses are still described, with the reason.
    for (const auto& [options, stage, text] : {std::tuple{Options{.codec = "mp4a"}, IamfStage::codec, "mp4a"},
                                               std::tuple{Options{.sample_rate = 22050}, IamfStage::codec, "22050 Hz"}}) {
        IamfDescriptors other;
        const auto other_bytes = stream(options);
        CHECK(describe_iamf(other_bytes, false, other, diagnostic) == IamfStatus::ok && other.presentations.size() == 1);
        const auto reason = iamf_presentation_support(other_bytes);
        CHECK(reason && reason->stage == stage && reason->status == IamfStatus::unsupported &&
              reason->message.find(text) != std::string::npos);
    }
    IamfDescriptors layered;
    CHECK(describe_iamf(stream({.layered_bed = true}), false, layered, diagnostic) == IamfStatus::ok);
    CHECK(layered.elements[1].layers == 2 && layered.elements[1].channels == 6 && layered.elements[1].loudspeaker_layout == 2u &&
          layered.elements[1].layer_layouts == (std::vector<std::uint32_t>{1, 2}));
}

IamfDiagnostic rejection(const Bytes& bytes, IamfReaderConfig config = {}) {
    IamfReader reader(config);
    auto status = reader.push(bytes);
    if (status == IamfStatus::ok || status == IamfStatus::need_input) status = reader.finish();
    CHECK(status != IamfStatus::ok && status != IamfStatus::end_of_stream && status != IamfStatus::need_input);
    CHECK(reader.diagnostic().status == status);
    // A failed reader stays failed.
    CHECK(reader.push(bytes) == IamfStatus::invalid_state);
    return reader.diagnostic();
}

void test_rejected_input() {
    const auto good = stream();
    // Truncated last OBU: the frames before it were complete.
    {
        Bytes truncated(good.begin(), good.end() - 3);
        const auto d = rejection(truncated);
        CHECK(d.stage == IamfStage::obu && d.status == IamfStatus::invalid_data && d.byte_offset < truncated.size());
    }
    // obu_size with more than eight leb128 bytes.
    {
        Bytes bad = ia_sequence_header();
        bad.push_back(obu_type_byte(sequence_header));
        bad.insert(bad.end(), 9, 0x80);
        bad.push_back(0);
        const auto d = rejection(bad);
        CHECK(d.stage == IamfStage::obu && d.status == IamfStatus::invalid_data && d.byte_offset == 8);
    }
    // Declared OBU beyond the 2 MB limit.
    {
        Bytes bad = ia_sequence_header();
        bad.push_back(obu_type_byte(temporal_delimiter));
        leb128(bad, 3u << 20);
        const auto d = rejection(bad);
        CHECK(d.stage == IamfStage::obu && d.status == IamfStatus::resource_limit);
    }
    // Undecoded codec, sample rate and profile.
    CHECK(rejection(stream({.codec = "mp4a"})).stage == IamfStage::codec);
    CHECK(rejection(stream({.codec = "mp4a"})).status == IamfStatus::unsupported);
    const auto rate = rejection(stream({.sample_rate = 22050}));
    CHECK(rate.stage == IamfStage::codec && rate.status == IamfStatus::unsupported &&
          rate.message == "sample rate 22050 Hz is not one IAMF allows for ipcm");
    const auto profile = rejection(stream({.primary_profile = 7}));
    CHECK(profile.stage == IamfStage::obu && profile.status == IamfStatus::unsupported);
    // Reference to a codec configuration that does not exist.
    const auto reference = rejection(stream({.element_codec = 9}));
    CHECK(reference.stage == IamfStage::obu && reference.status == IamfStatus::invalid_data &&
          reference.element_id == object_element_id);
    // A mix presentation naming an element that does not exist.
    const auto missing = rejection(stream({.mixed_object_element = 11}));
    CHECK(missing.stage == IamfStage::obu && missing.status == IamfStatus::invalid_data && missing.element_id == 11u);
    // No mix presentation.
    CHECK(rejection(stream({.mix_presentation = false})).status == IamfStatus::invalid_data);
    // Element and channel limits.
    const auto elements = rejection(good, {.max_elements = 1});
    CHECK(elements.stage == IamfStage::element && elements.status == IamfStatus::resource_limit);
    const auto channels = rejection(good, {.max_channels = 3});
    CHECK(channels.stage == IamfStage::element && channels.status == IamfStatus::resource_limit);
    // A playback layout that is no IAMF sound system, for a stream with a scalable element.
    const auto playback = rejection(stream({.layered_bed = true}), {.playback_sound_system = 15});
    CHECK(playback.stage == IamfStage::obu && playback.status == IamfStatus::unsupported);
}


// Plane `plane` of a decoded unit holds coded channel c's impulse alone.
// The impulses of expanded_layout_stream() (fixtures/iamf_stream.hpp).
void check_impulse_plane(const SignalPlane& plane, unsigned c, unsigned u) {
    CHECK(plane.samples.size() == frame);
    for (unsigned n = 0; n < frame; ++n)
        CHECK(plane.samples[n] == (n == expanded_impulse_at(c, u) ? expanded_impulse(c) : 0.0f));
}

// 9.1.6 (expanded code 8) codes its channels as IAMF orders substreams
// (section 3.6.2.3): FLc/FRc, FL/FR, SiL/SiR, BL/BR, TpFL/TpFR, TpSiL/TpSiR,
// TpBL/TpBR, then FC and LFE1, nine substreams seven of them pairs. libiamf
// delivers them in liboar's 9.1.6 order (FL, FR, FC, LFE1, BL, BR, FLc, FRc,
// SiL, SiR, TpFL, TpFR, TpBL, TpBR, TpSiL, TpSiR), and the element binds as a
// bed of those loudspeakers with its mix gain. The descriptors record the
// expanded code; the element carries code 15, not libiamf's own number.
// For the auxiliary layouts 0..7, libiamf delivers just the signalled
// channels. 3.0 carries L/R as a coupled pair and C as a mono substream.
void test_expanded_layouts() {
    using enum SpeakerRole;
    struct Layout {
        unsigned expanded, substreams, coupled;
        std::vector<SpeakerRole> roles;
        std::vector<unsigned> coded; // Coded channel of each delivered plane.
    };
    const Layout layouts[]{
        {0, 1, 0, {lfe}, {0}},
        {1, 1, 1, {surround_left, surround_right}, {0, 1}},
        {2, 1, 1, {side_left, side_right}, {0, 1}},
        {3, 1, 1, {rear_left, rear_right}, {0, 1}},
        {4, 1, 1, {top_front_left, top_front_right}, {0, 1}},
        {5, 1, 1, {top_rear_left, top_rear_right}, {0, 1}},
        {6, 2, 2, {top_front_left, top_front_right, top_rear_left, top_rear_right}, {0, 1, 2, 3}},
        {7, 2, 1, {front_left, front_right, centre}, {0, 1, 2}},
        {8, 9, 7,
         {wide_left, wide_right, centre, lfe, rear_left, rear_right, front_left, front_right, side_left, side_right,
          top_front_left, top_front_right, top_rear_left, top_rear_right, top_side_left, top_side_right},
         {2, 3, 14, 15, 6, 7, 0, 1, 4, 5, 8, 9, 12, 13, 10, 11}},
        {9, 1, 1, {wide_left, wide_right}, {0, 1}},
        {10, 1, 1, {side_left, side_right}, {0, 1}},
        {11, 1, 1, {top_side_left, top_side_right}, {0, 1}},
        {12, 3, 3, {top_front_left, top_front_right, top_rear_left, top_rear_right, top_side_left, top_side_right},
         {0, 1, 4, 5, 2, 3}},
        {13, 16, 8,
         {wide_left, wide_right, centre, lfe, rear_left, rear_right, front_left, front_right, back_centre, lfe2,
          side_left, side_right, top_front_left, top_front_right, top_front_centre, top_centre, top_rear_left,
          top_rear_right, top_side_left, top_side_right, top_rear_centre, bottom_front_centre, bottom_front_left,
          bottom_front_right},
         {2, 3, 16, 22, 6, 7, 0, 1, 17, 23, 4, 5, 8, 9, 18, 19, 12, 13, 10, 11, 20, 21, 14, 15}},
        {14, 2, 0, {lfe, lfe2}, {0, 1}},
        {15, 2, 1, {bottom_front_centre, bottom_front_left, bottom_front_right}, {2, 0, 1}},
        {16, 10, 7,
         {front_left, front_right, centre, lfe, side_left, side_right, rear_left, rear_right, top_front_left,
          top_front_right, top_centre, top_rear_left, top_rear_right, bottom_front_left, bottom_front_right, custom, custom},
         {0, 1, 14, 16, 2, 3, 4, 5, 6, 7, 15, 8, 9, 10, 11, 12, 13}},
        {17, 2, 2, {bottom_front_left, bottom_front_right, custom, custom}, {0, 1, 2, 3}},
        {18, 1, 0, {top_centre}, {0}},
        {19, 3, 2, {top_front_left, top_front_right, top_centre, top_rear_left, top_rear_right}, {0, 1, 4, 2, 3}}};
    for (const auto& layout : layouts) {
        const auto bytes = expanded_layout_stream(layout.expanded, layout.substreams, layout.coupled);
        const auto count = layout.coded.size();
        IamfDescriptors descriptors;
        IamfDiagnostic d;
        CHECK(describe_iamf(bytes, true, descriptors, d) == IamfStatus::ok && descriptors.elements.size() == 1);
        const auto& e = descriptors.elements[0];
        CHECK(e.channels == count && e.layers == 1 && e.loudspeaker_layout == 15u && e.layer_layouts == std::vector{15u} &&
              e.expanded_loudspeaker_layout == layout.expanded);
        for (const std::size_t chunk : {std::size_t(0), std::size_t(1000000)}) {
            IamfReader reader;
            const auto result = decode(reader, bytes, chunk);
            CHECK(result.size() == 2 && reader.elements().size() == 1);
            const auto& info = reader.elements()[0];
            CHECK(info.channels == count && info.loudspeaker_layout == 15u &&
                  info.expanded_loudspeaker_layout == layout.expanded);
            for (const auto& f : result) {
                const auto& planes = element(f, 20).planes;
                CHECK(planes.size() == count);
                for (unsigned k = 0; k < count; ++k) {
                    CHECK(planes[k].id == iamf_signal_id(20, k));
                    check_impulse_plane(planes[k], layout.coded[k], f.unit);
                }
                CHECK(f.scene && !f.binding_error);
                const auto& data = f.scene->data();
                CHECK(data.elements.size() == 1 && data.elements[0].id == iamf_element_id(20, 0) && data.planes.size() == count);
                const auto& bed = std::get<DirectSpeakers>(data.elements[0].content);
                CHECK(bed.layout.size() == count && bed.signals.size() == count);
                for (unsigned k = 0; k < count; ++k) {
                    CHECK(bed.signals[k] == planes[k].id);
                    const auto& speaker = bed.layout[k];
                    CHECK(speaker.role == layout.roles[k]);
                    if (speaker.role == custom) {
                        const bool left = k == count - 2;
                        CHECK(speaker.custom_id == (left ? 0x4274424Cu : 0x42744252u));
                        CHECK(speaker.position && speaker.position->azimuth == (left ? 135 : -135) &&
                              speaker.position->elevation == -30 && speaker.position->distance == 1);
                    } else {
                        CHECK(!speaker.custom_id && !speaker.position);
                    }
                    const auto* signal = f.scene->plane(bed.signals[k]);
                    CHECK(signal && signal->samples == planes[k].samples);
                }
                CHECK(bed.iamf_gains.size() == 1 && bed.iamf_gains[0].size() == 1 &&
                      bed.iamf_gains[0][0].gain_db.start == -6);
            }
        }
    }
    // Nine streams, seven coupled: the other splits adding up to 16 either
    // pair FC with LFE1, split a required pair or claim more pairs than streams.
    // LFE-Pair is two independent mono substreams, unlike Stereo-S.
    IamfDescriptors descriptors;
    IamfDiagnostic described;
    CHECK(describe_iamf(expanded_layout_stream(14, 2, 0), true, descriptors, described) == IamfStatus::ok &&
          descriptors.elements.at(0).channels == 2 && descriptors.elements.at(0).substreams.size() == 2);
    const auto element_offset = ia_sequence_header().size() + lpcm_codec_config(1, frame).size();
    for (const auto& [code, substreams, coupled, listed] :
         std::vector<std::tuple<unsigned, unsigned, unsigned, unsigned>>{
             {8, 8, 7, 8}, {8, 10, 7, 10}, {8, 9, 7, 10}, {8, 8, 8, 8},
             {8, 10, 6, 10}, {8, 7, 9, 7}, {14, 1, 1, 1}, {1, 2, 0, 2}}) {
        const auto bad = expanded_layout_stream(code, substreams, coupled, listed);
        const auto d = rejection(bad);
        CHECK(d.stage == IamfStage::obu && d.status == IamfStatus::invalid_data && d.element_id == 20u &&
              d.byte_offset == element_offset);
        CHECK(describe_iamf(bad, true, descriptors, described) == IamfStatus::invalid_data &&
              described.byte_offset == element_offset && described.element_id == d.element_id && described.message == d.message);
    }
    // Reserved expanded codes.
    for (const unsigned code : {20u, 255u}) {
        const auto bad = expanded_layout_stream(code, 9, 7);
        const auto d = rejection(bad);
        CHECK(d.stage == IamfStage::element && d.status == IamfStatus::unsupported && d.element_id == 20u &&
              d.message == "expanded loudspeaker layout " + std::to_string(code) + " is reserved in IAMF v2.0.0");
        const auto support = iamf_presentation_support(bad);
        CHECK(support && support->message == d.message);
    }
}

// The stream of mixed_presentations(): presentation 1 plain LPCM, 2 to 5 an
// element in a codec IAMF does not define, a layered element and two codec configs the profile's limits
// rule out beside the first, one at 44.1 kHz and one with 960-sample frames
// (libiamf drops them). The catalogue (iamf_presentation_support) and
// the reader give the same answer for each: presentations 1 and 4 decode, 1
// also when chosen by default, 4 to its highest layer, and the others are
// refused with the catalogue's stage, message and element; an absent ID is
// not_found.
void test_presentations_are_judged_alone() {
    const auto mixed = mixed_presentations();
    const auto& s = mixed.bytes;
    const auto descriptors_end = mixed.descriptor_bytes;
    constexpr unsigned frame = MixedPresentations::frame, units = MixedPresentations::units;
    IamfDescriptors described;
    IamfDiagnostic diagnostic;
    CHECK(describe_iamf(s, true, described, diagnostic) == IamfStatus::ok && described.presentations.size() == 5 &&
          described.descriptor_bytes == descriptors_end);
    CHECK(!iamf_presentation_support(s) && !iamf_presentation_support(s, {.mix_presentation_id = 1}));
    const std::tuple<unsigned, IamfStage, const char*> refused[]{
        {2, IamfStage::codec, "codec zzzz"}, {3, IamfStage::codec, "codec config 3 breaks the profile's limits"},
        {5, IamfStage::codec, "codec config 5 breaks the profile's limits"}};
    for (const auto& [id, stage, text] : refused) {
        const auto reason = iamf_presentation_support(s, {.mix_presentation_id = id});
        CHECK(reason && reason->stage == stage && reason->status == IamfStatus::unsupported &&
              reason->element_id == 10 * id && reason->message.find(text) != std::string::npos);
        const auto d = rejection(s, {.mix_presentation_id = id});
        CHECK(d.stage == reason->stage && d.status == reason->status && d.element_id == reason->element_id &&
              d.message == reason->message && d.byte_offset == reason->byte_offset);
    }
    CHECK(rejection(s, {.mix_presentation_id = 9}).status == IamfStatus::not_found);
    // The descriptor OBUs alone give the same answers: the CLI asks this way.
    const Bytes descriptors(s.begin(), s.begin() + std::ptrdiff_t(descriptors_end));
    for (unsigned id = 1; id <= 5; ++id) {
        const auto whole = iamf_presentation_support(s, {.mix_presentation_id = id});
        const auto head = iamf_presentation_support(descriptors, {.mix_presentation_id = id});
        CHECK(bool(whole) == bool(head) && (!whole || (whole->status == head->status && whole->message == head->message)));
    }
    CHECK(iamf_presentation_support(descriptors, {.mix_presentation_id = 9})->status == IamfStatus::not_found);

    for (const auto chosen : {std::optional<std::uint32_t>{1}, std::optional<std::uint32_t>{}}) {
        IamfReader reader({.mix_presentation_id = chosen});
        auto status = reader.push(s);
        CHECK(status == IamfStatus::ok || status == IamfStatus::need_input);
        status = reader.finish();
        CHECK(status == IamfStatus::ok || status == IamfStatus::end_of_stream);
        CHECK(reader.mix_presentation_id() == 1u);
        unsigned delivered = 0;
        while (auto f = reader.pop()) {
            CHECK(f->elements.size() == 1 && f->elements[0].element_id == 10 && f->elements[0].planes.size() == 2);
            for (unsigned n = 0; n < frame; ++n) {
                const auto at = std::int64_t(delivered) * frame + n;
                CHECK(f->elements[0].planes[0].samples[n] == tone(0, at) / 32768.0f);
                CHECK(f->elements[0].planes[1].samples[n] == tone(1, at) / 32768.0f);
            }
            ++delivered;
        }
        CHECK(delivered == units);
    }
    // Presentation 4: element 40 at its 5.1 layer, the transmitted L5/R5,
    // centre and LFE as sent; the stereo layer alone for a stereo playback.
    CHECK(!iamf_presentation_support(s, {.mix_presentation_id = 4}));
    const auto layered = decode(s, 0, {.mix_presentation_id = 4});
    CHECK(layered.size() == units);
    for (unsigned u = 0; u < units; ++u) {
        const auto& e = layered[u].elements.at(0);
        CHECK(e.element_id == 40 && e.planes.size() == 6);
        for (unsigned n = 0; n < frame; ++n) {
            const auto at = std::int64_t(u) * frame + n;
            CHECK(e.planes[0].samples[n] == tone(4, at) / 32768.0f && e.planes[1].samples[n] == tone(5, at) / 32768.0f);
            CHECK(e.planes[2].samples[n] == tone(6, at) / 32768.0f && e.planes[3].samples[n] == tone(7, at) / 32768.0f);
        }
    }
    const auto stereo = decode(s, 0, {.mix_presentation_id = 4, .playback_sound_system = 0});
    CHECK(stereo.size() == units && stereo[0].elements.at(0).planes.size() == 2 &&
          stereo[1].elements[0].planes[1].samples[7] == tone(3, frame + 7) / 32768.0f);
}

// The profile's limits on presentations, which libiamf enforces by dropping
// them (IAMF section 6.2). With two LPCM configs of one frame size both
// kept, a presentation of one sub-mix is refused, and so is one whose first
// sub-mix mixes the two configs; iamf_presentation_support() and the reader
// give the same reason. A rule the descriptor precheck does not model, an
// object presentation after another one in a Base-Advanced stream, is caught
// when libiamf configures: the reader reports the drop instead of decoding
// another presentation or calling the descriptors incomplete, and so does
// iamf_presentation_support().
void test_profile_rules() {
    Bytes s;
    append(s, ia_sequence_header());
    append(s, lpcm_codec_config(1, 480));
    append(s, lpcm_codec_config(2, 480));
    append(s, channel_element(10, 1, {0}, 1, 1));
    append(s, channel_element(20, 2, {1}, 1, 1));
    append(s, mix_presentation_obu(1, 48000, {{10, 41, 0, {}, {}}}, 51));
    append(s, mix_presentation_obu(2, 48000, std::vector<std::vector<MixElement>>{{{10, 42, 0, {}, {}}, {20, 43, 0, {}, {}}},
                                                                                {{10, 44, 0, {}, {}}}},
                                   {52, 53}));
    append(s, obu(temporal_delimiter, {}));
    IamfDescriptors d;
    IamfDiagnostic diagnostic;
    CHECK(describe_iamf(s, true, d, diagnostic) == IamfStatus::ok && d.presentations.size() == 2);
    for (const auto& [id, text] : {std::pair{1u, "one sub-mix beside two codec configs"},
                                   std::pair{2u, "first sub-mix uses two codec configs"}}) {
        const auto reason = iamf_presentation_support(s, {.mix_presentation_id = id});
        CHECK(reason && reason->status == IamfStatus::unsupported && reason->message.find(text) != std::string::npos);
        const auto refused = rejection(s, {.mix_presentation_id = id});
        CHECK(refused.status == reason->status && refused.message == reason->message);
    }

    Bytes base;
    append(base, ia_sequence_header(3, 3));
    append(base, lpcm_codec_config(1, 480));
    append(base, channel_element(10, 1, {0}, 1, 1));
    append(base, object_element(30, 1, {1}));
    append(base, mix_presentation_obu(1, 48000, {{10, 41, 0, {}, {}}}, 51));
    append(base, mix_presentation_obu(2, 48000, {{30, 42, 0, 43, {{30, 0, 127}}}}, 52));
    append(base, obu(temporal_delimiter, {}));
    CHECK(describe_iamf(base, true, d, diagnostic) == IamfStatus::ok && !iamf_detail::presentation_precheck(d, 2));
    const auto dropped = rejection(base, {.mix_presentation_id = 2});
    CHECK(dropped.status == IamfStatus::unsupported &&
          dropped.message.find("libiamf does not configure mix presentation 2") == 0);
    const auto support = iamf_presentation_support(base, {.mix_presentation_id = 2});
    CHECK(support && support->stage == dropped.stage && support->status == dropped.status &&
          support->message == dropped.message);
    CHECK(!iamf_presentation_support(base) && !iamf_presentation_support(base, {.mix_presentation_id = 1}));
    IamfReader first({.mix_presentation_id = 1});
    auto status = first.push(base);
    if (status == IamfStatus::ok || status == IamfStatus::need_input) status = first.finish();
    CHECK(status == IamfStatus::end_of_stream && first.mix_presentation_id() == 1u);
}

// Without an ID the reader decodes the first presentation, and tells libiamf
// so: left to itself, libiamf prefers presentation 2, a stereo element on a
// stereo layout, to presentation 1, a mono element. Reading by default and
// with each ID delivers the chosen presentation's whole stream, and
// iamf_presentation_support() answers for the same configuration, its limits
// included.
void test_default_presentation() {
    Bytes s;
    append(s, ia_sequence_header());
    append(s, lpcm_codec_config(1, frame));
    append(s, channel_element(10, 1, {0}, 0, 0));
    append(s, channel_element(20, 1, {1}, 1, 1));
    append(s, mix_presentation_obu(1, 48000, {{10, 41, 0, {}, {}}}, 51));
    append(s, mix_presentation_obu(2, 48000, {{20, 42, 0, {}, {}}}, 52));
    for (unsigned u = 0; u < frames; ++u) {
        append(s, obu(temporal_delimiter, {}));
        std::vector<std::int16_t> mono(frame), stereo(2 * frame);
        for (unsigned n = 0; n < frame; ++n) {
            const auto at = std::int64_t(u) * frame + n;
            mono[n] = tone(0, at);
            stereo[2 * n] = tone(1, at);
            stereo[2 * n + 1] = tone(2, at);
        }
        append(s, lpcm_frame(0, mono));
        append(s, lpcm_frame(1, stereo));
    }
    const std::tuple<std::optional<std::uint32_t>, std::uint32_t, unsigned, std::vector<unsigned>> cases[]{
        {{}, 1, 10, {0}}, {1, 1, 10, {0}}, {2, 2, 20, {1, 2}}};
    for (const auto& [chosen, id, element_id, signals] : cases) {
        CHECK(!iamf_presentation_support(s, {.mix_presentation_id = chosen}));
        IamfReader reader({.mix_presentation_id = chosen});
        const auto decoded = decode(reader, s);
        CHECK(reader.mix_presentation_id() == id && decoded.size() == frames);
        for (unsigned u = 0; u < frames; ++u) {
            const auto& e = decoded[u].elements;
            CHECK(e.size() == 1 && e[0].element_id == element_id && e[0].planes.size() == signals.size());
            for (std::size_t c = 0; c < signals.size(); ++c)
                for (unsigned n = 0; n < frame; ++n)
                    CHECK(e[0].planes[c].samples[n] == tone(signals[c], std::int64_t(u) * frame + n) / 32768.0f);
        }
    }
    const IamfReaderConfig mono_only{.mix_presentation_id = 2, .max_channels = 1};
    const auto limit = iamf_presentation_support(s, mono_only);
    const auto refused = rejection(s, mono_only);
    CHECK(limit && limit->status == IamfStatus::resource_limit && limit->stage == refused.stage &&
          limit->status == refused.status && limit->message == refused.message);
    CHECK(!iamf_presentation_support(s, {.max_channels = 1}));
}

// A complete descriptor set can exceed the retained-buffer limit even when
// each OBU fits. The support query must configure it like a complete read,
// including when the caller provides only the descriptor prefix.
void test_support_descriptor_buffer() {
    for (const auto [extension_size, buffer_limit] :
         {std::pair{1000u, 2048u}, std::pair{40000u, 65536u}}) {
        const auto bytes = stream({.sequence_extension = Bytes(extension_size, 0),
                                   .codec_extension = Bytes(extension_size, 0),
                                   .second_presentation = true});
        IamfDescriptors descriptors;
        IamfDiagnostic diagnostic;
        CHECK(describe_iamf(bytes, true, descriptors, diagnostic) == IamfStatus::ok);
        CHECK(descriptors.descriptor_bytes > buffer_limit);
        for (std::size_t at = 0; at < bytes.size();) {
            iamf_detail::Obu obu;
            CHECK(iamf_detail::frame_obu(std::span(bytes).subspan(at), obu) == iamf_detail::Framing::complete);
            CHECK(obu.size() <= buffer_limit);
            at += obu.size();
        }
        const auto prefix = std::span(bytes).first(static_cast<std::size_t>(descriptors.descriptor_bytes));
        for (const auto id : {std::optional<std::uint32_t>{}, std::optional<std::uint32_t>{200}}) {
            const IamfReaderConfig config{.mix_presentation_id = id, .max_buffered_bytes = buffer_limit};
            CHECK(decode(bytes, 0, config).size() == frames);
            CHECK(!iamf_presentation_support(bytes, config));
            CHECK(!iamf_presentation_support(prefix, config));
        }
    }
}

// Format detection shares the reader's framing (iamf_detail::sequence_start):
// an IA sequence header with or without a long extension header is IAMF, every
// prefix of one needs more bytes, and broken sizes, oversized OBUs,
// extensions past obu_size, other OBU types or codes are refused as soon as
// they show, without reading past the bytes given.
void test_sequence_start() {
    using iamf_detail::SequenceStart;
    const auto start = [](const Bytes& bytes) { return iamf_detail::sequence_start(bytes); };
    const Bytes plain = ia_sequence_header();
    const Bytes long_extension = with_extension(plain, Bytes(100, 0x5a));
    for (const auto& header : {plain, long_extension}) {
        CHECK(start(header) == SequenceStart::iamf);
        Bytes stream = header;
        append(stream, lpcm_codec_config(1, 480));
        CHECK(start(stream) == SequenceStart::iamf);
        for (std::size_t n = 0; n < header.size(); ++n)
            CHECK(start(Bytes(header.begin(), header.begin() + std::ptrdiff_t(n))) == SequenceStart::need_more);
        // The reader takes the same bytes.
        IamfDescriptors described;
        IamfDiagnostic diagnostic;
        CHECK(describe_iamf(stream, true, described, diagnostic) == IamfStatus::ok && described.primary_profile == 4);
    }
    // Another code: refused once its first byte is present, also before the OBU ends.
    Bytes other_code = long_extension;
    const auto code_at = other_code.size() - 6;
    other_code[code_at] = 'x';
    CHECK(start(other_code) == SequenceStart::other);
    CHECK(start(Bytes(other_code.begin(), other_code.begin() + std::ptrdiff_t(code_at + 1))) == SequenceStart::other);
    CHECK(start(Bytes(other_code.begin(), other_code.begin() + std::ptrdiff_t(code_at))) == SequenceStart::need_more);
    // A payload too short for both profiles.
    CHECK(start(obu(sequence_header, Bytes{'i', 'a', 'm', 'f', 4})) == SequenceStart::other);
    // Other OBU types.
    CHECK(start(lpcm_codec_config(1, 480)) == SequenceStart::other);
    CHECK(start(obu(temporal_delimiter, {})) == SequenceStart::other);
    // obu_size in nine bytes, and a size beyond 2 MB.
    CHECK(start(Bytes{0xf8, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01}) == SequenceStart::other);
    Bytes huge{0xf8};
    leb128(huge, 3u << 20);
    CHECK(start(huge) == SequenceStart::other);
    // Extension sizes past obu_size: in a complete and an incomplete OBU, 2^55 bytes,
    // nine leb128 bytes; an extension size still arriving needs more bytes.
    CHECK(start(Bytes{0xf9, 0x02, 0x05, 'i'}) == SequenceStart::other);
    CHECK(start(Bytes{0xf9, 0x40, 0x7f}) == SequenceStart::other);
    CHECK(start(Bytes{0xf9, 0x40, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x40}) == SequenceStart::other);
    CHECK(start(Bytes{0xf9, 0x40, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01}) == SequenceStart::other);
    CHECK(start(Bytes{0xf9, 0x40, 0x80, 0x80}) == SequenceStart::need_more);
    // An MPEG audio frame header has the same first five bits.
    CHECK(start(Bytes{0xff, 0xfb, 0x90, 0x64, 0x00, 0x0f, 0xf0, 0x00}) == SequenceStart::other);
}

} // namespace

int main() {
    try {
        test_element_pcm_and_identity();
        test_parameter_identity();
        test_zero_element_and_parameter_ids();
        test_parameter_times_and_scene_binding();
        test_parameter_clock_conversion();
        test_named_beds();
        test_binaural_layout_declarations();
        test_expanded_layouts();
        test_substream_trims();
        test_trim_order();
        test_ambisonics();
        test_sample_rates();
        test_chunking_reset_and_replay();
        test_negative_media_origin();
        test_sample_clock_failure_offset();
        for (const unsigned profile : {2u, 4u}) test_offsets_without_delimiters(profile);
        test_implicit_units_with_omitted_unselected_audio();
        test_obu_extension_headers();
        test_sequence_start();
        test_presentations_are_judged_alone();
        test_profile_rules();
        test_default_presentation();
        test_support_descriptor_buffer();
        test_end_of_stream();
        test_descriptors_and_selection();
        test_rejected_input();
    } catch (const std::exception& error) {
        std::cerr << "iamf reader test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
