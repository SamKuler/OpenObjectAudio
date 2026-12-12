// SPDX-License-Identifier: Apache-2.0
// AAC-LC in IAMF (section 3.13.2) with streams encoded here by FFmpeg's AAC
// encoder (the reference prefix of tools/build_ffmpeg_backend.py
// --opus-reference): one AAC-LC stream per IAMF substream, coupled pairs as
// stereo and the rest as mono, each packet one raw_data_block of 1024 samples.
// The encoder primes each stream with 1024 samples, which the first audio
// frame trims (samples_to_trim_at_start), and pads the last frame, which the
// last audio frame trims at its end.
//
// IamfReader decodes AAC-LC with the AAC decoder of the FFmpeg the library
// links (third_party/iamf/aac-ffmpeg.patch). The references:
// - the same packets of every substream decoded by the reference prefix's AAC
//   decoder, a separate build of the same decoder: every plane equals it,
//   trimmed samples included, so the adapter neither delays, drops nor
//   reorders samples;
// - the source itself, independently of any AAC decoder: each channel is its
//   own linear chirp, which matches itself at no shift but its own, and after
//   the trims the output matches it best at a shift of zero within 1200
//   samples either way, at 10 dB or more (the rest is coding noise), so the
//   priming trim lines the output up with the source.
// Also: mono, stereo and 5.1 elements (each channel on its own plane in
// liboar's order), 44.1 kHz, decoding from a later unit after one unit of
// pre-roll (audio_roll_distance -1) against decoding from the start, a
// truncated packet, and the decoder configs IAMF does not allow AAC-LC.
#include "fixtures/iamf_stream.hpp"
#include "ooa/iamf_reader.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

using namespace ooa;
using namespace iamf_fixture;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr);                        \
    } while (false)

namespace {

constexpr unsigned frame_size = 1024;

struct Case {
    const char* name;
    unsigned layout;             // IAMF loudspeaker_layout.
    std::vector<unsigned> coded; // Output plane of each coded channel: coupled pairs, then mono.
    unsigned coupled;
    unsigned rate;
    std::size_t samples;         // Source length per channel.
};

// Channel k: its own linear chirp from 200 + 150k Hz to 3000 + 400k Hz over
// the source, faded in over 256 samples. Unlike a tone it repeats at no shift.
std::vector<std::vector<float>> source(const Case& c) {
    std::vector<std::vector<float>> out(c.coded.size(), std::vector<float>(c.samples));
    const double length = double(c.samples) / c.rate;
    for (std::size_t k = 0; k < out.size(); ++k) {
        const double from = 200.0 + 150.0 * double(k), to = 3000.0 + 400.0 * double(k);
        for (std::size_t n = 0; n < c.samples; ++n) {
            const double t = double(n) / c.rate, fade = std::min(1.0, double(n) / 256.0);
            const double phase = 2 * 3.141592653589793 * (from * t + (to - from) * t * t / (2 * length));
            out[k][n] = float(0.4 * fade * std::sin(phase));
        }
    }
    return out;
}

struct Stream {
    Bytes config;                        // AudioSpecificConfig, as the encoder writes it.
    std::vector<Bytes> packets;          // One raw_data_block per 1024 samples.
};

// One AAC-LC stream of the given source channels, at 96 kbit/s per channel.
Stream encode(const std::vector<const std::vector<float>*>& channels, unsigned rate) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    CHECK(codec && std::string(codec->name) == "aac");
    AVCodecContext* e = avcodec_alloc_context3(codec);
    CHECK(e);
    e->sample_rate = int(rate);
    e->sample_fmt = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&e->ch_layout, int(channels.size()));
    e->bit_rate = 96000 * std::int64_t(channels.size());
    e->profile = AV_PROFILE_AAC_LOW;
    e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    e->thread_count = 1;
    // Without perceptual noise substitution the decoder holds no random state,
    // so one unit of pre-roll restores it exactly.
    CHECK(av_opt_set_int(e->priv_data, "aac_pns", 0, 0) == 0);
    CHECK(avcodec_open2(e, codec, nullptr) == 0);
    CHECK(e->frame_size == int(frame_size) && e->initial_padding == int(frame_size) && e->extradata_size >= 2);
    Stream out;
    out.config.assign(e->extradata, e->extradata + e->extradata_size);
    AVFrame* f = av_frame_alloc();
    AVPacket* p = av_packet_alloc();
    CHECK(f && p);
    auto drain = [&] {
        for (;;) {
            const int got = avcodec_receive_packet(e, p);
            if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) break;
            CHECK(got == 0);
            out.packets.emplace_back(p->data, p->data + p->size);
            av_packet_unref(p);
        }
    };
    const std::size_t length = channels[0]->size();
    for (std::size_t at = 0; at < length; at += frame_size) {
        const auto n = std::min<std::size_t>(frame_size, length - at);
        f->nb_samples = int(n);
        f->format = AV_SAMPLE_FMT_FLTP;
        f->sample_rate = int(rate);
        CHECK(av_channel_layout_copy(&f->ch_layout, &e->ch_layout) == 0);
        CHECK(av_frame_get_buffer(f, 0) == 0);
        for (std::size_t c = 0; c < channels.size(); ++c)
            std::memcpy(f->extended_data[c], channels[c]->data() + at, n * sizeof(float));
        f->pts = std::int64_t(at);
        CHECK(avcodec_send_frame(e, f) == 0);
        av_frame_unref(f);
        drain();
    }
    CHECK(avcodec_send_frame(e, nullptr) == 0);
    drain();
    av_packet_free(&p);
    av_frame_free(&f);
    avcodec_free_context(&e);
    // The priming frame, then every frame of the source, the last one partial;
    // whatever the encoder adds after them holds no source sample.
    const auto frames = (length + frame_size - 1) / frame_size + 1;
    CHECK(out.packets.size() >= frames);
    out.packets.resize(frames);
    return out;
}

// The packets of one stream through the reference AAC decoder: frame u's
// planes, each 1024 samples.
std::vector<std::vector<std::vector<float>>> reference_decode(const Stream& s, unsigned channels, unsigned rate,
                                                              std::size_t first = 0) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    CHECK(codec && std::string(codec->name) == "aac");
    AVCodecContext* d = avcodec_alloc_context3(codec);
    CHECK(d);
    d->extradata = static_cast<std::uint8_t*>(av_mallocz(s.config.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    CHECK(d->extradata);
    std::memcpy(d->extradata, s.config.data(), s.config.size());
    d->extradata_size = int(s.config.size());
    d->thread_count = 1;
    d->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
    CHECK(avcodec_open2(d, codec, nullptr) == 0);
    AVFrame* f = av_frame_alloc();
    AVPacket* p = av_packet_alloc();
    CHECK(f && p);
    std::vector<std::vector<std::vector<float>>> out;
    for (std::size_t u = first; u < s.packets.size(); ++u) {
        CHECK(av_new_packet(p, int(s.packets[u].size())) == 0);
        std::memcpy(p->data, s.packets[u].data(), s.packets[u].size());
        CHECK(avcodec_send_packet(d, p) == 0);
        av_packet_unref(p);
        CHECK(avcodec_receive_frame(d, f) == 0);
        CHECK(f->format == AV_SAMPLE_FMT_FLTP && f->ch_layout.nb_channels == int(channels) &&
              f->nb_samples == int(frame_size) && f->sample_rate == int(rate));
        auto& planes = out.emplace_back(channels);
        for (unsigned c = 0; c < channels; ++c) {
            const auto* x = reinterpret_cast<const float*>(f->extended_data[c]);
            planes[c].assign(x, x + frame_size);
        }
        av_frame_unref(f);
    }
    av_packet_free(&p);
    av_frame_free(&f);
    avcodec_free_context(&d);
    return out;
}

struct Encoded {
    std::vector<Stream> streams; // One per substream.
    unsigned trim_end{};         // Of the last unit.
    std::size_t units() const { return streams[0].packets.size(); }
};

Encoded encode(const Case& c, const std::vector<std::vector<float>>& planes) {
    Encoded out;
    std::size_t channel = 0;
    const auto substreams = c.coded.size() - c.coupled;
    for (std::size_t s = 0; s < substreams; ++s) {
        const unsigned width = s < c.coupled ? 2 : 1;
        std::vector<const std::vector<float>*> channels;
        for (unsigned w = 0; w < width; ++w) channels.push_back(&planes[channel + w]);
        out.streams.push_back(encode(channels, c.rate));
        channel += width;
    }
    out.trim_end = unsigned(out.units() * frame_size - frame_size - c.samples);
    return out;
}

// The codec config's DecoderConfigDescriptor (ISO/IEC 14496-1 section
// 7.2.6.6): MPEG-4 audio (0x40), audio stream (5), buffer size and bitrates,
// then the DecoderSpecificInfo: the encoder's AudioSpecificConfig with
// channelConfiguration 2, as IAMF requires.
Bytes decoder_config(Bytes asc) {
    asc[1] = static_cast<std::uint8_t>((asc[1] & ~0x78) | 2 << 3);
    Bytes out{0x04, static_cast<std::uint8_t>(13 + 2 + asc.size()), 0x40, 0x15, 0x00, 0x18, 0x00};
    be32(out, 192000);
    be32(out, 192000);
    out.push_back(0x05);
    out.push_back(static_cast<std::uint8_t>(asc.size()));
    append(out, asc);
    return out;
}

Bytes descriptors(const Case& c, const Bytes& config, unsigned samples_per_frame = frame_size,
                  std::int16_t roll_distance = -1) {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, codec_config_obu(1, "mp4a", samples_per_frame, config, roll_distance));
    std::vector<unsigned> ids(c.coded.size() - c.coupled);
    for (unsigned i = 0; i < ids.size(); ++i) ids[i] = i;
    append(out, channel_element(10, 1, ids, c.layout, c.coupled));
    append(out, mix_presentation_obu(100, c.rate, {{10, 31, 0, {}, {}}}, 32));
    return out;
}

// Temporal unit u: the priming frame is trimmed whole, the padding of the last.
Bytes unit(const Encoded& e, std::size_t u) {
    Bytes out;
    append(out, obu(temporal_delimiter, {}));
    const unsigned start = u == 0 ? frame_size : 0, end = u + 1 == e.units() ? e.trim_end : 0;
    for (unsigned s = 0; s < e.streams.size(); ++s) append(out, audio_frame_obu(s, e.streams[s].packets[u], end, start));
    return out;
}

std::vector<IamfFrame> decode(const Bytes& bytes, IamfReaderConfig config = {}) {
    IamfReader reader(config);
    std::vector<IamfFrame> frames;
    const auto status = reader.push(bytes);
    CHECK(status == IamfStatus::ok || status == IamfStatus::need_input);
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    const auto end = reader.finish();
    CHECK(end == IamfStatus::ok || end == IamfStatus::end_of_stream);
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    return frames;
}

// Signal to difference ratio of `actual` against `reference` shifted by lag,
// over the samples both cover inside [from, to).
double snr_db(const std::vector<float>& reference, const std::vector<float>& actual, std::ptrdiff_t lag,
              std::size_t from, std::size_t to) {
    double signal = 0, noise = 0;
    for (std::size_t n = from; n < to; ++n) {
        const auto r = std::ptrdiff_t(n) - lag;
        if (r < 0 || std::size_t(r) >= reference.size()) continue;
        signal += double(reference[std::size_t(r)]) * reference[std::size_t(r)];
        const double d = double(actual[n]) - reference[std::size_t(r)];
        noise += d * d;
    }
    return 10 * std::log10(signal / std::max(noise, 1e-30));
}

// Largest difference between the reader's planes and the reference decode of
// the same units by a fresh decoder from unit `first` on, frame by frame, all
// 1024 samples of each.
double difference(const Case& c, const Encoded& e, const std::vector<IamfFrame>& frames, std::size_t first) {
    std::vector<std::vector<std::vector<std::vector<float>>>> reference; // [substream][unit][channel]
    for (std::size_t s = 0; s < e.streams.size(); ++s)
        reference.push_back(reference_decode(e.streams[s], s < c.coupled ? 2 : 1, c.rate, first));
    double worst = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& planes = frames[i].elements.at(0).planes;
        std::size_t channel = 0;
        for (std::size_t s = 0; s < e.streams.size(); ++s)
            for (const auto& ref : reference[s][i]) {
                const auto& got = planes.at(c.coded[channel++]).samples;
                CHECK(got.size() == frame_size);
                for (unsigned n = 0; n < frame_size; ++n) worst = std::max(worst, double(std::abs(got[n] - ref[n])));
            }
    }
    return worst;
}

void decodes(const Case& c) {
    const auto planes = source(c);
    const auto encoded = encode(c, planes);
    const auto config = decoder_config(encoded.streams[0].config);
    const auto head = descriptors(c, config);
    Bytes bytes = head;
    for (std::size_t u = 0; u < encoded.units(); ++u) append(bytes, unit(encoded, u));

    // The catalogue reads the sample rate from the AudioSpecificConfig.
    IamfDescriptors described;
    IamfDiagnostic d;
    CHECK(describe_iamf(bytes, true, described, d) == IamfStatus::ok && described.codecs.size() == 1);
    CHECK(described.codecs[0].codec == "mp4a" && described.codecs[0].sample_rate == c.rate &&
          described.codecs[0].samples_per_frame == frame_size && described.codecs[0].roll_distance == -1);
    CHECK(!iamf_presentation_support(bytes));

    const auto frames = decode(bytes);
    CHECK(frames.size() == encoded.units());
    for (std::size_t u = 0; u < frames.size(); ++u) {
        const auto& f = frames[u];
        CHECK(f.info.sample_rate == c.rate && f.info.sample_count == frame_size &&
              f.info.start_sample == std::int64_t(u) * frame_size);
        CHECK(f.info.codec_valid.begin.value_or(0) == (u == 0 ? frame_size : 0));
        CHECK(f.info.codec_valid.end.value_or(frame_size) == frame_size - (u + 1 == frames.size() ? encoded.trim_end : 0));
        const auto& element = f.elements.at(0);
        CHECK(element.element_id == 10 && element.planes.size() == planes.size());
        for (std::size_t k = 0; k < planes.size(); ++k) CHECK(element.planes[k].id == iamf_signal_id(10, unsigned(k)));
        CHECK(f.scene && std::holds_alternative<DirectSpeakers>(f.scene->data().elements.at(0).content));
    }
    const double same = difference(c, encoded, frames, 0);
    CHECK(same <= 1e-6);

    // Against the source: the valid samples of every plane, in order.
    std::vector<std::vector<float>> output(planes.size());
    for (const auto& f : frames) {
        const unsigned begin = f.info.codec_valid.begin.value_or(0), end = f.info.codec_valid.end.value_or(frame_size);
        for (std::size_t k = 0; k < planes.size(); ++k) {
            const auto& x = f.elements[0].planes[c.coded[k]].samples;
            output[k].insert(output[k].end(), x.begin() + begin, x.begin() + end);
        }
    }
    std::cout << c.name << " (" << c.rate << " Hz, " << frames.size() << " units): reader against the reference "
              << "decoder " << same << "; channel | best shift | SNR to source there (dB)\n";
    for (std::size_t k = 0; k < planes.size(); ++k) {
        CHECK(output[k].size() == c.samples);
        const std::size_t from = 1200, to = c.samples - 1200;
        std::ptrdiff_t best = 0;
        double best_snr = -INFINITY;
        for (std::ptrdiff_t lag = -1200; lag <= 1200; ++lag) {
            const double s = snr_db(planes[k], output[k], lag, from, to);
            if (s > best_snr) best_snr = s, best = lag;
        }
        std::cout << "  " << k << " | " << best << " | " << std::fixed << std::setprecision(1) << best_snr
                  << std::defaultfloat << '\n';
        CHECK(best == 0 && best_snr >= 10);
    }

    // Decoding from a later unit k after one unit of pre-roll (audio_roll_distance
    // -1, section 3.5): every unit equals a fresh reference decoder's from k - 1;
    // from k on, the same samples as decoding from the start, while the pre-roll
    // unit itself lacks the overlap of the unit before it.
    for (std::size_t k : {std::size_t{2}, frames.size() - 1}) {
        Bytes later = head;
        for (std::size_t u = k - 1; u < encoded.units(); ++u) append(later, unit(encoded, u));
        const auto tail = decode(later, {.start_sample = std::int64_t(k - 1) * frame_size});
        CHECK(tail.size() == encoded.units() - (k - 1));
        CHECK(tail[0].info.start_sample == std::int64_t(k - 1) * frame_size);
        CHECK(difference(c, encoded, tail, k - 1) <= 1e-6);
        double pre = 0;
        for (std::size_t p = 0; p < tail[0].elements[0].planes.size(); ++p)
            for (unsigned n = 0; n < frame_size; ++n)
                pre = std::max(pre, double(std::abs(tail[0].elements[0].planes[p].samples[n] -
                                                    frames[k - 1].elements[0].planes[p].samples[n])));
        CHECK(pre > 1e-3);
        for (std::size_t i = 1; i < tail.size(); ++i) {
            const auto& a = tail[i].elements[0].planes;
            const auto& b = frames[k - 1 + i].elements[0].planes;
            for (std::size_t p = 0; p < a.size(); ++p) CHECK(a[p].samples == b[p].samples);
        }
    }

    // A packet cut short leaves its unit undecoded: the push that completes the
    // unit fails with the reader's diagnostic.
    Bytes cut = head;
    for (std::size_t u = 0; u < encoded.units(); ++u) {
        if (u != 2) {
            append(cut, unit(encoded, u));
            continue;
        }
        append(cut, obu(temporal_delimiter, {}));
        for (unsigned s = 0; s < encoded.streams.size(); ++s) {
            auto packet = encoded.streams[s].packets[u];
            if (s == 0) packet.resize(packet.size() / 3);
            append(cut, audio_frame_obu(s, packet));
        }
    }
    IamfReader reader;
    auto status = reader.push(cut);
    if (status == IamfStatus::ok || status == IamfStatus::need_input) status = reader.finish();
    CHECK(status == IamfStatus::invalid_data);
    CHECK(reader.diagnostic().stage == IamfStage::element &&
          reader.diagnostic().message == "libiamf decoded no frame from temporal unit 2");
}

// Decoder configs and codec config fields IAMF does not allow AAC-LC are
// refused before decoding, with the reason.
void refused_configs() {
    const Case c{"stereo", 1, {0, 1}, 1, 48000, 4 * frame_size};
    const auto encoded = encode(c, source(c));
    const auto good = decoder_config(encoded.streams[0].config);
    auto refusal = [&](const Bytes& config, unsigned samples_per_frame = frame_size, std::int16_t roll = -1) {
        Bytes bytes = descriptors(c, config, samples_per_frame, roll);
        for (std::size_t u = 0; u < encoded.units(); ++u) append(bytes, unit(encoded, u));
        IamfDescriptors described;
        IamfDiagnostic d;
        CHECK(describe_iamf(bytes, true, described, d) == IamfStatus::ok && described.codecs.size() == 1);
        const auto reason = iamf_presentation_support(bytes);
        CHECK(reason && reason->stage == IamfStage::codec && reason->status == IamfStatus::unsupported &&
              reason->element_id == 10u);
        IamfReader reader;
        auto status = reader.push(bytes);
        if (status == IamfStatus::ok || status == IamfStatus::need_input) status = reader.finish();
        CHECK(status == IamfStatus::unsupported && reader.diagnostic().message == reason->message);
        return std::pair{described.codecs[0].sample_rate, reason->message};
    };
    const std::string config_text = "the mp4a decoder config is not the AAC-LC configuration IAMF allows";
    const std::size_t asc = 17; // The AudioSpecificConfig's first byte.
    CHECK(good[asc] >> 3 == 2);
    // objectTypeIndication 0x67 (MPEG-2 AAC-LC), an upstream stream, another
    // descriptor tag, audioObjectType 5 (SBR), samplingFrequencyIndex 0xf (an
    // explicit rate), channelConfiguration 1, frameLengthFlag 1 (960-sample
    // frames), dependsOnCoreCoder and extensionFlag, a DecoderSpecificInfo
    // longer than its descriptor, and one shorter than an AudioSpecificConfig.
    std::vector<Bytes> wrong(11, good);
    wrong[0][2] = 0x67;
    wrong[1][3] |= 0x02;
    wrong[2][15] = 0x06;
    wrong[3][asc] = static_cast<std::uint8_t>((wrong[3][asc] & 0x07) | 5 << 3);
    wrong[4][asc] |= 0x07;
    wrong[4][asc + 1] |= 0x80;
    wrong[5][asc + 1] = static_cast<std::uint8_t>((wrong[5][asc + 1] & ~0x78) | 1 << 3);
    wrong[6][asc + 1] |= 0x04;
    wrong[7][asc + 1] |= 0x02;
    wrong[8][asc + 1] |= 0x01;
    wrong[9][16] = 0x40;
    wrong[10][1] = 16;
    wrong[10][16] = 1;
    wrong[10].resize(18);
    for (const auto& config : wrong) {
        const auto [rate, message] = refusal(config);
        CHECK(!rate && message.find(config_text) == 0);
    }
    // 960-sample frames in the codec config, and audio_roll_distance 0.
    CHECK(refusal(good, 960).second == "mp4a frames are 1024 samples, the codec config gives 960");
    CHECK(refusal(good, frame_size, 0).second == "mp4a needs audio_roll_distance -1, the codec config gives 0");
}

} // namespace

int main() {
    av_log_set_level(AV_LOG_ERROR);
    try {
        const auto codecs = iamf_decoded_codecs();
        CHECK(std::ranges::find(codecs, std::string("mp4a")) != codecs.end());
        const std::vector<std::uint32_t> rates{7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
                                               64000, 88200, 96000};
        CHECK(iamf_decoded_sample_rates("mp4a") == rates);
        decodes({"stereo", 1, {0, 1}, 1, 48000, 20 * frame_size + 300});
        decodes({"5.1", 2, {0, 1, 4, 5, 2, 3}, 2, 48000, 12 * frame_size + 777});
        decodes({"mono", 0, {0}, 0, 44100, 16 * frame_size});
        refused_configs();
    } catch (const std::exception& error) {
        std::cerr << "iamf aac test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
