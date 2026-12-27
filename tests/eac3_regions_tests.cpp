// SPDX-License-Identifier: Apache-2.0
#include "fixtures/ffmpeg/decoder_test.hpp"
#include "fixtures/ffmpeg/eac3_audio_frames.hpp"
#include "native_eac3.hpp"
#include "eac3_region_tests.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace {

using namespace eac3_test;
using namespace ooa::eac3;
using eac3_fixture::Frame;
using eac3_fixture::mono_frame;
using eac3_fixture::update_crc;
using eac3_fixture::write;
using Kind = ooa::Eac3RegionKind;

Bytes swap_words(Bytes bytes) {
    for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
    return bytes;
}

Header header(const Bytes& bytes) {
    Header result;
    require(parse_header(bytes, result) && valid_crc(bytes), "valid syncframe BSI and CRC");
    return result;
}

void check_regions(const Frame& frame) {
    Regions regions;
    require(NativePcm{}.read(frame.bytes, header(frame.bytes), regions, true) == ParseStatus::ok,
            "read audio syntax and fields");
    require(regions.audio_end == static_cast<unsigned>(frame.audio_end) &&
            regions.count == frame.skips.size() + (frame.aux.count > 0), "exact end of audio and field count");
    for (std::size_t i = 0; i < regions.count; ++i) {
        const bool aux = i == frame.skips.size();
        const auto& field = aux ? frame.aux : frame.skips[i];
        const auto& region = regions.fields[i];
        require(region.block_index == (aux ? -1 : static_cast<int>(i)) &&
                region.bit_offset == static_cast<unsigned>(field.offset) &&
                region.bit_count == static_cast<unsigned>(field.count), "coded user data bounds");
    }
}

void check_fields(const ooa::DecodedBaseFrame& decoded, std::size_t start, const Frame& frame,
                  std::uint64_t source, bool swapped = false, Type type = Type::independent, unsigned id = 0) {
    const auto& blobs = decoded.scene->data().blobs;
    require(blobs.size() == decoded.regions.size(), "one owned payload per region");
    const auto check = [&](const eac3_fixture::Field& field, Kind kind, int block) {
        const auto& region = decoded.regions.at(start);
        const auto& blob = blobs.at(start++);
        require(region.kind == kind && region.stream_type == type && region.substream_id == id &&
                region.block_index == block && blob.word_swapped == swapped &&
                blob.source_byte_offset == source && blob.access_unit == decoded.access_unit, "region origin");
        require(blob.source_bit_offset == static_cast<unsigned>(field.offset) &&
                blob.bit_count == static_cast<unsigned>(field.count), "field bit range");
        std::uint64_t value{};
        ooa::BitReader bits(blob.bytes);
        require(bits.read(field.count, value) && value == field.value, "encoded payload bits");
    };
    for (std::size_t i = 0; i < frame.skips.size(); ++i)
        check(frame.skips[i], Kind::skip, static_cast<int>(i));
    if (frame.aux.count) check(frame.aux, Kind::auxiliary, -1);
}

void regions_and_pcm() {
    const auto first = mono_frame(2, true, true);
    const auto next = mono_frame(3, true, false);
    const auto plain = mono_frame(1, false, false);
    check_regions(first);
    check_regions(next);
    check_regions(plain);

    // Use identical noise history to compare with the same blocks without fields.
    Decoder observed({.cons_noisegen = false}), reference({.cons_noisegen = false});
    constexpr std::uint64_t origin = 105;
    Bytes prefixed(5, 0xa5);
    const auto au = joined(joined(first.bytes, next.bytes), plain.bytes);
    prefixed.insert(prefixed.end(), au.begin(), au.end());
    const auto out = decode_au(observed, std::span(prefixed).subspan(5), 42, origin);
    const auto control = joined(joined(mono_frame(2, false, false).bytes, mono_frame(3, false, false).bytes),
                                plain.bytes);
    const auto audio = decode_au(reference, control);
    require(out.frames.size() == 3 && audio.frames.size() == 3, "two, three and one-block groups");
    constexpr std::array<unsigned, 3> lengths{512, 768, 256};
    for (std::size_t i = 0; i < lengths.size(); ++i) {
        const auto& pcm = out.frames[i].scene->data().planes.at(0).samples;
        require(pcm.size() == lengths[i] && pcm == audio.frames[i].scene->data().planes.at(0).samples,
                "skip and auxiliary user bits preserve the coded audio");
    }
    require(out.frames[0].regions.size() == 3 && out.frames[1].regions.size() == 3 &&
            out.frames[2].regions.empty(), "user data stays in its own frame");
    check_fields(out.frames[0], 0, first, origin);
    check_fields(out.frames[1], 0, next, origin + first.bytes.size());
    observed.reset(1, 0);
    const auto replay = decode_au(observed, swap_words(au));
    check_fields(replay.frames.at(0), 0, first, 0, true);
    require(replay.frames[0].scene->data().planes[0].samples == out.frames[0].scene->data().planes[0].samples,
            "reset restores the original overlap and noise history");
}

void optional_bsi() {
    auto frame = mono_frame(2, true, true);
    const auto original = frame.bytes;
    // TS 102 366 E.1.2.2. Replace the two absent metadata flags after compre.
    int pos = 51;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(1, 1);                  // mixmdate
    put(7, 0x50);               // pgmscle, pgmscl
    put(7, 0x48);               // extpgmscle, extpgmscl
    put(2, 3);                  // mixdef
    put(5, 1);                  // three bytes of mixing parameters
    put(24, 0);
    put(15, 0x4800);            // paninfoe, pan information
    put(1, 1);                  // frmmixcfginfoe
    put(6, 0x28);               // block 0 has a mix configuration
    put(1, 0);                  // block 1 has none
    put(1, 1);                  // infomdate
    put(5, 1);                  // bsmod, copyrightb, origbs
    put(9, 0x1a0);              // audprodie, audprodi
    put(1, 0);                  // sourcefscod
    const auto shift = pos - 53;
    for (int bit = 53; bit < frame.audio_end; ++bit)
        put(1, (original[bit / 8] >> (7 - bit % 8)) & 1);
    for (auto& field : frame.skips) field.offset += shift;
    frame.audio_end += shift;
    update_crc(frame.bytes);
    require(header(frame.bytes).bsi_end == static_cast<unsigned>(55 + shift), "optional BSI ends at audfrm");
    check_regions(frame);
    Decoder decoder;
    const auto decoded = decode_au(decoder, access_unit(frame.bytes, 2));
    check_fields(decoded.frames.at(0), 0, frame, 0);
}

void auxiliary_boundaries() {
    auto frame = mono_frame(1, false, false);
    auto& bytes = frame.bytes;
    const int footer = static_cast<int>(bytes.size()) * 8 - 32;
    write(bytes, footer + 14, 1, 1); // auxdatae present, auxdatal zero
    update_crc(bytes);
    check_regions(frame);
    Decoder decoder;
    const auto empty = decode_au(decoder, access_unit(bytes, 1));
    require(empty.frames.at(0).regions.empty(), "empty declared user data");

    const int available = footer - frame.audio_end;
    write(bytes, footer, 14, available);
    update_crc(bytes);
    frame.aux = {frame.audio_end, available, 0};
    check_regions(frame);
    const auto full = decode_au(decoder, access_unit(bytes, 1));
    const auto& result = full.frames.at(0);
    const auto& aux = result.scene->data().blobs.at(0);
    require(result.regions.size() == 1 && result.regions[0].kind == Kind::auxiliary &&
            result.regions[0].block_index == -1 && aux.bit_count == static_cast<unsigned>(available) &&
            aux.source_bit_offset == static_cast<unsigned>(frame.audio_end) &&
            aux.bytes == Bytes((available + 7) / 8), "auxiliary data meets final audio boundary");
}

void paired_substreams() {
    const auto first = mono_frame(2, true, false);
    const auto dep = mono_frame(2, true, true, true);
    check_regions(dep);
    const auto group = joined(first.bytes, dep.bytes);
    Decoder decoder;
    const auto decoded = decode_au(decoder, access_unit(group, 2));
    require(decoded.frames.size() == 3, "paired two-block groups");
    for (std::size_t i = 0; i < decoded.frames.size(); ++i) {
        const auto& frame = decoded.frames[i];
        require(frame.regions.size() == 5, "all fields across both substreams");
        check_fields(frame, 0, first, i * group.size());
        check_fields(frame, 2, dep, i * group.size() + first.bytes.size(), false, Type::dependent);
    }
}

void dependent_block_starts() {
    const auto base = mono_frame(3, false, false);
    const auto plain = mono_frame(3, true, true, true);
    auto indexed = plain;
    // The 48-word syncframe uses two ten-bit offsets after blkstrtinfoe.
    // Each block ends immediately after its skip field.
    constexpr int flag = 97, width = 10, table_bits = 2 * width;
    write(indexed.bytes, flag, 1, 1);
    for (int bit = flag + 1; bit < plain.audio_end; ++bit)
        write(indexed.bytes, bit + table_bits, 1, (plain.bytes[bit / 8] >> (7 - bit % 8)) & 1);
    for (auto& field : indexed.skips) field.offset += table_bits;
    indexed.audio_end += table_bits;
    for (int i = 0; i < 2; ++i) {
        const auto& field = indexed.skips[i];
        write(indexed.bytes, flag + 1 + i * width, width, field.offset + field.count);
    }
    update_crc(indexed.bytes);
    check_regions(indexed);
    Decoder observed({.cons_noisegen = false}), reference({.cons_noisegen = false});
    const auto actual = decode_au(observed, access_unit(joined(base.bytes, indexed.bytes), 3));
    const auto expected = decode_au(reference, access_unit(joined(base.bytes, plain.bytes), 3));
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& out = actual.frames.at(i);
        require(out.scene->data().planes.at(0).samples == expected.frames.at(i).scene->data().planes.at(0).samples,
                "dependent block index leaves decoded audio unchanged");
        const auto offset = base.bytes.size() + i * (base.bytes.size() + indexed.bytes.size());
        check_fields(out, 0, indexed, offset, false, Type::dependent);
    }
}

void selected_independent() {
    const auto control = mono_frame(2, true, true);
    // The stereo dependent adds back channels and supplies dynamic gains.
    const std::array<std::optional<uint8_t>, 1> updates{0x2d};
    const std::array<eac3_fixture::ProgrammeGain, 2> gains{{{31, 0, 0xe0}, {}}};
    Frame extension;
    extension.bytes = eac3_fixture::channel_frame(2, false, 8192, true, 0x0200, gains,
                                                  {.later_dynrng = updates, .short_transform_mask = 2});
    constexpr std::array<uint8_t, 1> payload{0x94};
    eac3_fixture::put_auxiliary_data(extension.bytes, payload);
    extension.aux = {static_cast<int>(extension.bytes.size()) * 8 - 40, 8, payload.front()};
    const auto control_au = access_unit(joined(control.bytes, extension.bytes), 2);
    Decoder reference({.drc_scale = 1, .cons_noisegen = false});
    const auto audio = decode_au(reference, control_au);
    Bytes prefix = control.bytes;
    for (unsigned id = 1; id <= 7; ++id) {
        auto selected = control;
        write(selected.bytes, 18, 3, id);
        update_crc(selected.bytes);
        const auto h = header(selected.bytes);
        require(h.stream_type == Type::independent && h.substream_id == static_cast<int>(id),
                "BSI preserves independent ID");
        const auto invalid = reject(access_unit(selected.bytes, 2), Status::invalid_access_unit);
        require(invalid.detail == static_cast<int>(ooa::Eac3Error::invalid_substream_order),
                "additional independent requires all preceding IDs");
        Decoder decoder({.drc_scale = 1, .cons_noisegen = false, .independent_substream_id = id});
        prefix = joined(prefix, selected.bytes);
        const auto group = joined(prefix, extension.bytes);
        const auto result = decode_au(decoder, access_unit(group, 2));
        require(result.frames.size() == 3 && audio.frames.size() == 3, "complete selected presentation");
        for (std::size_t i = 0; i < 3; ++i) {
            const auto& frame = result.frames[i];
            const auto& planes = frame.scene->data().planes;
            require(planes.size() == 3 && frame.regions.size() == 4, "selected source and extension");
            for (std::size_t ch = 0; ch < 3; ++ch) {
                const auto& pcm = planes[ch].samples;
                require(pcm.size() == 512 && pcm == audio.frames[i].scene->data().planes.at(ch).samples &&
                        std::any_of(pcm.begin(), pcm.end(), [](float x) { return x != 0; }),
                        "retained and added PCM match ID0 across dither, gains and overlap");
            }
            const auto offset = i * group.size() + prefix.size();
            check_fields(frame, 0, selected, offset - selected.bytes.size(), false, Type::independent, id);
            check_fields(frame, 3, extension, offset, false, Type::dependent);
        }
    }
}

void nonzero_dependent() {
    auto dep = mono_frame(2, true, false, true);
    write(dep.bytes, 18, 3, 1);
    update_crc(dep.bytes);
    const auto h = header(dep.bytes);
    require(h.stream_type == Type::dependent && h.substream_id == 1, "BSI preserves dependent ID1");
    const auto primary = mono_frame(2, true, false);
    const auto error = reject(access_unit(joined(primary.bytes, dep.bytes), 2), Status::invalid_access_unit);
    require(error.detail == static_cast<int>(ooa::Eac3Error::invalid_substream_order) &&
            error.source_byte_offset == primary.bytes.size(), "dependent sequence starts at zero");
}

void multiple_region_origins() {
    const auto independent = mono_frame(2, true, true);
    const auto middle = mono_frame(2, true, true, true);
    const std::array<std::optional<uint8_t>, 1> updates{0x20};
    Frame last;
    last.bytes = eac3_fixture::channel_frame(2, false, 8192, true, 0x0200, {},
                                              {.later_dynrng = updates, .substream_id = 1});
    constexpr std::array<uint8_t, 1> payload{0x5e};
    eac3_fixture::put_auxiliary_data(last.bytes, payload);
    last.aux = {static_cast<int>(last.bytes.size()) * 8 - 40, 8, payload.front()};
    const auto prefix = joined(independent.bytes, middle.bytes);
    const auto group = joined(prefix, last.bytes);
    auto broken = last.bytes;
    eac3_fixture::put_auxiliary_data(broken, std::array<uint8_t, 4>{0x58, 0x38, 0, 90});
    const auto late_failure = joined(joined(group, group), joined(prefix, broken));
    for (bool swapped : {false, true}) {
        Decoder decoder;
        const auto au = access_unit(group, 2);
        const auto result = decode_au(decoder, swapped ? swap_words(au) : au);
        require(result.frames.size() == 3, "three groups of three sources");
        for (std::size_t i = 0; i < result.frames.size(); ++i) {
            const auto& frame = result.frames[i];
            const auto offset = i * group.size();
            require(frame.regions.size() == 7, "seven user fields per group");
            check_fields(frame, 0, independent, offset, swapped);
            check_fields(frame, 3, middle, offset + independent.bytes.size(), swapped, Type::dependent);
            check_fields(frame, 6, last, offset + prefix.size(), swapped, Type::dependent, 1);
        }
        const auto error = reject(swapped ? swap_words(late_failure) : late_failure, Status::corrupt_emdf);
        require(error.stage == Stage::metadata && error.source_byte_offset == 2 * group.size() + prefix.size() &&
                error.source_bit_offset == broken.size() * 8 - 32,
                "last dependent's malformed auxiliary field aborts the entire AU");
    }
}

void invalid_regions(const Bytes& bytes, unsigned blocks) {
    Regions regions;
    require(NativePcm{}.read(bytes, header(bytes), regions, true) == ParseStatus::invalid && regions.count == 0,
            "invalid syntax publishes no provisional fields");
    require(reject(access_unit(bytes, blocks), Status::corrupt_audio).stage == Stage::send,
            "invalid syntax rejected before PCM");
}

void vector_quantized_aht() {
    const auto frame = mono_frame(6, true, true, false, eac3_fixture::AhtMode::vq);
#ifndef OOA_HAVE_EAC3_AHT_VQ
    Regions regions;
    require(NativePcm{}.read(frame.bytes, header(frame.bytes), regions, true) == ParseStatus::unsupported &&
            regions.count == 0, "missing codebooks leave provisional fields unpublished");
    const auto error = reject(frame.bytes, Status::unsupported_audio_tool);
    require(error.stage == Stage::send, "VQ requires the six-component codebooks");
#else
    check_regions(frame);
    Decoder decoder;
    const auto result = decode_au(decoder, frame.bytes);
    const auto& decoded = result.frames.at(0);
    check_fields(decoded, 0, frame, 0);
    const auto& pcm = decoded.scene->data().planes.at(0).samples;
    require(pcm.size() == 1536 && decoded.regions.size() == 7, "VQ decode and field alignment");
    for (int block = 0; block < 6; ++block) {
        const auto first = pcm.begin() + block * 256;
        require(std::any_of(first, first + 256, [](float x) { return x != 0; }), "VQ signal in every block");
    }
#endif
}

void strict_extension_and_aht() {
    auto frame = mono_frame(6, true, true);
    auto plain = mono_frame(6, false, false);
    for (auto* f : {&frame, &plain}) {
        write(f->bytes, f->gaq_group_offset + 5, 9, 112); // Nonzero first AHT mantissa.
        update_crc(f->bytes);
        check_regions(*f);
    }
    Decoder marked, reference;
    const auto result = decode_au(marked, frame.bytes);
    const auto control = decode_au(reference, plain.bytes);
    const auto& decoded = result.frames.at(0);
    const auto& pcm = decoded.scene->data().planes.at(0).samples;
    require(decoded.eac3_extension_type_a && decoded.regions.size() == 7 && pcm.size() == 1536 &&
            pcm == control.frames.at(0).scene->data().planes.at(0).samples &&
            std::any_of(pcm.begin(), pcm.end(), [](float x) { return x != 0; }),
            "type-A and AHT audio with six skip fields and auxiliary data");
    check_fields(decoded, 0, frame, 0);

    const auto escape = eac3_fixture::gaq_escape_frame();
    check_regions(escape);
    Decoder expanded;
    const auto escaped = decode_au(expanded, escape.bytes);
    check_fields(escaped.frames.at(0), 0, escape, 0);

    auto bytes = frame.bytes;
    write(bytes, frame.addbsil_offset, 6, 0); // Type A requires the complexity byte.
    update_crc(bytes);
    Header h;
    require(valid_crc(bytes) && parse_header(bytes, h) && h.addbsi_bytes == 1 && h.eac3_extension_type_a,
            "generic BSI admits one opaque byte");
    require(reject(bytes, Status::corrupt_audio).stage == Stage::bitstream_header, "short type-A BSI");

    bytes = frame.bytes;
    write(bytes, frame.gaq_group_offset, 5, 27); // First code beyond the 27 gain triplets.
    update_crc(bytes);
    invalid_regions(bytes, 6);
}

// Compare the frame-local defaults on a cold decoder and again after
// the first frame has established its own band and fast-gain history.
void check_audio_history(const Frame& implicit, const Frame& explicit_source) {
    check_regions(implicit);
    check_regions(explicit_source);
    Decoder coded({.cons_noisegen = false}), reference({.cons_noisegen = false});
    for (unsigned au = 0; au < 2; ++au) {
        const auto actual = decode_au(coded, implicit.bytes, au);
        const auto expected = decode_au(reference, explicit_source.bytes, au);
        const auto& out = actual.frames.at(0);
        const auto& planes = out.scene->data().planes;
        const auto& original = expected.frames.at(0).scene->data().planes;
        require(planes.size() == original.size() && out.regions.size() == implicit.skips.size(),
                "implicit and explicit coding preserve the presentation");
        for (std::size_t i = 0; i < planes.size(); ++i) {
            const auto& pcm = planes[i].samples;
            require(pcm == original[i].samples && std::any_of(pcm.begin(), pcm.end(), [](float v) { return v != 0; }),
                    "implicit coding reproduces explicit PCM");
        }
        check_fields(out, 0, implicit, 0);
    }
}

void check_phase_change(const Bytes& reused, const Bytes& repeated, bool final_in_phase) {
    Decoder decoder, reference;
    const auto actual = decode_au(decoder, reused);
    const auto expected = decode_au(reference, repeated);
    const auto& planes = actual.frames.at(0).scene->data().planes;
    const auto& control = expected.frames.at(0).scene->data().planes;
    require(planes.size() == 2 && control.size() == 2 && planes[0].samples == control[0].samples &&
            planes[1].samples == control[1].samples &&
            std::any_of(planes[1].samples.begin(), planes[1].samples.end(), [](float x) { return x != 0; }),
            "reusing coupling coordinates preserves phase changes");
    const auto& left = planes[0].samples;
    const auto& right = planes[1].samples;
    if (final_in_phase) {
        require(left == right, "disabling coupling phase flags restores in-phase PCM");
    } else {
        // AC-3 re-enables inversion in block two. The overlap has settled by block three.
        for (std::size_t n = 3 * 256; n < left.size(); ++n)
            require(left[n] == -right[n], "re-enabled AC-3 phase flags invert the coupled signal");
    }
}

void coding_history() {
    using namespace eac3_fixture;
    for (unsigned code = 0; code < 32; ++code) {
        check_audio_history(spx_frame(code, false, std::nullopt), spx_frame(code, true, std::nullopt));
        const auto active = spx_frame(code);
        check_regions(active);
        reject(active.bytes, Status::unsupported_audio_tool);
    }
    check_audio_history(late_coupling_frame(false), late_coupling_frame(true));
    check_audio_history(fast_gain_reset(false), fast_gain_reset(true));
    for (const auto mode : {PhaseCase::fixed_bands, PhaseCase::regroup})
        check_phase_change(phase_change(false, mode).bytes, phase_change(true, mode).bytes, true);
    check_audio_history(phase_change(false, PhaseCase::with_skips), phase_change(true));
    for (bool compact : {false, true})
        check_phase_change(phase_ac3(false, compact), phase_ac3(true, compact), false);
}

void transient_audio() {
    const auto active = eac3_fixture::spx_frame(31, false, 384, 32);
    const auto plain = eac3_fixture::spx_frame(31, false, std::nullopt);
    Regions regions;
    require(NativePcm{}.read(active.bytes, header(active.bytes), regions, true) == ParseStatus::ok &&
            regions.transient[1] && regions.transient[1]->location == 384 && regions.transient[1]->length == 32,
            "transient location and length on the coded channel");
    Decoder decoder({.cons_noisegen = false}), reference({.cons_noisegen = false});
    const auto result = decode_au(decoder, active.bytes);
    const auto unprocessed = decode_au(reference, plain.bytes);
    check_fields(result.frames.at(0), 0, active, 0);
    const auto& output = result.frames[0].scene->data().planes.at(0).samples;
    const auto& input = unprocessed.frames.at(0).scene->data().planes.at(0).samples;
    require(input.size() == 1536 && output.size() == input.size() && input[1510] != input[1030],
            "distinct synthesis and destination intervals");
    // The encoded transient is at programme sample 1536. The retained
    // IMDCT priming block places it at raw PCM sample 1792. The 480-sample
    // lag carries the fully replaced interval [1504, 1664) across frames.
    const auto next = decode_au(decoder, plain.bytes, 1);
    const auto control = decode_au(reference, plain.bytes, 1);
    const auto& tail = next.frames.at(0).scene->data().planes.at(0).samples;
    const auto& original = control.frames.at(0).scene->data().planes.at(0).samples;
    require(tail.size() == 1536 && original.size() == tail.size() && original[0] != input[1056],
            "distinct source PCM at the frame boundary");
    require(std::equal(output.begin(), output.begin() + 1248, input.begin()) &&
            std::equal(output.begin() + 1504, output.end(), input.begin() + 1024) &&
            std::equal(tail.begin(), tail.begin() + 128, input.begin() + 1056) &&
            std::equal(tail.begin() + 256, tail.end(), original.begin() + 256),
            "pre-noise synthesis follows the untrimmed PCM clock across syncframes");
}

void half_rates() {
    constexpr unsigned rates[]{24000, 22050, 16000};
    std::array<float, 256> spectrum{};
    spectrum[2] = (2.f / 3.f) * 0x1p-14f;
    for (unsigned code = 0; code < 3; ++code) {
        const auto frame = eac3_fixture::half_rate_frame(code);
        check_regions(frame);
        Decoder decoder;
        Imdct reference;
        for (int au = 0; au < 2; ++au) {
            const auto input = au ? swap_words(frame.bytes) : frame.bytes;
            const auto result = decode_au(decoder, input, au);
            const auto& decoded = result.frames.at(0);
            check_fields(decoded, 0, frame, 0, au != 0);
            const auto& data = decoded.scene->data();
            require(data.info.sample_rate == rates[code] && data.info.start_sample == 1536 * au &&
                    data.info.sample_count == 1536, "fscod2 retains the six-block source clock");
            const auto& samples = data.planes.at(0).samples;
            for (int block = 0; block < 6; ++block) {
                std::array<float, 256> expected;
                reference.process(spectrum, false, expected);
                require(std::equal(expected.begin(), expected.end(), samples.begin() + 256 * block),
                        "parent-band allocation preserves bin 2 and overlap at half rate");
            }
        }
    }
}

void packet_byte_order() {
    const auto frame = mono_frame(3, true, false);
    const auto swapped = swap_words(frame.bytes);
    const auto normal = joined(frame.bytes, frame.bytes);
    Decoder reference;
    const auto control = decode_au(reference, normal);
    for (bool first_swapped : {false, true}) {
        Decoder decoder;
        const auto au = joined(first_swapped ? swapped : frame.bytes, swapped);
        const auto result = decode_au(decoder, au);
        require(result.frames.size() == 2, "byte order follows each syncframe");
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& decoded = result.frames[i];
            require(decoded.regions.size() == frame.skips.size() &&
                    decoded.scene->data().planes.at(0).samples == control.frames.at(i).scene->data().planes.at(0).samples,
                    "word-swapped PCM and region count");
            check_fields(decoded, 0, frame, i * frame.bytes.size(), i || first_swapped);
        }
    }
}

void failures() {
    auto reserved = mono_frame(6, true, false).bytes;
    write(reserved, static_cast<int>(header(reserved).bsi_end) + 2, 2, 3); // reserved snroffststr
    update_crc(reserved);
    invalid_regions(reserved, 6);

    const auto frame = mono_frame(1, true, true);
    auto bytes = frame.bytes;
    bytes.pop_back();
    const auto truncated = reject(bytes, Status::invalid_access_unit);
    require(truncated.detail == static_cast<int>(ooa::Eac3Error::truncated_frame), "truncated syncframe");

    bytes = frame.bytes;
    write(bytes, frame.skips[0].offset - 9, 9, 511);
    update_crc(bytes);
    invalid_regions(bytes, 1);

    bytes = frame.bytes;
    const int footer = static_cast<int>(bytes.size()) * 8 - 32;
    write(bytes, footer, 14, footer - frame.audio_end + 1);
    update_crc(bytes);
    invalid_regions(bytes, 1); // Aux user bits overlap the final audio block by one bit.

    bytes = frame.bytes;
    bytes.back() ^= 1;
    require(!valid_crc(bytes), "CRC mismatch");
    reject(access_unit(bytes, 1), Status::corrupt_audio);

    // Reject an auxiliary container after a valid skip, independently of a second decoder.
    bytes = frame.bytes;
    eac3_fixture::put_auxiliary_data(bytes, std::array<uint8_t, 4>{0x58, 0x38, 0, 90});
    const auto good = access_unit(frame.bytes, 1);
    ooa::Eac3DecodeResult retained;
    {
        Decoder healthy, failed;
        const auto bad = failed.decode(access_unit(bytes, 1), 1, 0);
        require(bad.diagnostic.status == Status::corrupt_emdf && !bad.accepted_bytes && bad.frames.empty(),
                "failed metadata transaction");
        retained = decode_au(healthy, good);
        require(failed.decode(good, 2, 0).diagnostic.status == Status::reset_required, "failed decoder needs reset");
        failed.reset(3, 0);
        const auto restored = decode_au(failed, good);
        require(restored.frames.at(0).scene->data().planes.at(0).samples ==
                retained.frames.at(0).scene->data().planes.at(0).samples, "reset restores isolated PCM");
    }
    check_fields(retained.frames.at(0), 0, frame, 0);
}

} // namespace

int main() {
    try {
        regions_and_pcm();
        optional_bsi();
        auxiliary_boundaries();
        paired_substreams();
        dependent_block_starts();
        selected_independent();
        nonzero_dependent();
        multiple_region_origins();
        vector_quantized_aht();
        strict_extension_and_aht();
        coding_history();
        transient_audio();
        half_rates();
        packet_byte_order();
        failures();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
