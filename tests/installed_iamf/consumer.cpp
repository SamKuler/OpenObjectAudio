// SPDX-License-Identifier: Apache-2.0
// Installed-SDK consumer: an authored IAMF stream decoded by the installed
// IamfReader and rendered by the installed OarRenderer to 5.1 and to two ears.
#include "fixtures/iamf_scalable.hpp"
#include "fixtures/iamf_stream.hpp"

#include <ooa/iamf_playback.hpp>
#include <ooa/oar_renderer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <iostream>
#include <stdexcept>

using namespace iamf_fixture;

namespace {

void check(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

constexpr unsigned frame = 480;

Bytes stream() {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(10, 1, {0}));
    append(out, mix_presentation_obu(100, 48000, {{10, 30, 0, 40, {{110, 0, 127}}}}, 32));
    for (unsigned u = 0; u < 3; ++u) {
        append(out, polar_block(40, {{frame, 0, {{110, 0, 127}}}}));
        std::vector<std::int16_t> pcm(frame);
        for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(0, std::int64_t(u) * frame + n);
        append(out, lpcm_frame(0, pcm));
    }
    return out;
}

// The lower layers cancel opposite side and rear signals. Only decoding
// the enhancement layer recovers them on the 7.1.4 output.
void scalable_playback() {
    namespace sc = iamf_scalable;
    using enum ooa::OarTarget;
    using Status = ooa::IamfPlaybackStatus;
    auto input = sc::selection_stream(sc::SelectionSignal::side_rear);
    const auto bytes = input.bytes.size();
    ooa::IamfPlaybackResult result;
    auto player = ooa::IamfPlaybackCursor::open(bytes, [source = std::move(input.bytes)](
        std::uint64_t offset, std::span<std::uint8_t> data) {
        if (offset > source.size() || data.size() > source.size() - offset) return false;
        std::copy_n(source.begin() + offset, data.size(), data.begin());
        return true;
    }, {stereo}, result);
    check(player && result.status == Status::ok, "open scalable playback");
    std::vector<std::vector<float>> out;
    check(player->read(173, out).status == Status::ok && out.size() == 2, "read stereo layer");
    for (const auto& plane : out)
        check(plane.size() == 173 && std::all_of(plane.begin(), plane.end(), [](float v) { return v == 0; }),
              "stereo cancellation");
    check(player->select({surround_7_1_4}).status == Status::ok && player->position() == 173, "select 7.1.4");
    check(player->info().elements.at(0).channels == 12 && !player->info().delay_samples, "enhancement layer");
    check(player->read(frame, out).status == Status::ok && out.size() == 12, "read 7.1.4");
    for (unsigned c = 0; c < 12; ++c) {
        check(out[c].size() == frame - 173, "partial frame");
        for (unsigned n = 173; n < frame; ++n)
            check(std::abs(out[c][n - 173] - input.source[0][c][n]) < 1e-6, "recovered channel");
    }
    check(player->seek(frame + 7, ooa::IamfPlaybackSelection{binaural}).status == Status::ok, "seek to headphones");
    check(player->info().elements.at(0).channels == 2 && !player->info().tail_samples, "headphone stereo layer");
    check(player->read(frame, out).status == Status::ok && player->position() == 2 * frame, "read headphones");
    check(player->read(frame, out).status == Status::ok && player->read(1, out).status == Status::end_of_stream,
          "read to end");
    check(player->drain(out).status == Status::end_of_stream && out.empty(), "direct signal has no tail");
}

// Only the enhancement layer carries the four height signals. The input
// hands out each byte once, including across an intra-frame change.
void stream_playback() {
    using enum ooa::OarTarget;
    using Status = ooa::IamfPlaybackStatus;
    const auto input = iamf_scalable::selection_stream(iamf_scalable::SelectionSignal::height);
    std::size_t at = 0;
    auto next = [&](std::span<std::uint8_t> chunk) {
        const auto count = std::min<std::size_t>({257, chunk.size(), input.bytes.size() - at});
        std::copy_n(input.bytes.begin() + at, count, chunk.begin());
        at += count;
        return count;
    };
    ooa::IamfPlaybackResult result;
    auto player = ooa::IamfPlaybackCursor::open_stream(next, {surround_7_1}, surround_7_1_4, result);
    check(player && player->info().elements.at(0).channels == 8, "open 7.1 stream");
    std::vector<std::vector<float>> out;
    check(player->read(frame, out).status == Status::ok && out.size() == 8, "7.1 base layer");
    for (const auto& plane : out)
        check(plane.size() == frame && std::all_of(plane.begin(), plane.end(), [](float x) { return x == 0; }),
              "base layer silence");
    check(player->read(71, out).status == Status::ok, "partial base frame");
    check(player->select({surround_7_1_4}).status == Status::ok && player->position() == frame + 71,
          "switch to height layer");
    for (unsigned u = 1; u < input.source.size(); ++u) {
        check(player->read(frame, out).status == Status::ok && out.size() == 12, "height layer");
        const unsigned begin = u == 1 ? 71 : 0;
        for (unsigned c = 0; c < 12; ++c) {
            check(out[c].size() == frame - begin, "height frame length");
            for (unsigned n = begin; n < frame; ++n)
                check(std::abs(out[c][n - begin] - input.source[u][c][n]) < 1e-6, "height source channel");
        }
    }
    check(player->read(1, out).status == Status::end_of_stream && at == input.bytes.size(), "stream end");
}

// Presentation 1 carries the first stereo pair, presentation 4 the second
// in the base layer of a 5.1 bed. The output layout stays stereo.
void stream_presentations() {
    using enum ooa::OarTarget;
    using Status = ooa::IamfPlaybackStatus;
    const auto input = mixed_presentations();
    std::size_t at = 0;
    auto next = [&](std::span<std::uint8_t> chunk) {
        const auto count = std::min<std::size_t>({97, chunk.size(), input.bytes.size() - at});
        std::copy_n(input.bytes.begin() + at, count, chunk.begin());
        at += count;
        return count;
    };
    ooa::IamfPlaybackResult result;
    auto player = ooa::IamfPlaybackCursor::open_stream(next, {stereo}, {stereo, 4}, result);
    check(player && player->info().mix_presentation_id == 1, "open first presentation");
    std::vector<std::vector<float>> out;
    unsigned sample = 0;
    const auto verify = [&](unsigned id, unsigned first_signal, unsigned end) {
        const auto bytes = at;
        check(player->select({stereo, id}).status == Status::ok && at == bytes, "select without reading");
        check(player->info().elements.at(0).id == 10 * id && player->position() == sample, "element and sample");
        while (sample < end) {
            check(player->read(end - sample, out).status == Status::ok && out.size() == 2, "read selected mix");
            const unsigned count = std::min(end - sample, frame - sample % frame);
            for (unsigned c : {0u, 1u}) {
                check(out[c].size() == count, "mix slice length");
                for (unsigned n = 0; n < count; ++n)
                    check(out[c][n] == tone(first_signal + c, sample + n) / 32768.0f, "presentation signal");
            }
            sample += count;
        }
    };
    verify(1, 0, 113);
    verify(4, 2, 2 * frame + 7);
    verify(1, 0, 3 * frame);
    check(player->read(1, out).status == Status::end_of_stream && at == input.bytes.size(), "mix stream end");
}

// Three independent stereo pairs. Their order on the wire changes every
// unit. The output order must follow the request, including after a switch.
void simultaneous_presentations() {
    using Cursor = ooa::IamfPlaybackCursor;
    using Status = ooa::IamfPlaybackStatus;
    using ooa::OarTarget::stereo;
    auto bytes = ia_sequence_header();
    append(bytes, lpcm_codec_config(1, frame));
    for (unsigned i = 0; i < 3; ++i) append(bytes, channel_element(10 + i, 1, {i}, 1, 1));
    for (unsigned i = 0; i < 3; ++i)
        append(bytes, mix_presentation_obu(100 + i, 48000, {{10 + i, 20 + i}}, 30 + i));
    for (unsigned u = 0; u < 3; ++u) {
        append(bytes, obu(temporal_delimiter, {}));
        for (unsigned k = 0; k < 3; ++k) {
            const auto i = (u + k) % 3;
            std::vector<std::int16_t> pcm(2 * frame);
            for (unsigned n = 0; n < frame; ++n)
                for (unsigned c : {0u, 1u}) pcm[2 * n + c] = tone(2 * i + c, u * frame + n);
            append(bytes, lpcm_frame(i, pcm, u == 2 ? 23 : 0, u == 0 ? 17 : 0));
        }
    }
    std::size_t at = 0;
    auto next = [&](std::span<std::uint8_t> chunk) {
        const auto count = std::min<std::size_t>({59, chunk.size(), bytes.size() - at});
        std::copy_n(bytes.begin() + at, count, chunk.begin());
        at += count;
        return count;
    };
    const std::array<ooa::IamfPlaybackSelection, 3> choices{{{stereo, 102}, {stereo, 100}, {stereo, 101}}};
    ooa::IamfPlaybackResult result;
    auto player = Cursor::open_stream(next, choices, result);
    check(player && player->outputs().size() == choices.size(), "open three presentations");
    constexpr unsigned valid = 3 * frame - 17 - 23;
    std::vector<Cursor::Planes> out;
    for (unsigned sample = 0; sample < valid;) {
        const auto count = std::min({127u, valid - sample, frame - (sample + 17) % frame});
        if (sample == 127) check(player->select(choices[2]).status == Status::ok, "select third output");
        check(player->read_all(127, out).status == Status::ok && out.size() == choices.size(), "read three outputs");
        for (std::size_t i = 0; i < choices.size(); ++i) {
            const auto id = *choices[i].mix_presentation_id;
            check(player->outputs()[i].mix_presentation_id == id && out[i].size() == 2, "output presentation");
            for (unsigned c : {0u, 1u}) {
                check(out[i][c].size() == count, "presentation slice");
                for (unsigned n = 0; n < count; ++n)
                    check(out[i][c][n] == tone(2 * (id - 100) + c, 17 + sample + n) / 32768.0f, "source PCM");
            }
        }
        sample += count;
        check(player->position() == sample, "shared sample position");
    }
    check(player->read_all(1, out).status == Status::end_of_stream && at == bytes.size(), "stream end");
    check(player->drain_all(out).status == Status::end_of_stream && out.empty(), "no speaker tails");
}

} // namespace

int main() {
    try {
        scalable_playback();
        stream_playback();
        stream_presentations();
        simultaneous_presentations();
        ooa::IamfReader reader;
        const auto bytes = stream();
        check(reader.push(bytes) == ooa::IamfStatus::ok, "push");
        const auto end = reader.finish();
        check(end == ooa::IamfStatus::ok || end == ooa::IamfStatus::end_of_stream, "finish");
        std::vector<ooa::IamfFrame> frames;
        while (auto f = reader.pop()) frames.push_back(std::move(*f));
        check(frames.size() == 3 && reader.elements().size() == 1, "frames");
        const auto& plane = frames[1].elements[0].planes[0];
        check(plane.id == ooa::iamf_signal_id(10, 0) && plane.samples[7] == tone(0, frame + 7) / 32768.0f, "element PCM");
        check(frames[0].scene && frames[0].scene->data().elements.size() == 1, "scene binding");

        ooa::OarDiagnostic d;
        auto speakers = ooa::OarRenderer::create({ooa::OarTarget::surround_5_1, 48000, frame}, reader.elements(), d);
        auto ears = ooa::OarRenderer::create({ooa::OarTarget::binaural, 48000, frame}, reader.elements(), d);
        check(speakers && ears && speakers->channels().size() == 6 && ears->channels().size() == 2, "renderers");
        // ACN 0 of a point source has unity weight. Give the right ear a
        // 15-sample delay and opposite polarity, then release the input bank.
        const auto custom = [&] {
            std::vector<float> left(16 * 16), right(16 * 16);
            left[0] = 1;
            right[15] = -0.5f;
            return ooa::OarRenderer::create({ooa::OarTarget::binaural, 48000, frame}, reader.elements(), d, left, right);
        }();
        check(custom && custom->tail_samples() == 15 && custom->reset() == ooa::OarStatus::ok, "external filters");
        std::vector<double> energy(6), ear(2);
        std::vector<float> delayed(15);
        for (const auto& f : frames) {
            std::vector<std::vector<float>> out;
            check(speakers->render(f, out) == ooa::OarStatus::ok, "render speakers");
            for (std::size_t c = 0; c < 6; ++c)
                for (float v : out[c]) energy[c] += double(v) * v;
            check(ears->render(f, out) == ooa::OarStatus::ok, "render ears");
            for (std::size_t c = 0; c < 2; ++c)
                for (float v : out[c]) {
                    check(std::isfinite(v), "finite binaural output");
                    ear[c] += double(v) * v;
                }
            check(custom->render(f, out) == ooa::OarStatus::ok, "render external filters");
            const auto& input = f.elements[0].planes[0].samples;
            const auto first = delayed.size() - 15;
            delayed.insert(delayed.end(), input.begin(), input.end());
            for (unsigned n = 0; n < frame; ++n) {
                check(std::abs(out[0][n] - input[n]) < 1e-6, "external left ear");
                check(std::abs(out[1][n] + 0.5f * delayed[first + n]) < 1e-6, "external right ear");
            }
        }
        // A source at +110 degrees: the left surround speaker and the left ear.
        double total = 0;
        for (double e : energy) total += e;
        check(energy[4] > 0.9 * total, "left surround routing");
        check(ear[0] > ear[1], "left ear level");
        std::vector<std::vector<float>> tail;
        check(ears->drain(tail) == ooa::OarStatus::ok && tail[0].size() == ears->tail_samples(), "binaural tail");
        check(custom->drain(tail) == ooa::OarStatus::ok && tail[1].size() == 15, "external filter tail");
        for (unsigned n = 0; n < 15; ++n)
            check(std::abs(tail[1][n] + 0.5f * delayed[delayed.size() - 15 + n]) < 1e-6, "right ear tail");
    } catch (const std::exception& error) {
        std::cerr << "installed IAMF SDK test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
