// SPDX-License-Identifier: Apache-2.0
// FLAC in IAMF (section 3.11.4) with streams encoded here by the pinned
// libFLAC: one FLAC stream per IAMF substream, coupled pairs as stereo FLAC
// and the rest as mono, all sharing the STREAMINFO of the codec config.
//
// FLAC is lossless, so the independent reference is the source itself: every
// decoded sample equals its source sample divided by 2^(bits - 1), for 16- and
// 24-bit samples, frames of 480, 960 and 1024 samples, mono, stereo and 5.1
// elements (each channel on its own plane in liboar's order). Also: OBU trims
// at the start and end; byte-wise, random and whole-buffer input; reset and
// replay; decoding from a later temporal unit; the descriptor catalogue.
#include "fixtures/iamf_stream.hpp"
#include "ooa/iamf_reader.hpp"

#include <FLAC/stream_encoder.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <variant>

using namespace ooa;
using namespace iamf_fixture;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr);                        \
    } while (false)

namespace {

struct Case {
    const char* name;
    unsigned layout;              // IAMF loudspeaker_layout.
    std::vector<unsigned> coded;  // Output plane of each coded channel: coupled pairs, then mono.
    unsigned coupled;
    unsigned bits, frame, units;
    unsigned trim_start, trim_end; // Of the first and the last unit.
    unsigned rate = 48000;
    bool noise = false;           // Full-scale white noise, which FLAC cannot compress.
};

// Channel k, sample n: a tone, a noise burst and both full-scale extremes, all
// different per channel; or white noise throughout.
std::vector<std::vector<std::int32_t>> source(const Case& c) {
    const auto channels = c.coded.size();
    const std::int64_t top = (std::int64_t{1} << (c.bits - 1)) - 1, bottom = -top - 1;
    std::vector<std::vector<std::int32_t>> out(channels, std::vector<std::int32_t>(std::size_t(c.frame) * c.units));
    std::mt19937 random(11);
    for (std::size_t k = 0; k < channels; ++k)
        for (std::size_t n = 0; n < out[k].size(); ++n) {
            if (c.noise) {
                out[k][n] = static_cast<std::int32_t>(bottom + std::int64_t(random() % std::uint64_t(top - bottom + 1)));
                continue;
            }
            double v = 0.6 * std::sin(2 * 3.141592653589793 * (200.0 + 150.0 * double(k)) * double(n) / c.rate);
            if ((n / 300 + k) % 4 == 1) v += 0.3 * (double(random() % 20001) / 10000.0 - 1.0);
            auto x = static_cast<std::int64_t>(std::llround(v * double(top)));
            if (n % 997 == 13 * k) x = top;
            if (n % 991 == 7 * k) x = bottom;
            out[k][n] = static_cast<std::int32_t>(std::clamp(x, bottom, top));
        }
    return out;
}

struct Encoded {
    Bytes config;                     // decoder_config: STREAMINFO, the last METADATA_BLOCK.
    std::vector<std::vector<Bytes>> frames; // [substream][unit]
};

struct Sink {
    Bytes header;
    std::vector<Bytes> frames;
};

FLAC__StreamEncoderWriteStatus write(const FLAC__StreamEncoder*, const FLAC__byte buffer[], size_t bytes,
                                     uint32_t samples, uint32_t, void* user) {
    auto& sink = *static_cast<Sink*>(user);
    if (samples == 0)
        sink.header.insert(sink.header.end(), buffer, buffer + bytes);
    else
        sink.frames.emplace_back(buffer, buffer + bytes);
    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

// Each substream as its own FLAC stream of one frame per temporal unit.
Encoded encode(const Case& c, const std::vector<std::vector<std::int32_t>>& planes) {
    Encoded out;
    std::size_t channel = 0;
    const auto substreams = c.coded.size() - c.coupled;
    for (std::size_t s = 0; s < substreams; ++s) {
        const unsigned width = s < c.coupled ? 2 : 1;
        Sink sink;
        auto* e = FLAC__stream_encoder_new();
        CHECK(e && FLAC__stream_encoder_set_channels(e, width) && FLAC__stream_encoder_set_bits_per_sample(e, c.bits) &&
              FLAC__stream_encoder_set_sample_rate(e, c.rate) && FLAC__stream_encoder_set_blocksize(e, c.frame) &&
              FLAC__stream_encoder_set_compression_level(e, 5) && FLAC__stream_encoder_set_streamable_subset(e, true));
        CHECK(FLAC__stream_encoder_init_stream(e, write, nullptr, nullptr, nullptr, &sink) ==
              FLAC__STREAM_ENCODER_INIT_STATUS_OK);
        std::vector<FLAC__int32> interleaved;
        for (std::size_t n = 0; n < planes[0].size(); ++n)
            for (unsigned w = 0; w < width; ++w) interleaved.push_back(planes[c.coded[channel + w]][n]);
        CHECK(FLAC__stream_encoder_process_interleaved(e, interleaved.data(), unsigned(planes[0].size())));
        CHECK(FLAC__stream_encoder_finish(e));
        FLAC__stream_encoder_delete(e);
        channel += width;
        CHECK(sink.frames.size() == c.units);
        out.frames.push_back(std::move(sink.frames));
        if (s == 0) {
            // "fLaC", then STREAMINFO (type 0, 34 bytes) first; keep it alone, marked last.
            CHECK(sink.header.size() >= 4 + 4 + 34 && std::memcmp(sink.header.data(), "fLaC", 4) == 0 &&
                  (sink.header[4] & 0x7f) == 0);
            out.config.assign(sink.header.begin() + 4, sink.header.begin() + 4 + 4 + 34);
            out.config[0] |= 0x80;
        }
    }
    return out;
}

Bytes descriptors(const Case& c, const Encoded& e) {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, codec_config_obu(1, "fLaC", c.frame, e.config));
    std::vector<unsigned> ids(e.frames.size());
    for (unsigned i = 0; i < ids.size(); ++i) ids[i] = i;
    append(out, channel_element(10, 1, ids, c.layout, c.coupled));
    append(out, mix_presentation_obu(100, c.rate, {{10, 31, 0, {}, {}}}, 32));
    return out;
}

Bytes unit(const Case& c, const Encoded& e, unsigned u) {
    Bytes out;
    append(out, obu(temporal_delimiter, {}));
    const unsigned start = u == 0 ? c.trim_start : 0, end = u + 1 == c.units ? c.trim_end : 0;
    for (unsigned s = 0; s < e.frames.size(); ++s) append(out, audio_frame_obu(s, e.frames[s][u], end, start));
    return out;
}

std::vector<IamfFrame> decode(const Bytes& bytes, std::size_t chunk = 0, IamfReaderConfig config = {}) {
    IamfReader reader(config);
    std::vector<IamfFrame> frames;
    std::mt19937 random(5);
    for (std::size_t at = 0; at < bytes.size();) {
        const auto n = std::min(bytes.size() - at, chunk == 0 ? bytes.size() : chunk == 1000000 ? 1 + random() % 89 : chunk);
        const auto status = reader.push(std::span(bytes).subspan(at, n));
        CHECK(status == IamfStatus::ok || status == IamfStatus::need_input);
        at += n;
        while (auto f = reader.pop()) frames.push_back(std::move(*f));
    }
    const auto status = reader.finish();
    CHECK(status == IamfStatus::ok || status == IamfStatus::end_of_stream);
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    return frames;
}

bool same_planes(const IamfFrame& a, const IamfFrame& b) {
    return a.info.start_sample == b.info.start_sample && a.info.codec_valid.begin == b.info.codec_valid.begin &&
           a.info.codec_valid.end == b.info.codec_valid.end && a.elements.at(0).planes.size() == b.elements.at(0).planes.size() &&
           std::equal(a.elements[0].planes.begin(), a.elements[0].planes.end(), b.elements[0].planes.begin(),
                      [](const SignalPlane& x, const SignalPlane& y) { return x.id == y.id && x.samples == y.samples; });
}

void lossless(const Case& c) {
    const auto planes = source(c);
    const auto encoded = encode(c, planes);
    if (c.noise) CHECK(encoded.frames[0][0].size() > 3 * 8192);
    const auto head = descriptors(c, encoded);
    Bytes bytes = head;
    for (unsigned u = 0; u < c.units; ++u) append(bytes, unit(c, encoded, u));

    // The catalogue reads the sample rate and depth from STREAMINFO.
    IamfDescriptors described;
    IamfDiagnostic d;
    CHECK(describe_iamf(bytes, true, described, d) == IamfStatus::ok && described.codecs.size() == 1);
    CHECK(described.codecs[0].codec == "fLaC" && described.codecs[0].sample_rate == c.rate &&
          described.codecs[0].sample_size == c.bits && described.codecs[0].samples_per_frame == c.frame);
    CHECK(!iamf_presentation_support(bytes));

    const auto frames = decode(bytes);
    CHECK(frames.size() == c.units);
    const float scale = float(1u << (c.bits - 1));
    for (unsigned u = 0; u < c.units; ++u) {
        const auto& f = frames[u];
        CHECK(f.info.sample_rate == c.rate && f.info.sample_count == c.frame && f.info.start_sample == std::int64_t(u) * c.frame);
        CHECK(f.info.codec_valid.begin.value_or(0) == (u == 0 ? c.trim_start : 0));
        CHECK(f.info.codec_valid.end.value_or(c.frame) == c.frame - (u + 1 == c.units ? c.trim_end : 0));
        const auto& e = f.elements.at(0);
        CHECK(e.element_id == 10 && e.planes.size() == planes.size());
        for (std::size_t k = 0; k < planes.size(); ++k) {
            CHECK(e.planes[k].id == iamf_signal_id(10, unsigned(k)));
            for (unsigned n = 0; n < c.frame; ++n)
                CHECK(e.planes[k].samples[n] == float(planes[k][std::size_t(u) * c.frame + n]) / scale);
        }
        // Mono, stereo and 5.1 bind as named beds.
        CHECK(f.scene && std::holds_alternative<DirectSpeakers>(f.scene->data().elements.at(0).content));
    }

    // Byte-wise and random chunks, and a reset reader replaying the stream.
    for (std::size_t chunk : {std::size_t{1}, std::size_t{1000000}}) {
        const auto pieces = decode(bytes, chunk);
        CHECK(pieces.size() == frames.size());
        for (std::size_t i = 0; i < frames.size(); ++i) CHECK(same_planes(pieces[i], frames[i]));
    }
    IamfReader reader;
    CHECK(reader.push(bytes) == IamfStatus::ok);
    while (reader.pop()) {}
    reader.reset();
    CHECK(reader.push(bytes) == IamfStatus::ok);
    CHECK(reader.finish() != IamfStatus::invalid_data);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto again = reader.pop();
        CHECK(again && same_planes(*again, frames[i]));
    }

    // FLAC frames stand alone: starting at a later unit gives the same samples.
    if (c.units > 2) {
        Bytes later = head;
        for (unsigned u = 2; u < c.units; ++u) append(later, unit(c, encoded, u));
        const auto tail = decode(later, 0, {.start_sample = 2 * std::int64_t(c.frame)});
        CHECK(tail.size() == c.units - 2);
        for (std::size_t i = 0; i < tail.size(); ++i) CHECK(same_planes(tail[i], frames[i + 2]));
    }
    std::cout << c.name << ": " << c.units << " units of " << c.frame << " samples, " << planes.size() << " channels at "
              << c.bits << " bits and " << c.rate << " Hz decode losslessly\n";
}

// STREAMINFO at 12 kHz, a rate outside RFC 9639's common rates, is refused
// before decoding.
void refused_rate() {
    const Case c{"mono 12 kHz", 0, {0}, 0, 16, 240, 1, 0, 0, 12000};
    const auto encoded = encode(c, source(c));
    Bytes bytes = descriptors(c, encoded);
    append(bytes, unit(c, encoded, 0));
    const auto reason = iamf_presentation_support(bytes);
    CHECK(reason && reason->stage == IamfStage::codec && reason->status == IamfStatus::unsupported &&
          reason->message == "sample rate 12000 Hz is not one IAMF allows for fLaC");
}

// What would overrun libiamf's FLAC buffers is refused with a diagnostic
// (flac-bounds.patch): frames longer than the codec config's frame and frames
// of another channel count than their STREAMINFO leave the first unit
// undecoded, a unit cut short between good ones is undecoded although libiamf
// goes on to the next, and a coupled substream whose STREAMINFO is not stereo
// leaves the presentation unconfigured.
void refused_streams() {
    const Case c{"stereo", 1, {0, 1}, 1, 16, 960, 2, 0, 0};
    const auto planes = source(c);
    // Undecoded units fail the push that completes them, before the stream ends.
    auto failure = [](const Bytes& bytes) {
        IamfReader reader;
        const auto status = reader.push(bytes);
        CHECK(status != IamfStatus::ok && status != IamfStatus::need_input);
        CHECK(!reader.pop());
        return reader.diagnostic();
    };
    auto stream = [&](const Case& declared, const Encoded& e) {
        Bytes bytes = descriptors(declared, e);
        for (unsigned u = 0; u < c.units; ++u) append(bytes, unit(c, e, u));
        return bytes;
    };
    const auto encoded = encode(c, planes);
    // 960-sample frames under a codec config of 480.
    auto shorter = c;
    shorter.frame = 480;
    const auto longer = failure(stream(shorter, encoded));
    CHECK(longer.stage == IamfStage::element && longer.status == IamfStatus::invalid_data &&
          longer.message == "libiamf decoded no frame from temporal unit 0" &&
          longer.byte_offset == descriptors(shorter, encoded).size());
    // Mono frames in the coupled substream of a stereo STREAMINFO.
    const Case mono{"mono", 0, {0}, 0, 16, 960, 2, 0, 0};
    const Encoded mixed{encoded.config, encode(mono, planes).frames};
    const auto channels = failure(stream(c, mixed));
    CHECK(channels.stage == IamfStage::element && channels.status == IamfStatus::invalid_data &&
          channels.message == longer.message);
    // A unit cut short between good ones: libiamf drops it and, in the same
    // call, decodes and delivers the next unit; the reader reports the
    // dropped unit at its start and keeps no frame of the next one.
    const Case three{"stereo", 1, {0, 1}, 1, 16, 960, 3, 0, 0};
    const auto later = encode(three, source(three));
    Bytes cut = descriptors(three, later);
    std::size_t second = 0;
    for (unsigned u = 0; u < three.units; ++u) {
        if (u == 1) {
            second = cut.size();
            auto shortened = later;
            shortened.frames[0][1].resize(shortened.frames[0][1].size() / 3);
            append(cut, unit(three, shortened, u));
        } else {
            append(cut, unit(three, later, u));
        }
    }
    IamfReader reader;
    auto status = reader.push(cut);
    if (status == IamfStatus::ok || status == IamfStatus::need_input) status = reader.finish();
    CHECK(status == IamfStatus::invalid_data && reader.diagnostic().stage == IamfStage::element &&
          reader.diagnostic().message == "libiamf decoded no frame from temporal unit 1" &&
          reader.diagnostic().byte_offset == second);
    const auto first = reader.pop();
    CHECK(first && first->unit == 0 && !reader.pop());
    // A STREAMINFO of eight channels for the coupled substream: bits 1 to 3 of
    // its byte 12 hold channels - 1 (RFC 9639 section 8.2), after the 4-byte
    // block header. libiamf does not configure the presentation.
    auto eight = encoded;
    eight.config[16] = static_cast<std::uint8_t>((eight.config[16] & ~0x0e) | 7 << 1);
    const auto configured = failure(stream(c, eight));
    CHECK(configured.status == IamfStatus::unsupported &&
          configured.message.find("does not configure") != std::string::npos);
}

} // namespace

int main() {
    try {
        const auto codecs = iamf_decoded_codecs();
        CHECK(std::ranges::find(codecs, std::string("fLaC")) != codecs.end());
        lossless({"mono", 0, {0}, 0, 16, 960, 3, 0, 0});
        lossless({"stereo", 1, {0, 1}, 1, 16, 480, 4, 100, 77});
        lossless({"5.1", 2, {0, 1, 4, 5, 2, 3}, 2, 24, 1024, 3, 31, 500});
        lossless({"7.1.4", 7, {0, 1, 4, 5, 6, 7, 8, 9, 10, 11, 2, 3}, 5, 24, 480, 2, 0, 0});
        // Frames of about 24 KB, beyond the 8 KB libFLAC asks its read callback for at once.
        lossless({"stereo noise", 1, {0, 1}, 1, 24, 4096, 2, 0, 0, 48000, true});
        refused_streams();
        // Other rates IAMF allows FLAC, the common rates of RFC 9639.
        lossless({"mono 8 kHz", 0, {0}, 0, 16, 160, 3, 0, 0, 8000});
        lossless({"stereo 44.1 kHz", 1, {0, 1}, 1, 16, 441, 3, 41, 100, 44100});
        lossless({"5.1 96 kHz", 2, {0, 1, 4, 5, 2, 3}, 2, 24, 960, 3, 0, 0, 96000});
        lossless({"stereo 192 kHz", 1, {0, 1}, 1, 24, 1920, 2, 0, 0, 192000});
        refused_rate();
    } catch (const std::exception& error) {
        std::cerr << "iamf flac test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
