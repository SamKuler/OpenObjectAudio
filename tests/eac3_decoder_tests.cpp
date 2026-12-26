// SPDX-License-Identifier: Apache-2.0
#include "../src/backends/eac3_decoder.hpp"
#include "fixtures/ffmpeg/dependent_frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Bytes = std::vector<std::uint8_t>;

void check(bool condition, const char* expr, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + expr);
}
#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

void append(Bytes& dest, const Bytes& source) {
    dest.insert(dest.end(), source.begin(), source.end());
}

Bytes swap_words(Bytes bytes) {
    for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
    return bytes;
}

Bytes container(unsigned key = 2) {
    Bytes bytes(16);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        eac3_fixture::write(bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x5838);
    put(16, 0); // Body length filled below.
    put(2, 0); // Version zero.
    put(3, std::min(key, 7U));
    if (key >= 7) put(4, 2 * (key - 7)); // Fixture keys fit one extension group.
    for (const auto id : {11U, 14U}) {
        put(5, id);
        put(5, 1); // No timing/group/codec data, discard_unknown.
        put(9, 2); // One payload byte.
        put(8, 0xa0 + id);
    }
    put(5, 0);
    put(4, 4); // Primary 8 bits.
    put(8, 0xd7);
    bytes.resize((pos + 7) / 8);
    eac3_fixture::write(bytes, 16, 16, bytes.size() - 4);
    return bytes;
}

int set_aux(Bytes& bytes, const Bytes& content, unsigned tail_bits) {
    const int footer = static_cast<int>(bytes.size()) * 8 - 32;
    const int count = static_cast<int>(content.size()) * 8 + static_cast<int>(tail_bits);
    const int start = footer - count;
    for (std::size_t i = 0; i < content.size(); ++i)
        eac3_fixture::write(bytes, start + static_cast<int>(i * 8), 8, content[i]);
    eac3_fixture::write(bytes, footer - tail_bits, tail_bits, 0x5);
    eac3_fixture::write(bytes, footer, 14, count);
    eac3_fixture::write(bytes, footer + 14, 1, 1);
    eac3_fixture::update_crc(bytes);
    return start;
}

Eac3DecodeResult mixed_metadata_au() {
    auto first = eac3_fixture::mono_frame(3, true, false);
    auto second = eac3_fixture::mono_frame(3, false, false);
    auto fields = container();
    append(fields, container());
    const auto aux_start = set_aux(second.bytes, fields, 3);
    Bytes au = first.bytes;
    append(au, swap_words(second.bytes));
    Eac3Decoder decoder({}, 21, -256);
    auto result = decoder.decode(au, 9, 4000);
    CHECK(result && result.accepted_bytes == au.size() && result.frames.size() == 2);
    CHECK(result.frames[0].scene->data().info.start_sample == -256);
    CHECK(result.frames[0].metadata_owner_byte_offset == 4000);
    CHECK(result.frames[0].regions.size() == 3);
    CHECK(result.frames[0].regions[2].block_index == 2);
    CHECK(result.frames[0].regions[2].container_starts.empty());
    CHECK(result.frames[0].scene->data().blobs[2].bytes == (Bytes{0x34, 0x62}));
    const auto& second_frame = result.frames[1];
    CHECK(second_frame.metadata_owner_byte_offset == 4000 + first.bytes.size());
    const auto& data = second_frame.scene->data();
    CHECK(data.info.epoch == 21 && data.info.start_sample == 512 && data.info.sample_count == 768);
    CHECK(data.info.sample_rate == 48000 && !data.info.codec_valid.begin && !data.info.codec_valid.end);
    const auto& bed = std::get<DirectSpeakers>(data.elements.at(0).content);
    CHECK(bed.layout.size() == 1 && bed.layout[0].role == SpeakerRole::centre && !bed.layout[0].position);
    CHECK(second_frame.scene->plane(bed.signals[0])->samples.size() == 768);
    CHECK(second_frame.regions.size() == 1 && second_frame.regions[0].block_index == -1);
    CHECK(second_frame.regions[0].kind == Eac3RegionKind::auxiliary);
    const auto& blob = data.blobs.at(0);
    CHECK(blob.access_unit == 9 && blob.source_byte_offset == 4000 + first.bytes.size());
    CHECK(blob.word_swapped && blob.source_bit_offset == static_cast<unsigned>(aux_start));
    CHECK(blob.bit_count == fields.size() * 8 + 3 && blob.bytes.back() == 0xa0);
    CHECK(second_frame.regions[0].container_starts == (std::vector<std::size_t>{0, container().size() * 8}));
    for (unsigned i = 0; i < 2; ++i) {
        const auto metadata = second_frame.container(0, i);
        CHECK(metadata.key_id == 2 && metadata.payloads.size() == 2);
        CHECK(metadata.protection.verification == EmdfProtectionVerification::unverified);
        for (unsigned k = 0; k < 2; ++k) {
            const auto& payload = metadata.payloads[k];
            CHECK(payload.id == (k ? 14 : 11) && payload.config.discard_unknown);
            CHECK(payload.data.start_bit == i * container().size() * 8 + 56 + k * 27);
            auto original = BitReader::from_range({second.bytes, blob.source_bit_offset + payload.data.start_bit, 8});
            auto observed = BitReader::from_range(payload.data);
            std::uint64_t source_value{}, value{};
            CHECK(original && observed && original->read(8, source_value) && observed->read(8, value));
            CHECK(value == source_value && value == 0xa0 + payload.id);
        }
    }
    std::fill(au.begin(), au.end(), 0);
    decoder.reset(22, 90000);
    return result;
}

Bytes tone(bool dependent, unsigned mantissa, unsigned map = 0x4000) {
    auto fixture = eac3_fixture::mono_frame(6, false, false, dependent);
    // AHT spectral bin zero, first of its six signed mantissas.
    eac3_fixture::write(fixture.bytes, fixture.gaq_group_offset + 5, 9, mantissa);
    if (dependent) eac3_fixture::write(fixture.bytes, 52, 16, map);
    eac3_fixture::update_crc(fixture.bytes);
    return fixture.bytes;
}

Bytes with_substream_id(Bytes bytes, unsigned id) {
    eac3_fixture::write(bytes, 18, 3, id);
    eac3_fixture::update_crc(bytes);
    return bytes;
}

using eac3_fixture::ac3_mono;

void source_extension_marker() {
    const auto substream = [](bool dependent, bool marked) {
        auto frame = eac3_fixture::mono_frame(6, false, false, dependent);
        if (!marked) {
            // Preserve addbsil and clear both encoded additional BSI bytes.
            eac3_fixture::write(frame.bytes, frame.addbsil_offset + 6, 16, 0);
            eac3_fixture::update_crc(frame.bytes);
        }
        return frame.bytes;
    };
    Eac3Decoder decoder;
    const auto check_group = [&](Bytes primary, const Bytes& dependent, bool expected) {
        append(primary, dependent);
        const auto result = decoder.decode(primary, 0, 0);
        CHECK(result && result.frames.size() == 1);
        CHECK(result.frames[0].eac3_extension_type_a == expected);
    };
    const auto primary = substream(false, false), marked_primary = substream(false, true);
    const auto dependent = substream(true, false), marked_dependent = substream(true, true);
    check_group(marked_primary, dependent, true);
    check_group(primary, dependent, false);
    check_group(primary, marked_dependent, true);
    check_group(marked_primary, marked_dependent, true);
    decoder.reset(9, 0);
    check_group(primary, dependent, false);

    decoder.reset(10, 0);
    const auto core = eac3_fixture::ac3_mono();
    check_group(core, marked_dependent, true);
    check_group(core, dependent, false);
}

void ac3_presentation() {
    const auto core = ac3_mono();
    const auto donor = tone(false, 112);
    for (auto map : {0x4000u, 0x1000u}) {
        auto dependent = tone(true, 112, map);
        const auto aux_start = set_aux(dependent, container(), 0);
        Eac3Decoder whole, independent, extension;
        for (int group = 0; group < 4; ++group) {
            const bool swap_core = group % 2;
            Bytes mixed = swap_core ? swap_words(core) : core;
            append(mixed, swap_core ? dependent : swap_words(dependent));
            const std::size_t origin = 303 + group * mixed.size();
            const auto result = whole.decode(mixed, group, origin);
            const auto base = independent.decode(core, group, origin);
            const auto source = extension.decode(donor, group, origin);
            CHECK(result && result.frames.size() == 1 && result.accepted_bytes == mixed.size());
            CHECK(base && source && base.frames[0].metadata_owner_byte_offset == origin);
            const auto& out = result.frames[0];
            CHECK(out.source_byte_offset == origin && out.metadata_owner_byte_offset == origin + core.size());
            const auto& data = out.scene->data();
            CHECK(data.info.start_sample == group * 1536 && data.info.sample_count == 1536);
            const auto& bed = std::get<DirectSpeakers>(data.elements.at(0).content);
            const auto& core_pcm = base.frames[0].scene->data().planes.at(0).samples;
            const auto& donor_pcm = source.frames[0].scene->data().planes.at(0).samples;
            CHECK(core_pcm != donor_pcm);
            CHECK(bed.layout.size() == (map == 0x4000 ? 1 : 2));
            CHECK(bed.layout.front().role == SpeakerRole::centre);
            if (map != 0x4000) {
                CHECK(bed.layout.back().role == SpeakerRole::surround_left);
                CHECK(out.scene->plane(bed.signals.front())->samples == core_pcm);
            }
            CHECK(out.scene->plane(bed.signals.back())->samples == donor_pcm);
            CHECK(out.regions.size() == 3);
            const auto& skip = data.blobs[0];
            const auto& aux = data.blobs[1];
            CHECK(out.regions[0].stream_type == Eac3StreamType::ac3_core && out.regions[0].block_index == 2);
            CHECK(skip.format_namespace == "ac3.skipfld" && skip.source_byte_offset == origin);
            CHECK(skip.word_swapped == swap_core && skip.source_bit_offset == 183 && skip.bit_count == 16);
            CHECK(skip.bytes == Bytes({0x12, 0x34}));
            CHECK(out.regions[1].stream_type == Eac3StreamType::ac3_core && out.regions[1].block_index == -1);
            CHECK(aux.format_namespace == "ac3.auxdata" && aux.source_byte_offset == origin);
            CHECK(aux.source_bit_offset == 979 && aux.bit_count == 13 && aux.bytes == Bytes({0xac, 0x98}));
            CHECK(out.regions[2].stream_type == Eac3StreamType::dependent);
            CHECK(data.blobs[2].source_byte_offset == out.metadata_owner_byte_offset);
            CHECK(data.blobs[2].source_bit_offset == static_cast<unsigned>(aux_start));
            CHECK(data.blobs[2].word_swapped != swap_core && out.container(2, 0).payloads.size() == 2);
        }
    }

    Eac3Decoder decoder;
    const auto initial = decoder.decode(core, 0, 0);
    CHECK(initial);
    const auto switched = decoder.decode(donor, 1, core.size());
    CHECK(switched.diagnostic.status == Eac3DecodeStatus::configuration_changed);
    CHECK(switched.accepted_bytes == 0 && switched.frames.empty());
    for (bool leading_crc : {true, false}) {
        auto broken = core;
        if (leading_crc) {
            broken[2] ^= 1;
            // Preserve the whole-frame residue; the leading partition still fails.
            eac3_fixture::update_crc(broken);
        } else {
            broken.back() ^= 1;
        }
        decoder.reset(4, 12000);
        append(broken, tone(true, 112));
        const auto rejected = decoder.decode(broken, 2, 500);
        CHECK(rejected.diagnostic.status == Eac3DecodeStatus::corrupt_audio);
        CHECK(rejected.accepted_bytes == 0 && rejected.frames.empty());
        CHECK(decoder.decode(core, 2, 500).diagnostic.status == Eac3DecodeStatus::reset_required);
        decoder.reset(5, 12000);
        const auto replay = decoder.decode(swap_words(core), 2, 500);
        CHECK(replay && replay.frames[0].scene->data().info.epoch == 5);
        CHECK(replay.frames[0].scene->data().info.start_sample == 12000);
        CHECK(replay.frames[0].scene->data().planes[0].samples == initial.frames[0].scene->data().planes[0].samples);
    }
}

void lifecycle() {
    auto copied = mixed_metadata_au();
    auto again = copied;
    copied = {};
    const auto view = again.frames.at(1).container(0, 1);
    CHECK(view.payloads[1].data.bytes.data() == again.frames[1].scene->data().blobs[0].bytes.data());
    auto bytes = tone(false, 37);
    eac3_fixture::write(bytes, 45, 5, 27);
    eac3_fixture::update_crc(bytes);
    const Eac3DecoderOptions playback{0.5, true, -31, true};
    Eac3Decoder decoder(playback, 5, 100), fresh(playback, 6, -200);
    const auto baseline = fresh.decode(bytes, 1, 0);
    CHECK(baseline);
    const auto first = decoder.decode(bytes, 0, 0);
    CHECK(first && first.frames[0].scene->data().blobs.empty());
    CHECK(first.frames[0].access_unit == 0 && first.frames[0].source_byte_offset == 0);
    const auto second = decoder.decode(bytes, 1, bytes.size());
    CHECK(second && second.frames[0].scene->data().info.start_sample == 1636);
    CHECK(second.frames[0].access_unit == 1 && second.frames[0].source_byte_offset == bytes.size());
    decoder.reset(6, -200);
    const auto replay = decoder.decode(bytes, 1, 0);
    CHECK(replay);
    const auto& data = replay.frames[0].scene->data();
    CHECK(data.info.epoch == 6 && data.info.start_sample == -200);
    CHECK(data.planes[0].samples == baseline.frames[0].scene->data().planes[0].samples);
    CHECK(data.planes[0].samples == first.frames[0].scene->data().planes[0].samples);
    CHECK(std::any_of(data.planes[0].samples.begin(), data.planes[0].samples.end(),
                      [](float sample) { return sample != 0; }));
    Eac3Decoder reference;
    const auto unscaled = reference.decode(bytes, 1, 0);
    CHECK(unscaled && data.planes[0].samples != unscaled.frames[0].scene->data().planes[0].samples);

    auto changed = bytes;
    eac3_fixture::write(changed, 32, 2, 1); // 44.1 kHz.
    eac3_fixture::update_crc(changed);
    auto boundary = decoder.decode(changed, 2, 900);
    CHECK(boundary.diagnostic.status == Eac3DecodeStatus::configuration_changed);
    CHECK(boundary.accepted_bytes == 0 && boundary.frames.empty());
    decoder.reset(7, 0);
    const auto new_epoch = decoder.decode(changed, 2, 900);
    CHECK(new_epoch && new_epoch.frames[0].scene->data().info.sample_rate == 44100);
}

void failures() {
    const auto first = eac3_fixture::mono_frame(3, true, false).bytes;
    auto second = first;
    second.back() ^= 1;
    Eac3Decoder decoder;
    const auto reject = [&](const Bytes& last, Eac3DecodeStatus status) {
        Bytes au = first;
        append(au, last);
        decoder.reset(1, 0);
        const auto bad = decoder.decode(au, 7, 140);
        CHECK(bad.diagnostic.status == status && bad.accepted_bytes == 0 && bad.frames.empty());
        CHECK(bad.diagnostic.source_byte_offset == 140 + first.size());
        CHECK(decoder.decode(au, 8, 0).diagnostic.status == Eac3DecodeStatus::reset_required);
        return bad.diagnostic;
    };
    CHECK(reject(second, Eac3DecodeStatus::corrupt_audio).detail != 0);
    second = first;
    const int aux = set_aux(second, {0x58, 0x38, 0, 90}, 0);
    auto err = reject(second, Eac3DecodeStatus::corrupt_emdf);
    CHECK(err.detail == static_cast<int>(EmdfError::truncated_container) && err.source_bit_offset == aux + 32);
    set_aux(second, {0x58, 0x38, 0, 1, 0x40}, 0);
    err = reject(second, Eac3DecodeStatus::unsupported_emdf_version);
    CHECK(err.detail == static_cast<int>(EmdfError::unsupported_version));
    decoder.reset(2, 0);
    second = first;
    set_aux(second, {0x10, 0x58, 0x38, 0, 90}, 0);
    Bytes au = first;
    append(au, second);
    const auto ordinary = decoder.decode(au, 7, 0);
    CHECK(ordinary && ordinary.frames[1].regions.back().container_starts.empty());

}

void dependent_channels() {
    const auto primary = tone(false, 36);
    const auto independent_equivalent = tone(false, 112);
    Eac3Decoder a, b;
    const auto first = a.decode(primary, 0, 0);
    const auto other = b.decode(independent_equivalent, 0, 0);
    CHECK(first && other);
    const auto& original = first.frames[0].scene->data().planes.at(0).samples;
    const auto& replacement = other.frames[0].scene->data().planes.at(0).samples;
    CHECK(original != replacement);
    struct Mapping {
        unsigned map;
        SpeakerRole role;
    };
    constexpr Mapping mappings[]{{0x4000, SpeakerRole::centre}, {0x1000, SpeakerRole::surround_left},
                                 {0x0100, SpeakerRole::back_centre}, {0x0002, SpeakerRole::lfe2}};
    for (const auto [map, role] : mappings) {
        auto dep = tone(true, 112, map);
        const int pos = set_aux(dep, container(), 5);
        auto au = primary;
        append(au, swap_words(dep));
        Eac3Decoder decoder;
        const auto decoded = decoder.decode(au, 33, 6000);
        CHECK(decoded && decoded.frames.size() == 1);
        const auto& output = decoded.frames[0];
        const auto& data = output.scene->data();
        CHECK(data.planes.size() == (map == 0x4000 ? 1 : 2));
        const auto& bed = std::get<DirectSpeakers>(data.elements.at(0).content);
        CHECK(bed.layout[0].role == SpeakerRole::centre);
        if (map != 0x4000) {
            CHECK(bed.layout[1].role == role && !bed.layout[1].position);
            CHECK(data.planes[0].samples == original);
        }
        CHECK(data.planes.back().samples == replacement);
        CHECK(output.regions[0].stream_type == Eac3StreamType::dependent);
        CHECK(data.blobs[0].source_bit_offset == static_cast<unsigned>(pos) && data.blobs[0].word_swapped);
        CHECK(data.blobs[0].source_byte_offset == 6000 + primary.size());
    }
    Eac3Decoder stream;
    CHECK(stream.decode(primary, 0, 0));
    auto same_layout = primary;
    append(same_layout, tone(true, 112, 0x4000));
    CHECK(stream.decode(same_layout, 1, 10000).diagnostic.status == Eac3DecodeStatus::configuration_changed);
    stream.reset(1, 1536);
    CHECK(stream.decode(same_layout, 1, 10000));
    auto expanded = primary;
    append(expanded, tone(true, 112, 0x1000));
    const auto boundary = stream.decode(expanded, 2, 20000);
    CHECK(boundary.diagnostic.status == Eac3DecodeStatus::configuration_changed);
    CHECK(boundary.frames.empty() && boundary.accepted_bytes == 0);
    stream.reset(2, 3072);
    CHECK(stream.decode(expanded, 2, 20000));

}

Bytes six_groups(const Bytes& primary, const Bytes& dependent = {}) {
    Bytes au;
    for (int group = 0; group < 6; ++group) {
        append(au, primary);
        append(au, dependent);
    }
    return au;
}

void noise_lifecycle() {
    const auto frame = eac3_fixture::mono_frame(1, false, false).bytes;
    const auto au = six_groups(frame);
    auto bad = au;
    bad.back() ^= 1;
    for (bool seeded : {false, true}) {
        Eac3Decoder decoder({.cons_noisegen = seeded});
        const auto initial = decoder.decode(au, 0, 0);
        CHECK(initial && initial.frames.size() == 6);
        const auto pcm = [](const Eac3DecodeResult& result, std::size_t group) -> const auto& {
            return result.frames.at(group).scene->data().planes.at(0).samples;
        };
        CHECK(std::any_of(pcm(initial, 0).begin(), pcm(initial, 0).end(), [](float v) { return v != 0; }));
        // From the second group onward both halves of each overlap are populated.
        for (std::size_t i = 2; i < initial.frames.size(); ++i)
            CHECK((pcm(initial, i) == pcm(initial, 1)) == seeded);
        const auto overflow = decoder.decode(au, 1, std::numeric_limits<std::uint64_t>::max());
        CHECK(overflow.diagnostic.status == Eac3DecodeStatus::invalid_origin);
        CHECK(overflow.frames.empty() && !overflow.accepted_bytes);
        decoder.set_epoch(7);
        const auto next = decoder.decode(au, 1, au.size());
        CHECK(next && next.frames[0].scene->data().info.epoch == 7);
        CHECK(next.frames[0].scene->data().info.start_sample == 1536);
        CHECK((pcm(next, 0) == pcm(initial, 1)) == seeded);
        const auto rejected = decoder.decode(bad, 2, 2 * au.size());
        CHECK(rejected.diagnostic.status == Eac3DecodeStatus::corrupt_audio);
        CHECK(rejected.diagnostic.source_byte_offset == 3 * au.size() - frame.size());
        CHECK(rejected.frames.empty() && rejected.accepted_bytes == 0);
        CHECK(decoder.decode(au, 3, 0).diagnostic.status == Eac3DecodeStatus::reset_required);
        decoder.reset(8, 300);
        const auto replay = decoder.decode(swap_words(au), 3, 0);
        CHECK(replay && replay.frames.size() == 6 && replay.frames[0].scene->data().info.start_sample == 300);
        for (std::size_t i = 0; i < initial.frames.size(); ++i)
            CHECK(pcm(replay, i) == pcm(initial, i));
    }
}

void independent_programmes() {
    std::array<Bytes, 8> sources, encoded;
    std::array<std::size_t, 8> offsets{};
    std::size_t group_size = 0;
    for (unsigned id = 0; id < sources.size(); ++id) {
        sources[id] = eac3_fixture::channel_frame(id == 3 ? 2 : 1, false, 1024 + 3072 * id);
        set_aux(sources[id], container(id), 0);
        encoded[id] = with_substream_id(sources[id], id);
        offsets[id] = group_size;
        group_size += sources[id].size();
    }
    Bytes multiplexed;
    for (unsigned group = 0; group < 6; ++group)
        for (unsigned id = 0; id < encoded.size(); ++id)
            append(multiplexed, (group + id) % 2 ? swap_words(encoded[id]) : encoded[id]);

    constexpr std::uint64_t origin = 3000;
    Eac3Decoder default_decoder;
    const auto first = default_decoder.decode(multiplexed, 17, origin);
    CHECK(first && first.accepted_bytes == multiplexed.size() && first.frames.size() == 6);
    for (const unsigned id : {0u, 1u, 7u}) {
        Eac3Decoder decoder({.independent_substream_id = id}, 9, -256), standalone;
        const auto actual = decoder.decode(multiplexed, 17, origin);
        const auto expected = standalone.decode(six_groups(sources[id]), 0, 0);
        CHECK(actual && actual.accepted_bytes == multiplexed.size() && actual.frames.size() == 6);
        CHECK(expected && expected.frames.size() == actual.frames.size());
        for (unsigned i = 0; i < actual.frames.size(); ++i) {
            const auto& frame = actual.frames[i];
            const auto& data = frame.scene->data();
            const auto group_start = origin + i * group_size;
            CHECK(frame.access_unit == 17 && frame.time_group_byte_offset == group_start);
            CHECK(frame.source_byte_offset == group_start + offsets[id]);
            CHECK(frame.metadata_owner_byte_offset == frame.source_byte_offset);
            CHECK(data.info.epoch == 9 && data.info.start_sample == 256 * (static_cast<int>(i) - 1));
            CHECK(data.info.sample_count == 256 && data.planes.size() == 1);
            CHECK(data.planes[0].samples == expected.frames[i].scene->data().planes[0].samples);
            CHECK((data.planes[0].samples == first.frames[i].scene->data().planes[0].samples) == (id == 0));
            CHECK(frame.regions.size() == 1 && data.blobs.size() == 1);
            CHECK(frame.regions[0].substream_id == id && frame.container(0, 0).key_id == id);
            CHECK(data.blobs[0].source_byte_offset == frame.source_byte_offset);
            CHECK(data.blobs[0].word_swapped == ((i + id) % 2 != 0));
        }
    }
}

void converted_programme() {
    using eac3_fixture::Ac3Source;
    using eac3_fixture::channel_frame;
    const std::array<std::optional<uint8_t>, 5> later{};
    const auto stereo = channel_frame(2, false, 4096, false, {}, {}, {.later_dynrng = later});
    Eac3Decoder selected({.independent_substream_id = 1}), reference;
    // The same stereo spectrum first in one six-block syncframe, then
    // split 1 + 2 + 3. Programme zero carries a distinct mono signal.
    for (const auto& blocks : {std::vector<unsigned>{6}, {1, 2, 3}}) {
        Bytes au;
        std::vector<std::size_t> offsets;
        for (unsigned i = 0; i < blocks.size(); ++i) {
            const auto updates = std::span(later).first(blocks[i] - 1);
            append(au, channel_frame(1, false, 1024, false, {}, {}, {.later_dynrng = updates}));
            offsets.push_back(au.size());
            auto converted = channel_frame(2, false, 4096, false, {}, {},
                {.later_dynrng = updates, .substream_id = 1, .ac3_source = i ? Ac3Source{} : Ac3Source{36}});
            set_aux(converted, container(1), 0);
            append(au, swap_words(converted));
        }
        const auto actual = selected.decode(au, blocks.size(), 500);
        const auto expected = reference.decode(stereo, blocks.size(), 0);
        CHECK(actual && actual.frames.size() == blocks.size() && actual.accepted_bytes == au.size());
        CHECK(expected && expected.frames.size() == 1);
        const auto& control = expected.frames.front().scene->data();
        std::size_t sample = 0;
        for (unsigned i = 0; i < blocks.size(); ++i) {
            const auto& frame = actual.frames[i];
            const auto& data = frame.scene->data();
            CHECK(frame.source_byte_offset == 500 + offsets[i]);
            CHECK(frame.metadata_owner_byte_offset == frame.source_byte_offset);
            CHECK(frame.regions.size() == 1 && frame.regions.front().stream_type == Eac3StreamType::converted_from_ac3);
            CHECK(frame.regions.front().substream_id == 1 && frame.container(0, 0).key_id == 1);
            CHECK(data.info.start_sample == control.info.start_sample + static_cast<std::int64_t>(sample));
            CHECK(data.planes.size() == 2 && data.info.sample_count == 256 * blocks[i]);
            for (unsigned ch = 0; ch < 2; ++ch) {
                const auto pcm = std::span(control.planes.at(ch).samples).subspan(sample, data.info.sample_count);
                CHECK(std::ranges::equal(data.planes[ch].samples, pcm));
            }
            sample += data.info.sample_count;
        }
        au.back() ^= 1;
        CHECK(Eac3Decoder{}.decode(au, 0, 0)); // Unselected CRC is opaque.
        Eac3Decoder check_crc({.independent_substream_id = 1});
        const auto bad = check_crc.decode(au, 0, 500);
        CHECK(bad.diagnostic.status == Eac3DecodeStatus::corrupt_audio && !bad.accepted_bytes && bad.frames.empty());
        CHECK(bad.diagnostic.source_byte_offset == 500 + offsets.back());
    }
}

void dependent_programme_selection() {
    using eac3_fixture::channel_frame;
    using Gain = eac3_fixture::ProgrammeGain;
    const auto first = channel_frame(1, false, 1024);
    const auto changed_first = channel_frame(2, true, 1536);
    const auto first_dep = channel_frame(1, false, 2048, true, 0x8000);
    const auto extra_dep = with_substream_id(first_dep, 1);
    for (const bool heavy : {false, true}) {
        const Eac3DecoderOptions opts{.drc_scale = 1, .heavy_compr = heavy, .target_level = -31};
        auto selected_opts = opts;
        selected_opts.independent_substream_id = 1;
        Eac3Decoder selected(selected_opts), standalone(opts), fresh(opts);
        for (unsigned au = 0; au < 3; ++au) {
            const auto primary = channel_frame(2, false, au == 1 ? 0 : 4096);
            auto dependent = channel_frame(1, false, au == 1 ? 0 : 5120, true, 0x2000,
                                           {Gain{25, 0x20, 0xe0}, Gain{}});
            const auto fields = container(7);
            set_aux(dependent, fields, 0);
            const auto selected_primary = with_substream_id(primary, 1);
            const auto isolated = six_groups(primary, dependent);
            Bytes prefix = au == 0 ? first : changed_first;
            append(prefix, first_dep);
            if (au != 0) append(prefix, extra_dep);
            Bytes multiplexed;
            const auto group_size = prefix.size() + primary.size() + dependent.size();
            for (int group = 0; group < 6; ++group) {
                append(multiplexed, prefix);
                append(multiplexed, selected_primary);
                append(multiplexed, swap_words(dependent));
            }
            const auto origin = 300 + au * 50000;
            const auto result = selected.decode(multiplexed, au, origin);
            const auto reference = standalone.decode(isolated, au, 0);
            CHECK(result && reference && result.frames.size() == 6);
            for (unsigned i = 0; i < result.frames.size(); ++i) {
                const auto& out = result.frames[i];
                const auto& data = out.scene->data();
                const auto& expected = reference.frames[i].scene->data();
                const auto& bed = std::get<DirectSpeakers>(data.elements[0].content);
                CHECK(bed.layout.size() == 2);
                CHECK(bed.layout[0].role == SpeakerRole::front_left && bed.layout[1].role == SpeakerRole::front_right);
                CHECK(data.planes[0].samples == expected.planes[0].samples);
                CHECK(data.planes[1].samples == expected.planes[1].samples);
                CHECK(data.info.start_sample == 1536 * au + 256 * i);
                CHECK(out.time_group_byte_offset == origin + i * group_size);
                CHECK(out.source_byte_offset == out.time_group_byte_offset + prefix.size());
                CHECK(out.metadata_owner_byte_offset == out.source_byte_offset + primary.size());
                CHECK(out.regions.size() == 1 && out.regions[0].stream_type == Eac3StreamType::dependent);
                CHECK(out.regions[0].substream_id == 0 && out.container(0, 0).key_id == 7);
                CHECK(data.blobs[0].source_byte_offset == out.metadata_owner_byte_offset && data.blobs[0].word_swapped);
            }
            if (au == 1) {
                const auto cold = fresh.decode(isolated, 0, 0);
                CHECK(cold);
                const auto& overlap = result.frames[0].scene->data().planes;
                const auto& reset = cold.frames[0].scene->data().planes;
                CHECK(overlap[0].samples != reset[0].samples && overlap[1].samples != reset[1].samples);
            }
        }
    }
}

void multiple_dependents() {
    using eac3_fixture::channel_frame;
    using Coding = eac3_fixture::ChannelCoding;
    const auto unrelated = channel_frame(1, false, 1024);
    auto bad_unrelated = channel_frame(1, false, 2048, true, 0x0200, {}, {.substream_id = 1});
    bad_unrelated.back() ^= 1;
    const auto unrelated_d0 = channel_frame(1, false, 2048, true, {}, {}, {.last_dependent = false});
    const std::array<unsigned, 3> acmod{7, 2, 1};
    const std::array<Coding, 3> coding{{{.short_transform_mask = 3}, {.short_transform_mask = 1}, {}}};
    const std::array<SpeakerRole, 8> roles{
        SpeakerRole::front_left, SpeakerRole::front_right, SpeakerRole::centre, SpeakerRole::lfe,
        SpeakerRole::rear_left, SpeakerRole::rear_right, SpeakerRole::surround_left, SpeakerRole::surround_right};
    const auto fields = container(3);

    for (const unsigned selected_id : {0u, 1u, 7u}) {
        Eac3Decoder decoder({.independent_substream_id = selected_id}, 6, -256);
        std::array<Eac3Decoder, 3> references;
        for (unsigned au = 0; au < 2; ++au) {
            // The second AU drops the first coefficient of each source to zero and retains the overlap.
            const std::array<unsigned, 3> mantissas = au == 0 ? std::array{1024u, 4096u, 8192u} : std::array{0u, 0u, 0u};
            auto primary_coding = coding[0];
            primary_coding.substream_id = selected_id;
            auto intermediate_coding = coding[1];
            intermediate_coding.last_dependent = false;
            const auto primary = channel_frame(acmod[0], true, mantissas[0], false, {}, {}, primary_coding);
            auto intermediate = channel_frame(acmod[1], false, mantissas[1], true, 0x0200, {}, intermediate_coding);
            auto terminal = channel_frame(acmod[2], false, mantissas[2], true, {}, {}, {.substream_id = 1});
            const auto intermediate_bit = set_aux(intermediate, container(2), 0);
            const auto terminal_bit = set_aux(terminal, fields, 3);

            Bytes input;
            std::size_t selected_offset = 0;
            for (unsigned group = 0; group < 6; ++group) {
                const auto group_offset = input.size();
                for (unsigned id = 0; id < 8; ++id) {
                    if (id == selected_id) {
                        selected_offset = input.size() - group_offset;
                        append(input, group % 2 ? swap_words(primary) : primary);
                        append(input, intermediate);
                        append(input, group % 2 ? terminal : swap_words(terminal));
                    } else {
                        append(input, with_substream_id(unrelated, id));
                        append(input, unrelated_d0);
                        append(input, bad_unrelated);
                    }
                }
            }
            std::array<Eac3DecodeResult, 3> expected;
            for (std::size_t i = 0; i < references.size(); ++i) {
                expected[i] = references[i].decode(six_groups(channel_frame(acmod[i], i == 0,
                                                          mantissas[i], false, {}, {}, coding[i])), au, 0);
                CHECK(expected[i] && expected[i].frames.size() == 6);
            }
            const std::uint64_t origin = 3000 + au * 100000;
            const auto actual = decoder.decode(input, au, origin);
            CHECK(actual && actual.frames.size() == 6 && actual.accepted_bytes == input.size());
            for (std::size_t i = 0; i < actual.frames.size(); ++i) {
                const auto& frame = actual.frames[i];
                const auto& data = frame.scene->data();
                const auto& bed = std::get<DirectSpeakers>(data.elements[0].content);
                const auto& main = expected[0].frames[i].scene->data().planes;
                const auto& rear = expected[1].frames[i].scene->data().planes;
                const auto& centre = expected[2].frames[i].scene->data().planes;
                const std::array<const SignalPlane*, 8> planes{
                    &main[0], &main[1], &centre[0], &main[3], &rear[0], &rear[1], &main[4], &main[5]};
                CHECK(bed.layout.size() == roles.size() && data.planes.size() == roles.size());
                for (std::size_t ch = 0; ch < roles.size(); ++ch) {
                    CHECK(bed.layout[ch].role == roles[ch]);
                    const auto* plane = frame.scene->plane(bed.signals[ch]);
                    CHECK(plane && plane->samples == planes[ch]->samples);
                    if (i == 0) CHECK(std::any_of(plane->samples.begin(), plane->samples.end(),
                                                  [](float sample) { return sample != 0; }));
                }
                CHECK(frame.access_unit == au && frame.time_group_byte_offset == origin + i * (input.size() / 6));
                CHECK(frame.source_byte_offset == frame.time_group_byte_offset + selected_offset);
                CHECK(frame.metadata_owner_byte_offset == frame.source_byte_offset + primary.size() + intermediate.size());
                CHECK(data.info.epoch == 6 && data.info.sample_count == 256);
                CHECK(data.info.start_sample == -256 + 1536 * static_cast<int>(au) + 256 * static_cast<int>(i));
                CHECK(frame.regions.size() == 2 && data.blobs.size() == 2);
                CHECK(frame.regions[0].substream_id == 0 && frame.container(0, 0).key_id == 2);
                CHECK(data.blobs[0].source_byte_offset == frame.source_byte_offset + primary.size());
                CHECK(data.blobs[0].source_bit_offset == static_cast<unsigned>(intermediate_bit));
                CHECK(frame.regions[1].substream_id == 1 && frame.container(1, 0).key_id == 3);
                const auto& blob = data.blobs[1];
                CHECK(blob.source_byte_offset == frame.metadata_owner_byte_offset && blob.word_swapped == (i % 2 == 0));
                CHECK(blob.source_bit_offset == static_cast<unsigned>(terminal_bit) && blob.bit_count == fields.size() * 8 + 3);
                CHECK(std::equal(fields.begin(), fields.end(), blob.bytes.begin()) && blob.bytes.back() == 0xa0);
            }
        }
    }
}

void programme_selection_failures() {
    using eac3_fixture::channel_frame;
    using Status = Eac3DecodeStatus;
    const auto first = channel_frame(1, false, 1024);
    const auto next = with_substream_id(channel_frame(1, false, 4096), 1);
    auto bad_first = first;
    bad_first.back() ^= 1;
    auto bad_next = next;
    bad_next.back() ^= 1;
    constexpr std::uint64_t origin = 877;
    Eac3Decoder decoder({.independent_substream_id = 1});
    const auto reject = [&](const Bytes& au, Status status, std::uint64_t offset) {
        const auto result = decoder.decode(au, 5, origin);
        CHECK(result.diagnostic.status == status && result.frames.empty() && result.accepted_bytes == 0);
        CHECK(result.diagnostic.source_byte_offset == origin + offset);
        CHECK(decoder.decode(au, 6, origin).diagnostic.status == Status::reset_required);
        decoder.reset(7, 0);
        return result.diagnostic.detail;
    };
    CHECK(reject(ac3_mono(), Status::unsupported_substream, 0) ==
          static_cast<int>(Eac3SubstreamIssue::presentation_not_found));
    CHECK(reject(six_groups(first), Status::unsupported_substream, 0) ==
          static_cast<int>(Eac3SubstreamIssue::presentation_not_found));
    auto independent = six_groups(bad_first, next);
    const auto intact = decoder.decode(independent, 0, origin);
    CHECK(intact && intact.frames.size() == 6 && intact.accepted_bytes == independent.size());
    std::copy(bad_next.begin(), bad_next.end(), independent.end() - bad_next.size());
    CHECK(reject(independent, Status::corrupt_audio, independent.size() - next.size()) != 0);

    independent[0] = 0;
    CHECK(reject(independent, Status::invalid_access_unit, 0) == static_cast<int>(Eac3Error::invalid_syncword));

    const auto dep = channel_frame(1, false, 1024, true, {}, {}, {.last_dependent = false});
    Bytes group = first;
    append(group, bad_next);
    append(group, dep);
    const auto extra = group.size();
    append(group, channel_frame(1, false, 1024, true, 0x4000, {}, {.substream_id = 1}));
    CHECK(reject(six_groups(group), Status::unsupported_substream, extra) ==
          static_cast<int>(Eac3SubstreamIssue::conflicting_dependent_channels));

    group = first;
    append(group, next);
    append(group, channel_frame(0, false, 4096, true, 0xa000));
    auto malformed = six_groups(group);
    const auto unnamed = channel_frame(0, false, 4096, true);
    malformed.resize(5 * group.size());
    append(malformed, first);
    append(malformed, next);
    append(malformed, unnamed);
    std::copy(bad_next.begin(), bad_next.end(), malformed.begin() + first.size());
    CHECK(reject(malformed, Status::unsupported_substream, malformed.size() - unnamed.size()) ==
          static_cast<int>(Eac3SubstreamIssue::dual_mono_dependent_without_channel_map));
}

void multiple_dependent_boundaries() {
    using eac3_fixture::channel_frame;
    using Status = Eac3DecodeStatus;
    using Stage = Eac3DecodeStage;
    const auto primary = channel_frame(2, false, 4096);
    const auto d0 = [](std::uint16_t map) {
        return channel_frame(1, false, 8192, true, map, {}, {.last_dependent = false});
    };
    const auto d1 = [](std::uint16_t map) {
        return channel_frame(1, false, 2048, true, map, {}, {.substream_id = 1});
    };
    const auto group = [](Bytes first, const Bytes& intermediate, const Bytes& terminal) {
        append(first, intermediate);
        append(first, terminal);
        return first;
    };
    const auto original = group(primary, d0(0x8000), d1(0x2000));
    const auto switched = group(primary, d0(0x2000), d1(0x8000));
    const auto terminal_offset = primary.size() + d0(0x8000).size();
    const auto au = six_groups(original);
    constexpr std::uint64_t origin = 8200;
    Eac3Decoder decoder;
    const auto reject = [&](const Bytes& input, Status status, Stage stage, std::size_t offset) {
        const auto boundary = decoder.decode(input, 1, origin);
        CHECK(boundary.diagnostic.status == status && boundary.diagnostic.stage == stage);
        CHECK(boundary.diagnostic.source_byte_offset == origin + offset);
        CHECK(boundary.accepted_bytes == 0 && boundary.frames.empty());
        CHECK(decoder.decode(au, 2, origin).diagnostic.status == Status::reset_required);
        decoder.reset(3, 1536);
        return boundary.diagnostic;
    };
    const auto prefix = [&] {
        return Bytes(au.begin(), au.begin() + 5 * original.size());
    };
    const auto late = [&](const Bytes& terminal) {
        auto result = prefix();
        append(result, group(primary, d0(0x8000), terminal));
        return result;
    };

    // Moving both source histories leaves the same final stereo identities.
    CHECK(decoder.decode(au, 0, 0));
    reject(six_groups(switched), Status::configuration_changed, Stage::input, 0);
    auto changing = prefix();
    append(changing, switched);
    CHECK(reject(changing, Status::invalid_access_unit, Stage::input, 5 * original.size()).detail ==
          static_cast<int>(Eac3Error::inconsistent_substream_configuration));

    const auto missing = late({});
    CHECK(reject(missing, Status::invalid_access_unit, Stage::input, missing.size()).detail ==
          static_cast<int>(Eac3Error::inconsistent_substream_configuration));
    const auto late_source = 5 * original.size() + terminal_offset;
    CHECK(reject(late(with_substream_id(d1(0x2000), 2)), Status::invalid_access_unit, Stage::input,
                 late_source).detail == static_cast<int>(Eac3Error::invalid_substream_order));
    CHECK(reject(late(d1(0x0200)), Status::corrupt_audio, Stage::bitstream_header, late_source).detail != 0);

    const auto dual_primary = channel_frame(0, false, 4096);
    CHECK(reject(six_groups(group(dual_primary, d0(0x8000), d1(0x2000))), Status::unsupported_substream,
                 Stage::input, 0).detail == static_cast<int>(Eac3SubstreamIssue::dual_mono_with_multiple_dependents));
    const auto dual_terminal = channel_frame(0, false, 2048, true, 0x6000, {}, {.substream_id = 1});
    CHECK(reject(six_groups(group(primary, d0(0x8000), dual_terminal)), Status::unsupported_substream,
                 Stage::input, terminal_offset).detail == static_cast<int>(Eac3SubstreamIssue::dual_mono_with_multiple_dependents));

    auto broken = d1(0x2000);
    broken.back() ^= 1;
    // The codec reports a group error when the last dependent's CRC fails.
    reject(late(broken), Status::corrupt_audio, Stage::send, 5 * original.size());
    auto bad_metadata = d1(0x2000);
    const int aux_bit = set_aux(bad_metadata, {0x58, 0x38, 0, 90}, 0);
    const auto failure = reject(late(bad_metadata), Status::corrupt_emdf, Stage::metadata, late_source);
    CHECK(failure.detail == static_cast<int>(EmdfError::truncated_container) && failure.source_bit_offset == aux_bit + 32);

    Eac3Decoder fresh;
    const auto actual = decoder.decode(six_groups(switched), 3, origin);
    const auto expected = fresh.decode(six_groups(switched), 0, 0);
    CHECK(actual && expected && actual.frames.size() == expected.frames.size());
    for (std::size_t i = 0; i < actual.frames.size(); ++i) {
        const auto& data = actual.frames[i].scene->data();
        CHECK(data.info.epoch == 3 && data.info.start_sample == 1536 + 256 * static_cast<int>(i));
        CHECK(data.planes[0].samples == expected.frames[i].scene->data().planes[0].samples);
        CHECK(data.planes[1].samples == expected.frames[i].scene->data().planes[1].samples);
    }
}

void maximum_dependent_group() {
    using eac3_fixture::channel_frame;
    // The primary has six positions. D0..D5 add ten and D6..D7 replace two.
    const std::array<std::uint16_t, 8> maps{0x0200, 0x0100, 0x0080, 0x0040, 0x0010, 0x0004, 0x8000, 0x4000};
    const std::array<unsigned, 8> modes{2, 1, 1, 2, 2, 2, 1, 1};
    auto primary = channel_frame(7, true, 1152);
    Bytes compact = primary, padded;
    const auto pad = [](Bytes frame) {
        frame.resize(4096);
        eac3_fixture::write(frame, 21, 11, frame.size() / 2 - 1);
        eac3_fixture::update_crc(frame);
        return frame;
    };
    append(padded, pad(primary));
    std::size_t terminal_offset = 0;
    for (unsigned id = 0; id < maps.size(); ++id) {
        const bool terminal = id == maps.size() - 1;
        const auto frame = channel_frame(modes[id], false, 2048 + 1024 * id, true, maps[id], {},
                                         {.substream_id = id, .last_dependent = terminal});
        if (terminal) terminal_offset = compact.size();
        append(compact, frame);
        append(padded, pad(frame));
    }
    CHECK(padded.size() == 9 * 4096);
    Eac3Decoder limited, full;
    const auto reference = limited.decode(six_groups(compact), 0, 0);
    const auto result = full.decode(six_groups(padded), 0, 0);
    CHECK(reference && result && result.frames.size() == 6);
    for (std::size_t frame = 0; frame < result.frames.size(); ++frame) {
        const auto& data = result.frames[frame].scene->data();
        const auto& expected = reference.frames[frame].scene->data();
        CHECK(result.frames[frame].metadata_owner_byte_offset == frame * padded.size() + 8 * 4096);
        CHECK(data.planes.size() == 16 && expected.planes.size() == 16);
        for (std::size_t plane = 0; plane < data.planes.size(); ++plane) {
            CHECK(data.planes[plane].id == expected.planes[plane].id);
            CHECK(data.planes[plane].samples == expected.planes[plane].samples);
        }
    }
    compact.resize(terminal_offset);
    append(compact, channel_frame(2, false, 8192, true, 0x4008, {}, {.substream_id = 7}));
    const auto invalid = limited.decode(six_groups(compact), 1, 400);
    CHECK(invalid.diagnostic.status == Eac3DecodeStatus::unsupported_substream);
    CHECK(invalid.diagnostic.stage == Eac3DecodeStage::input);
    CHECK(invalid.diagnostic.detail == static_cast<int>(Eac3SubstreamIssue::channel_union_exceeds_limit));
    CHECK(invalid.diagnostic.source_byte_offset == 400 + terminal_offset && invalid.frames.empty() && invalid.accepted_bytes == 0);
}

void ac3_with_multiple_dependents() {
    const auto core = ac3_mono();
    const auto intermediate = tone(true, 96, 0x1000);
    auto terminal = eac3_fixture::mono_frame(6, false, false, true);
    eac3_fixture::write(terminal.bytes, terminal.gaq_group_offset + 5, 9, 128);
    eac3_fixture::write(terminal.bytes, 18, 3, 1);
    eac3_fixture::write(terminal.bytes, 52, 16, 0x0100);
    // Insert the last dependent's neutral compr immediately after compre.
    constexpr int compre = 50;
    for (int bit = terminal.audio_end; bit-- > compre + 1;)
        eac3_fixture::write(terminal.bytes, bit + 8, 1, (terminal.bytes[bit / 8] >> (7 - bit % 8)) & 1);
    eac3_fixture::write(terminal.bytes, compre, 9, 0x100);
    const auto aux_bit = set_aux(terminal.bytes, container(4), 0);
    Eac3Decoder whole, base, first_extension, last_extension;
    for (unsigned au = 0; au < 2; ++au) {
        Bytes group = swap_words(core);
        append(group, intermediate);
        append(group, swap_words(terminal.bytes));
        const auto out = whole.decode(group, au, 8800);
        const auto ref_core = base.decode(core, au, 0);
        const auto ref_intermediate = first_extension.decode(tone(false, 96), au, 0);
        const auto ref_terminal = last_extension.decode(tone(false, 128), au, 0);
        CHECK(out && ref_core && ref_intermediate && ref_terminal && out.frames.size() == 1);
        const auto& frame = out.frames.front();
        const auto& data = frame.scene->data();
        const auto& bed = std::get<DirectSpeakers>(data.elements.front().content);
        CHECK(bed.layout.size() == 3 && data.info.sample_count == 1536 && data.info.start_sample == au * 1536);
        CHECK(bed.layout[0].role == SpeakerRole::centre);
        CHECK(bed.layout[1].role == SpeakerRole::back_centre);
        CHECK(bed.layout[2].role == SpeakerRole::surround_left);
        CHECK(frame.scene->plane(bed.signals[0])->samples == ref_core.frames[0].scene->data().planes[0].samples);
        CHECK(frame.scene->plane(bed.signals[1])->samples == ref_terminal.frames[0].scene->data().planes[0].samples);
        CHECK(frame.scene->plane(bed.signals[2])->samples == ref_intermediate.frames[0].scene->data().planes[0].samples);
        CHECK(frame.metadata_owner_byte_offset == 8800 + core.size() + intermediate.size());
        CHECK(frame.regions.size() == 3 && frame.regions[0].stream_type == Eac3StreamType::ac3_core);
        CHECK(frame.regions[2].substream_id == 1 && frame.container(2, 0).key_id == 4);
        CHECK(data.blobs[2].source_bit_offset == static_cast<unsigned>(aux_bit));
    }
}

void history_boundaries() {
    using eac3_fixture::channel_frame;
    const auto silent = channel_frame(1, false, 0);
    const auto loud_fc = channel_frame(1, false, 8192, true, 0x4000);
    const auto silent_fc = channel_frame(1, false, 0, true, 0x4000);
    const auto primary_au = six_groups(silent);
    const auto resumed_au = six_groups(silent, silent_fc);
    Eac3Decoder fresh;
    const auto expected = fresh.decode(resumed_au, 2, 0);
    CHECK(expected);
    for (const auto& previous : {loud_fc, silent_fc}) {
        Eac3Decoder stream;
        const auto prior = stream.decode(six_groups(silent, previous), 0, 0);
        CHECK(prior);
        auto change = stream.decode(primary_au, 1, 5000);
        CHECK(change.diagnostic.status == Eac3DecodeStatus::configuration_changed);
        CHECK(change.accepted_bytes == 0 && change.frames.empty());
        stream.reset(1, 1536);
        CHECK(stream.decode(primary_au, 1, 5000));
        change = stream.decode(resumed_au, 2, 8000);
        CHECK(change.diagnostic.status == Eac3DecodeStatus::configuration_changed);
        stream.reset(2, 3072);
        const auto resumed = stream.decode(resumed_au, 2, 8000);
        CHECK(resumed && resumed.frames.size() == expected.frames.size());
        for (std::size_t i = 0; i < resumed.frames.size(); ++i) {
            const auto& data = resumed.frames[i].scene->data();
            CHECK(data.info.epoch == 2 && data.info.start_sample == 3072 + 256 * static_cast<std::int64_t>(i));
            CHECK(data.planes[0].samples == expected.frames[i].scene->data().planes[0].samples);
        }
    }

    // The primary keeps both sides present in the union while the dependent
    // history slot is reassigned from one side to the other.
    const auto stereo = channel_frame(2, false, 4096);
    Eac3Decoder sides;
    CHECK(sides.decode(six_groups(stereo, channel_frame(1, false, 1024, true, 0x8000)), 0, 0));
    const auto right = sides.decode(six_groups(stereo, channel_frame(1, false, 1024, true, 0x2000)), 1, 9000);
    CHECK(right.diagnostic.status == Eac3DecodeStatus::configuration_changed);

    const auto implicit_fc = channel_frame(1, false, 0, true);
    auto changed_gain = silent;
    eac3_fixture::write(changed_gain, 45, 5, 25);
    eac3_fixture::update_crc(changed_gain);
    Eac3Decoder stable, same_coding;
    const auto warm = six_groups(silent, loud_fc);
    CHECK(stable.decode(warm, 0, 0) && same_coding.decode(warm, 0, 0));
    const auto continued = stable.decode(six_groups(swap_words(changed_gain), implicit_fc), 1, 10000);
    const auto unchanged = same_coding.decode(resumed_au, 1, 10000);
    CHECK(continued && unchanged && continued.frames[0].scene->data().info.start_sample == 1536);
    const auto& overlap = continued.frames[0].scene->data().planes[0].samples;
    CHECK(overlap == unchanged.frames[0].scene->data().planes[0].samples);
    CHECK(std::any_of(overlap.begin(), overlap.end(), [](float sample) { return sample != 0; }));

    // Equal source names in a different coded mode require fresh codec slots.
    Eac3Decoder coded;
    CHECK(coded.decode(six_groups(silent, channel_frame(2, false, 8192, true, 0xa000)), 0, 0));
    const auto other_order = six_groups(silent, channel_frame(0, false, 8192, true, 0xa000));
    CHECK(coded.decode(other_order, 1, 0).diagnostic.status == Eac3DecodeStatus::configuration_changed);
    coded.reset(3, 1536);
    CHECK(coded.decode(other_order, 1, 0));
}

void intra_au_and_bsi_errors() {
    using eac3_fixture::channel_frame;
    const auto primary = channel_frame(1, false, 4096);
    const auto add_left = channel_frame(1, false, 8192, true, 0x8000);
    const auto replace_centre = channel_frame(1, false, 8192, true, 0x4000);
    Bytes changing;
    for (int group = 0; group < 6; ++group) {
        append(changing, primary);
        append(changing, group == 0 ? replace_centre : add_left);
    }
    Eac3Decoder decoder;
    CHECK(decoder.decode(six_groups(primary), 0, 0));
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto bad = decoder.decode(changing, 1, 1000);
        CHECK(bad.diagnostic.status == Eac3DecodeStatus::invalid_access_unit);
        CHECK(bad.diagnostic.detail == static_cast<int>(Eac3Error::inconsistent_substream_configuration));
        CHECK(bad.frames.empty() && bad.accepted_bytes == 0);
        CHECK(bad.diagnostic.source_byte_offset == 1000 + primary.size() + replace_centre.size());
        decoder.reset(2, 1536);
    }
    const auto bad_map = channel_frame(1, false, 8192, true, 0x0200);
    const auto invalid = decoder.decode(six_groups(primary, bad_map), 0, 200);
    CHECK(invalid.diagnostic.status == Eac3DecodeStatus::corrupt_audio);
    CHECK(invalid.diagnostic.stage == Eac3DecodeStage::bitstream_header);
    // The pinned parser's AC3_PARSE_ERROR_CHANNEL_MAP is preserved across the shim.
    CHECK(invalid.diagnostic.detail == -0x7030c0a && invalid.diagnostic.source_byte_offset == 200 + primary.size());
    CHECK(invalid.frames.empty() && invalid.accepted_bytes == 0);
}

void dual_mono_programmes() {
    using eac3_fixture::channel_frame;
    using Programme = Eac3DualMonoProgramme;
    const auto dual = six_groups(channel_frame(0, false, 8192));
    Eac3Decoder first, second({.dual_mono_programme = Programme::second});
    const auto a = first.decode(dual, 0, 0);
    const auto b = second.decode(dual, 0, 0);
    Eac3Decoder ref_a, ref_b;
    const auto mono_a = ref_a.decode(six_groups(channel_frame(1, false, 8192)), 0, 0);
    const auto mono_b = ref_b.decode(six_groups(channel_frame(1, false, 8704)), 0, 0);
    CHECK(a && b && mono_a && mono_b);
    for (std::size_t i = 0; i < a.frames.size(); ++i) {
        CHECK(a.frames[i].selected_dual_mono_programme == Programme::first);
        CHECK(b.frames[i].selected_dual_mono_programme == Programme::second);
        const auto& first_data = a.frames[i].scene->data();
        const auto& second_data = b.frames[i].scene->data();
        const auto& bed = std::get<DirectSpeakers>(first_data.elements.at(0).content);
        CHECK(bed.layout.size() == 1 && bed.layout[0].role == SpeakerRole::centre);
        CHECK(first_data.planes.size() == 1 && second_data.planes.size() == 1);
        CHECK(first_data.planes[0].samples == mono_a.frames[i].scene->data().planes[0].samples);
        CHECK(second_data.planes[0].samples == mono_b.frames[i].scene->data().planes[0].samples);
        CHECK(first_data.planes[0].samples != second_data.planes[0].samples);
    }

    const auto stereo = six_groups(channel_frame(2, false, 8192));
    CHECK(first.decode(stereo, 1, 0).diagnostic.status == Eac3DecodeStatus::configuration_changed);
    first.reset(1, 1536);
    const auto channels = first.decode(stereo, 1, 0);
    CHECK(channels && !channels.frames[0].selected_dual_mono_programme);
    const auto& lr = std::get<DirectSpeakers>(channels.frames[0].scene->data().elements[0].content);
    CHECK(lr.layout.size() == 2 && lr.layout[0].role == SpeakerRole::front_left && lr.layout[1].role == SpeakerRole::front_right);
    for (std::size_t i = 0; i < channels.frames.size(); ++i) {
        const auto& planes = channels.frames[i].scene->data().planes;
        CHECK(planes[0].samples == mono_a.frames[i].scene->data().planes[0].samples);
        CHECK(planes[1].samples == mono_b.frames[i].scene->data().planes[0].samples);
    }

    Eac3Decoder dual_lfe({.dual_mono_programme = Programme::second});
    const auto with_lfe = dual_lfe.decode(six_groups(channel_frame(0, true, 8192)), 0, 0);
    CHECK(with_lfe);
    const auto& c_lfe = std::get<DirectSpeakers>(with_lfe.frames[0].scene->data().elements[0].content);
    CHECK(c_lfe.layout.size() == 2 && c_lfe.layout[0].role == SpeakerRole::centre && c_lfe.layout[1].role == SpeakerRole::lfe);
    CHECK(with_lfe.frames[0].scene->data().planes[0].samples == mono_b.frames[0].scene->data().planes[0].samples);

    Eac3Decoder mapped;
    const auto primary = channel_frame(1, false, 2048);
    const auto named = mapped.decode(six_groups(primary, channel_frame(0, false, 8192, true, 0xa000)), 0, 0);
    CHECK(named && !named.frames[0].selected_dual_mono_programme);
    const auto& data = named.frames[0].scene->data();
    CHECK(data.planes.size() == 3);
    CHECK(data.planes[0].samples == mono_a.frames[0].scene->data().planes[0].samples);
    CHECK(data.planes[1].samples == mono_b.frames[0].scene->data().planes[0].samples);
    const auto unnamed = mapped.decode(six_groups(primary, channel_frame(0, false, 8192, true)), 1, 0);
    CHECK(unnamed.diagnostic.status == Eac3DecodeStatus::unsupported_substream);
    CHECK(unnamed.diagnostic.detail == static_cast<int>(Eac3SubstreamIssue::dual_mono_dependent_without_channel_map));
    mapped.reset(2, 0);
    const auto no_binding = mapped.decode(six_groups(channel_frame(0, false, 4096), channel_frame(1, false, 1000, true)), 0, 0);
    CHECK(no_binding.diagnostic.status == Eac3DecodeStatus::unsupported_substream);
    CHECK(no_binding.diagnostic.detail == static_cast<int>(Eac3SubstreamIssue::dual_mono_with_dependent));
}

void programme_gains() {
    using eac3_fixture::channel_frame;
    using Gain = eac3_fixture::ProgrammeGain;
    const std::array gains{Gain{31, 0x20, 0xe0}, Gain{25, std::nullopt, 0x40}};
    const auto dual = six_groups(channel_frame(0, false, 8192, false, {}, gains));
    for (const auto programme : {Eac3DualMonoProgramme::first, Eac3DualMonoProgramme::second}) {
        const bool first = programme == Eac3DualMonoProgramme::first;
        const auto mono = six_groups(channel_frame(1, false, first ? 8192 : 8704, false, {},
                                                    {first ? gains[0] : gains[1], Gain{}}));
        for (const bool heavy : {false, true}) {
            const Eac3DecoderOptions playback{1, heavy, -31, true, programme};
            Eac3Decoder select(playback), standalone(playback);
            const auto selected = select.decode(dual, 0, 0);
            const auto reference = standalone.decode(mono, 0, 0);
            CHECK(selected && reference);
            for (std::size_t i = 0; i < selected.frames.size(); ++i)
                CHECK(selected.frames[i].scene->data().planes[0].samples ==
                      reference.frames[i].scene->data().planes[0].samples);
        }
    }
}

void multichannel_planes() {
    using Role = SpeakerRole;
    const auto primary = eac3_fixture::channel_frame(7, true, 2048);
    const Eac3DecoderOptions options{.cons_noisegen = false};
    Eac3Decoder base(options);
    const auto reference = base.decode(six_groups(primary), 0, 0);
    CHECK(reference && reference.frames.size() == 6);
    // The rear pair is inserted before SL/SR in native plane order.
    // Adding the height pair puts its two planes beyond AVFrame.data[7].
    for (const auto mode : {2U, 6U}) {
        const auto mask = static_cast<std::uint16_t>(mode == 2 ? 0x0200 : 0x0210);
        const auto dependent = eac3_fixture::channel_frame(mode, false, 8192, true, mask);
        const auto equivalent = eac3_fixture::channel_frame(mode, false, 8192);
        Eac3Decoder decoder(options), isolated(options);
        const auto result = decoder.decode(six_groups(primary, dependent), 0, 3000);
        const auto donor = isolated.decode(six_groups(equivalent), 0, 0);
        CHECK(result && donor && result.frames.size() == 6 && donor.frames.size() == 6);
        const std::array expected_roles{Role::front_left, Role::front_right, Role::centre, Role::lfe,
                                        Role::rear_left, Role::rear_right, Role::surround_left, Role::surround_right,
                                        Role::top_front_left, Role::top_front_right};
        for (std::size_t group = 0; group < 6; ++group) {
            const auto& output = result.frames[group];
            const auto& data = output.scene->data();
            const auto& bed = std::get<DirectSpeakers>(data.elements.at(0).content);
            const auto& main_planes = reference.frames[group].scene->data().planes;
            const auto& extra_planes = donor.frames[group].scene->data().planes;
            CHECK(bed.layout.size() == main_planes.size() + extra_planes.size());
            CHECK(bed.layout.size() == (mode == 2 ? 8 : 10));
            CHECK(output.source_byte_offset == 3000 + group * (primary.size() + dependent.size()));
            CHECK(data.info.start_sample == static_cast<std::int64_t>(group * 256));
            const std::array<const SignalPlane*, 10> expected{
                &main_planes[0], &main_planes[1], &main_planes[2], &main_planes[3],
                &extra_planes[0], &extra_planes[1], &main_planes[4], &main_planes[5],
                mode == 6 ? &extra_planes[2] : nullptr, mode == 6 ? &extra_planes[3] : nullptr};
            for (std::size_t i = 0; i < bed.layout.size(); ++i) {
                CHECK(bed.layout[i].role == expected_roles[i] && !bed.layout[i].position);
                CHECK(output.scene->plane(bed.signals[i])->samples == expected[i]->samples);
            }
        }
    }
}

} // namespace

int main() {
    try {
        multiple_dependents();
        source_extension_marker();
        ac3_presentation();
        lifecycle();
        noise_lifecycle();
        failures();
        dependent_channels();
        multichannel_planes();
        independent_programmes();
        converted_programme();
        dependent_programme_selection();
        programme_selection_failures();
        multiple_dependent_boundaries();
        maximum_dependent_group();
        ac3_with_multiple_dependents();
        history_boundaries();
        intra_au_and_bsi_errors();
        dual_mono_programmes();
        programme_gains();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
