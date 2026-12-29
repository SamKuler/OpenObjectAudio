// SPDX-License-Identifier: Apache-2.0
#include "stream_inspection.hpp"
#include "../src/cli/truehd_raw.hpp"
#include "../src/cli/speaker_names.hpp"
#include "../src/ac4/mp4.hpp"
#ifdef OOA_HAVE_AC4_ASF
#include "../src/ac4/asf_decoder.hpp"
#include "../src/io/ac4_mix.hpp"
#include "../src/ac4/movie.hpp"
#include "../src/ac4/pcm.hpp"
#include <deque>
#include <map>
#endif
#include "../src/mpegh/mp4.hpp"
#include "../src/mpegh/earcon_clock.hpp"
#include "../src/container/pcm_edits.hpp"
#ifdef OOA_HAVE_MPEGH_FD
#include "../src/mpegh/fd.hpp"
#include "../src/mpegh/earcon_mix.hpp"
#include "../src/mpegh/prefix.hpp"
#include <locale>
#endif
#include <ooa/dts_access_unit.hpp>
#include <ooa/dts_decoder.hpp>
#include "../src/dts/coded_input.hpp"
#include "../src/dts/hd_layout.hpp"
#include "../src/dts/hd_objects.hpp"
#include "../src/dts/lbr_clock.hpp"
#include "../src/dts/lbr_frame.hpp"
#ifdef OOA_HAVE_DTS_ACE
#include "../src/container/sample_time.hpp"
#include "../src/dts/ace.hpp"
#endif
#include "../src/dts/uhd_mp4.hpp"
#include "../src/transport/dts_uhd_burst.hpp"
#include "../src/dts/pcm_stream.hpp"
#ifdef OOA_HAVE_DTS_CORE
#include "../src/dts/external_mix.hpp"
#include "../src/dts/core.hpp"
#include "../src/dts/native_auto.hpp"
#endif
#ifdef OOA_HAVE_DTS_LBR
#include "../src/dts/lbr.hpp"
#endif
#include <ooa/dts_uhd_probe.hpp>
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/eac3_access_unit.hpp>
#include <ooa/mhas_probe.hpp>
#include <ooa/mpegh_earcon.hpp>
#include <ooa/transport.h>

#include "../src/container/reader.hpp"

#include <algorithm>
#include <bit>
#include <bitset>
#include <cerrno>
#include <csignal>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

[[noreturn]] void fail(std::uint64_t offset, std::string_view reason) {
    throw std::runtime_error("byte " + std::to_string(offset) + ": " + std::string(reason));
}

bool dts_input(std::string_view name) {
    return name == "dts" || name == "dts-compatible" || name == "dts-hd" || name == "dts-hd-2ch";
}

container::Codec track_codec(std::string_view name) {
    if (dts_input(name) || name == "dts-ace") return container::Codec::dts;
    if (name == "truehd") return container::Codec::truehd;
    if (name == "ac3") return container::Codec::ac3;
    if (name == "eac3") return container::Codec::eac3;
    throw std::runtime_error("expected a DTS, TrueHD, AC-3 or E-AC-3 track");
}

class Input : public dts::CodedInput {
    std::uint32_t movie_clock_{};

    bool open_uhd_track(const char* path, unsigned stream, dts::UhdTrackType type) {
        file_.open(path, std::ios::binary | std::ios::ate);
        const auto size = file_.tellg();
        if (size < 0) throw std::runtime_error("cannot open input");
        auto movie = dts::read_uhd_mp4(size, [&](std::uint64_t pos, std::span<std::uint8_t> bytes) {
            file_.seekg(static_cast<std::streamoff>(pos));
            return bool(file_.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
        }, type);
        if (movie.status == dts::Mp4Result::Status::not_mp4) {
            file_.close();
            return false;
        }
        if (movie.status != dts::Mp4Result::Status::ok) fail(movie.error_offset, movie.message);
        const auto track = std::ranges::find(movie.tracks, stream, &dts::Mp4Track::index);
        if (track == movie.tracks.end()) {
            for (const auto& entry : movie.all_tracks)
                if (entry.index == stream && entry.uhd) fail(entry.error_offset, entry.message);
            throw std::runtime_error(type == dts::UhdTrackType::ace ? "expected a DTS-UHD full-channel ACE track"
                                                                     : "expected a DTS-UHD track");
        }
        movie_clock_ = movie.movie_timescale;
        uhd_track_ = std::move(*track);
        return true;
    }

public:
    cli::TruehdFraming truehd;

    Input(const char* path, [[maybe_unused]] std::string_view format,
          [[maybe_unused]] std::optional<unsigned> stream) {
        if (stream && format == "dts-uhd") {
            if (!open_uhd_track(path, *stream, dts::UhdTrackType::transport))
                throw std::runtime_error("expected a DTS-UHD MP4 input");
            return;
        }
        if (stream && format == "dts-ace" && open_uhd_track(path, *stream, dts::UhdTrackType::ace)) return;
        if (stream) {
            open_track(path, *stream, track_codec(format));
            return;
        }
        open_raw(path, dts_input(format));
        if (format == "truehd") {
            const auto prefix = truehd.start([&](std::size_t n) { return peek(n); });
            if (prefix > view().size()) fail(0, "short_timestamp");
            advance(prefix);
        }
    }

    const dts::Mp4Sample* uhd_sample() const {
        return uhd_track_ ? &uhd_track_->samples[uhd_next_ - 1] : nullptr;
    }

    static bool matches_uhd_mix(const dts::UhdConfig& config, bool full_channel) {
        // TS 103 491 F.2.2 requires a full mix. F.3 allows both FTOC forms.
        if (config.profile == 2) return full_channel;
        if (!full_channel) return true;
        // §6.4.6.1 and Table 7-26. Of the indexed Profile 3 representations
        // only type 0 has a nonzero mask, one speaker per output waveform.
        return config.presentations == 1 && std::popcount(config.channel_mask) == static_cast<int>(config.waveforms);
    }

    std::size_t uhd_size(dts::UhdFramer& framer) {
        const auto* sample = uhd_sample();
        const auto unit = parse([&](Bytes b, bool end) { return framer.probe(b, end || sample != nullptr); });
        if (sample) {
            const auto& config = uhd_track_->entries.front();
            // The track has one sample entry and the framer keeps the initial mix.
            if (!offset && !matches_uhd_mix(config, unit.full_channel))
                fail(sample->offset, "DTS-UHD mix disagrees with MP4 sample entry");
            if (unit.consumed_bytes != sample->size || unit.sync != sample->sync ||
                unit.clock != config.clock_rate || unit.ticks != config.frame_ticks ||
                unit.sample_rate != config.sample_rate)
                fail(sample->offset, "DTS-UHD access unit disagrees with MP4 sample or udts");
        }
        return unit.consumed_bytes;
    }

#ifdef OOA_HAVE_DTS_ACE
    mp4::PcmTimeline ace_movie_timeline() const {
        if (!uhd_track_) throw std::runtime_error("ACE movie edits require a DTS-UHD MP4 track");
        const auto& track = *uhd_track_;
        // Each validated ACE sample carries one AU, including the one
        // delivered by decoder drain. Media ticks may run faster than PCM.
        const auto frames = static_cast<std::int64_t>(track.samples.size()) * 1024;
        return {track, movie_clock_, track.entries.front().sample_rate, frames};
    }

    [[noreturn]] void fail_ace(std::string_view error) const {
        const auto* sample = uhd_sample();
        throw dts::FileError(sample ? sample->offset : offset, error, dts::framing_kind(error));
    }

    std::uint32_t ace_mask(std::optional<std::uint32_t> requested) const {
        if (uhd_track_) {
            const auto mask = uhd_track_->entries.front().channel_mask;
            if (requested && *requested != mask)
                fail(uhd_track_->samples.front().offset, "invalid_ace_channel_mask_mismatch");
            return mask;
        }
        if (!requested) return 0;
        const auto mkv = matroska_map();
        if (mkv && mkv->track.channels != static_cast<unsigned>(std::popcount(*requested)))
            throw std::runtime_error("ACE channel mask disagrees with Matroska track channel count");
        return *requested;
    }

    auto parse_ace(DtsUhdProbe& probe, dts::ace::Format& format, dts::ace::LayoutHint hint) {
        DtsUhdFrame frame;
        if (const auto* sample = uhd_sample()) {
            // The whole MP4 sample is available. Keep framing, metadata and
            // payload failures on the same physical AU, even with lookahead.
            const auto unit = probe.probe_frame(view(), true);
            if (!unit.error.empty()) fail_ace(unit.error);
            frame = unit.frame;
            const auto& config = uhd_track_->entries.front();
            if (frame.frame_bytes != sample->size || frame.sync_frame != sample->sync ||
                frame.sample_rate != config.sample_rate)
                fail_ace("ACE access unit disagrees with MP4 sample or udts");
        } else {
            frame = parse([&](Bytes b, bool end) { return probe.probe_frame(b, end); }).frame;
        }
        auto packet = dts::ace::parse_packet(frame, view().first(frame.frame_bytes), format, hint);
        format = packet.format;
        return std::pair{frame, std::move(packet)};
    }
#endif
};

void write_bytes(std::FILE* output, const void* data, std::size_t size) {
    if (std::fwrite(data, 1, size, output) != size) throw std::runtime_error("write failed");
}

void print_hd_objects(const DtsXllFrame& xll, Bytes exss) {
    const auto decoded = dts::decode_hd_objects(xll, exss);
    std::cout << (decoded.mode1_v1() ? R"(,"hd_mode1_v1":{)" : R"(,"hd_objects_v1":{)");
    if (!decoded.error.empty()) {
        std::cout << R"("error":")" << decoded.error << R"("})";
        return;
    }
    const auto codes = [](const auto& row) {
        std::cout << '[';
        for (std::size_t i = 0; i < row.size(); ++i) std::cout << (i ? "," : "") << row[i];
        std::cout << ']';
    };
    constexpr const char* models[]{"none", "explicit", "position", "components", "mixed"};
    std::cout << R"("object_bits":)" << decoded.objects.bits
              << R"(,"object_segments":)" << decoded.objects.segments
              << R"(,"reference_channels":)" << decoded.bed_channels
              << R"(,"hd_declarations":)" << decoded.declarations
              << R"(,"hd_position_mask":)" << decoded.position_mask
              << R"(,"hd_fold":")" << models[static_cast<unsigned>(decoded.fold)] << '"';
    if (decoded.has_heights()) {
        std::cout << R"(,"height_bits":)" << decoded.heights.bits
                  << R"(,"height_segments":)" << decoded.heights.segments
                  << R"(,"height_codes":)";
        codes(decoded.height_codes);
    }
    std::cout << R"(,"points":[)";
    for (unsigned i = 0; i < decoded.count; ++i) {
        const auto& point = decoded.points[i];
        if (i) std::cout << ',';
        std::cout << R"({"index":)" << i << R"(,"azimuth_code":)" << point.azimuth
                  << R"(,"elevation_code":)" << point.elevation << R"(,"auxiliary":)" << point.auxiliary;
        if (decoded.fold == DtsHdFold::components) {
            std::cout << R"(,"component_gains":)";
            codes(point.gains);
        } else if (decoded.positional(i)) {
            std::cout << std::setprecision(17) << R"(,"direct":)" << point.direct << R"(,"target_gains":)";
            codes(point.gains);
        } else {
            std::cout << R"(,"fold_codes":)";
            codes(std::span(point.fold_codes).first(decoded.bed_channels));
        }
        std::cout << '}';
    }
    std::cout << "]}";
}

// TS 102 114 Table 9-38. Report the coded coefficients as decibels in
// coded order. The decoder does not apply them (docs/formats/dts.md).
void print_lbr_downmix(Bytes ecs, const dts::lbr::Initialization& init) {
    std::cout << R"(,"ecs_downmix":)";
    try {
        const auto mix = dts::lbr::read_downmix_coefficients(ecs, init);
        const auto list = [](std::span<const unsigned> values) {
            std::cout << '[';
            for (std::size_t i = 0; i < values.size(); ++i)
                std::cout << (i ? "," : "") << dts::lbr::downmix_gain_db(values[i]);
            std::cout << ']';
        };
        std::cout << R"({"contributor_a":)" << mix.contributor_a << R"(,"contributor_b":)";
        if (mix.has_contributor_b) std::cout << mix.contributor_b;
        else std::cout << "null";
        std::cout << R"(,"contribution_db":)";
        list(mix.contribution);
        std::cout << R"(,"scaling":")" << (mix.per_channel ? "per_channel" : "shared") << R"(","scaling_db":)";
        list(mix.scaling);
        if (init.flags & 2) std::cout << R"(,"lfe_scaling_db":)" << dts::lbr::downmix_gain_db(mix.scaling.back());
        std::cout << '}';
    } catch (std::string_view reason) {
        std::cout << R"({"error":")" << reason << R"("})";
    }
}

void print_lbr(Bytes data, std::size_t header, const DtsHdFrame& hd, dts::lbr::Initialization& last) {
    const auto kind = header == 16 ? "init" : header ? "sync" : "continuation";
    std::cout << R"(,"lbr":{"header":")" << kind << '"';
    if (header == 16) {
        const auto init = dts::lbr::read_initialization(data.first<16>());
        last = init;
        constexpr const char* ratios[]{"reserved", "2/3", "1/2", "1/3", "1/4", "1", "1/8", "reserved"};
        std::cout << R"(,"major":)" << (init.version >> 8) << R"(,"minor":)" << (init.version & 255)
                  << R"(,"speaker_mask":)" << init.groups
                  << R"(,"declared_bits":)" << (init.flags & 1 ? 24 : 16)
                  << R"(,"original_bitrate":)" << init.original_bitrate
                  << R"(,"scaled_bitrate":)" << init.scaled_bitrate
                  << R"(,"stereo_downmix":)" << bool(init.flags & 0x20)
                  << R"(,"multichannel_downmix":)" << bool(init.flags & 0x40)
                  << R"(,"bandwidth":")" << ratios[(init.flags >> 2) & 7] << '"';
        if (init.rate) {
            std::cout << R"(,"sample_rate":)" << init.rate;
            const auto clock = dts::lbr_clock(init.rate, init.flags);
            if (clock.frames) {
                std::cout << R"(,"samples":)" << clock.frames;
                if (hd.static_fields)
                    std::cout << R"(,"duration_matches_exss":)"
                              << (std::uint64_t{clock.frames} * hd.reference_clock ==
                                  std::uint64_t{init.rate} * hd.duration_samples);
            }
        }
    }
    // The outer ExSS directory remains inspectable even if a component
    // checksum fails. Never report a failed scan as an absent ECS.
    try {
        const auto chunks = dts::lbr::frame_chunks(data.subspan(header));
        std::cout << R"(,"ecs_bytes":)" << chunks[11].size();
        if (!chunks[10].empty()) std::cout << R"(,"lfe_bytes":)" << chunks[10].size();
        // The replacement branch belongs to the stereo flag alone. With
        // both flags Table 9-38 does not say which branch is coded.
        if ((last.flags & 0x60) == 0x40 && !chunks[11].empty()) print_lbr_downmix(chunks[11], last);
    } catch (std::string_view reason) {
        std::cout << R"(,"chunk_error":")" << reason << '"';
    }
    std::cout << '}';
}

// inspect_exss_chain flattens each logical asset ID to 8 * ExSS + local ID.
// The physical descriptor order can change between access units.
using LbrInitializations = std::array<dts::lbr::Initialization, 4 * 8>;

void print_dts(const DtsAccessUnitResult& au, Bytes packet, LbrInitializations& initializations) {
    if (au.has_core()) {
        constexpr const char* packings[]{"be16", "le16", "be14", "le14"};
        const auto& core = au.core;
        const auto flags = dts::core_pair_flags(core);
        std::cout << R"(,"core_bytes":)" << core.frame_bytes
                  << R"(,"packing":")" << packings[static_cast<unsigned>(core.packing)]
                  << R"(","core_rate_hz":)" << core.sample_rate << R"(,"core_samples":)" << core.samples
                  << R"(,"audio_mode":)" << core.audio_mode << R"(,"lfe":)" << core.lfe
                  << R"(,"sumf":)" << flags.sumf << R"(,"sums":)" << flags.sums;
        if (core.in_exss)
            std::cout << R"(,"core_in_exss":true,"core_offset":)" << au.hd.assets[0].components[0].byte_offset;
        if (core.termination)
            std::cout << R"(,"core_padding_samples":)" << core.padding_samples()
                      << R"(,"core_output_samples":)" << core.samples + core.padding_samples();
        if (core.extension_present) std::cout << R"(,"core_extension_id":)" << core.extension_id;
    }
    if (!au.has_hd()) return;
    const auto& hd = au.hd;
    std::cout << R"(,"exss_bytes":)" << hd.byte_count;
    if (hd.timecode) std::cout << R"(,"exss_timecode":)" << *hd.timecode;
    if (hd.inherited_static) std::cout << R"(,"exss_inherited_static":true)";
    if (hd.static_fields) {
        std::cout << R"(,"exss_clock_hz":)" << hd.reference_clock
                  << R"(,"exss_ticks":)" << hd.duration_samples << R"(,"presentations":[)";
        for (unsigned i = 0; i < hd.presentation_count; ++i) {
            if (i) std::cout << ',';
            const auto& p = hd.presentations[i];
            std::cout << R"({"index":)" << i << R"(,"asset_mask":)" << p.asset_masks[0];
            if (p.core_present)
                std::cout << R"(,"compatible_core":{"substream":)" << p.core_substream
                          << R"(,"asset":)" << p.core_asset << '}';
            std::cout << '}';
        }
        std::cout << ']';
        if (hd.mix_count) {
            std::cout << R"(,"mix_output_masks":[)";
            for (unsigned i = 0; i < hd.mix_count; ++i)
                std::cout << (i ? "," : "") << hd.mix_groups[i];
            std::cout << ']';
        }
    }
    std::cout << R"(,"assets":[)";
    for (unsigned i = 0; i < hd.asset_count; ++i) {
        const auto& asset = hd.assets[i];
        if (i) std::cout << ',';
        std::cout << R"({"index":)" << asset.index << R"(,"component_mask":)" << asset.component_mask;
        if (hd.mix_count) {
            std::cout << R"(,"mix_metadata":")" << (asset.mix.matrix ? "matrix" : asset.mix.direct ? "direct" : "absent")
                      << R"(","secondary_decoder":)" << (asset.mix.secondary ? "true" : "false");
            if (asset.mix.matrix) {
                std::cout << R"(,"mix_drc_mode":)" << asset.mix.drc_mode
                          << (asset.mix.drc_mode == 3 ? R"(,"mix_drc_custom":)" : R"(,"mix_drc_limit":)")
                          << asset.mix.drc_code;
            }
            if (asset.drc.count || asset.drc.revision) {
                std::cout << R"(,"drc_revision":)" << asset.drc.revision << R"(,"drc_codes":[)";
                for (unsigned j = 0; j < asset.drc.count; ++j)
                    std::cout << (j ? "," : "") << unsigned(asset.drc.codes[j]);
                std::cout << ']';
            }
        }
        if (hd.static_fields) {
            std::cout << R"(,"sample_rate":)" << asset.sample_rate << R"(,"channels":)" << asset.channels
                      << R"(,"pcm_bits":)" << asset.pcm_bits;
        }
        for (const auto& component : std::span(asset.components).first(asset.component_count)) {
            if (component.kind == DtsHdComponentKind::core) {
                std::cout << R"(,"core_component_bytes":)" << component.byte_count
                          << R"(,"core_sync_present":)" << component.sync_present
                          << R"(,"core_sync_distance":)" << component.sync_distance;
                continue;
            }
            if (component.kind == DtsHdComponentKind::lbr) {
                print_lbr(packet.subspan(au.exss_offset + component.byte_offset, component.byte_count),
                          component.header_bytes, hd, initializations[asset.index]);
            }
            if (component.kind != DtsHdComponentKind::xll) continue;
            std::cout << R"(,"xll_stream_id":)" << asset.xll_stream_id
                      << R"(,"xll_component_bytes":)" << component.byte_count;
            if (component.sync_present)
                std::cout << R"(,"xll_sync_offset":)" << component.sync_offset
                          << R"(,"xll_delay_frames":)" << asset.xll_delay_frames
                          << R"(,"xll_buffer_bytes":)" << asset.xll_buffer_bytes;
        }
        const auto& xll = asset.xll;
        if (xll.navi_bytes) {
            std::cout << R"(,"xll_segments":)" << xll.segments
                      << R"(,"xll_scalable_lsb":)" << xll.scalable_lsb;
            if (xll.inactive_sets)
                std::cout << R"(,"xll_channel_sets":)" << xll.channel_sets
                          << R"(,"xll_inactive_sets":)" << xll.inactive_sets;
            if (xll.bands > 1)
                std::cout << R"(,"xll_bands":)" << xll.bands << R"(,"xll_band_rate":)" << xll.band_rate;
            if (asset.one_to_one && xll.direct_speaker_mask)
                std::cout << R"(,"xll_speaker_mask":)" << xll.direct_speaker_mask;
            std::cout << R"(,"xll_tail_bytes":)" << xll.tail_bytes;
            if (xll.aligned_tail_bytes >= 4)
                std::cout << R"(,"xll_tail_word":)" << xll.aligned_tail_word;
            if (dts::hd_object_prefix(xll))
                print_hd_objects(xll, packet.subspan(au.exss_offset));
        }
        std::cout << '}';
    }
    std::cout << ']';
}

void print_uhd_profile(const DtsUhdDrcProfile& p) {
    const auto numbers = [](const auto& values) {
        std::cout << '[';
        for (std::size_t i = 0; i < values.size(); ++i)
            std::cout << (i ? "," : "") << values[i];
        std::cout << ']';
    };
    std::cout << R"({"curve_index":)";
    if (p.curve_index) std::cout << *p.curve_index;
    else std::cout << "null";
    if (p.curve_index == 15) {
        std::cout << R"(,"curve_code":)" << p.curve_code << R"(,"curve_parameters":)";
        numbers(p.curve_parameters);
    } else std::cout << R"(,"curve_code":null,"curve_parameters":null)";
    if (p.smoothing_codes) {
        std::cout << R"(,"smoothing_codes":)";
        numbers(*p.smoothing_codes);
        std::cout << R"(,"smoothing_parameters":)";
        numbers(p.smoothing_parameters);
    } else std::cout << R"(,"smoothing_codes":null,"smoothing_parameters":null)";
    std::cout << '}';
}

void print_uhd_static_metadata(const DtsUhdStaticMetadata& s) {
    std::cout << R"({"presentation_index":)" << s.presentation_index << R"(,"packet_count":)" << s.packet_count
              << R"(,"packet_bytes":)" << s.packet_bytes << R"(,"packets_received":)" << s.packets_received
              << R"(,"update":)" << s.update << R"(,"reused":)" << s.reused << R"(,"complete":)" << s.complete
              << R"(,"nominal":)" << s.nominal << R"(,"measurement_count":)" << s.measurement_count
              << R"(,"offline":)";
    if (s.offline) std::cout << *s.offline;
    else std::cout << "null";
    std::cout << R"(,"measurements":[)";
    for (std::size_t i = 0; i < s.measurements.size(); ++i) {
        const auto& m = s.measurements[i];
        if (i) std::cout << ',';
        std::cout << R"({"loudness_code":)" << m.loudness_code << R"(,"asset_type":)" << m.asset_type
                  << R"(,"measurement_type":)" << m.measurement_type
                  << R"(,"integrated_loudness":)" << m.integrated_loudness << '}';
    }
    std::cout << R"(],"profiles":[)";
    if (s.complete) {
        for (std::size_t i = 0; i < s.profiles.size(); ++i) {
            if (i) std::cout << ',';
            print_uhd_profile(s.profiles[i]);
        }
    }
    std::cout << "]}";
}

void print_uhd_presentation(const DtsUhdObjectFrame& metadata, bool multiple) {
    std::cout << R"(,"uhd_static_metadata":[)";
    for (std::size_t i = 0; i < metadata.static_metadata.size(); ++i) {
        if (i) std::cout << ',';
        print_uhd_static_metadata(metadata.static_metadata[i]);
    }
    std::cout << ']';
    std::cout << R"(,"uhd_objects":[)";
    for (std::size_t i = 0; i < metadata.properties.size(); ++i) {
        const auto& o = metadata.properties[i];
        if (i) std::cout << ',';
        std::cout << R"({"object_id":)" << o.object_id << R"(,"presentation_index":)" << o.presentation_index
                  << R"(,"object_type":)" << o.object_type << R"(,"importance":)" << o.importance
                  << R"(,"loudness":)";
        if (const auto& l = o.loudness) {
            std::cout << R"({"code":)" << l->code << R"(,"integrated_loudness":)" << l->integrated_loudness
                      << R"(,"match_replaced":)" << l->match_replaced << R"(,"match_similar":)" << l->match_similar << '}';
        } else std::cout << "null";
        std::cout << R"(,"interaction":)";
        if (const auto& limits = o.interaction) {
            std::cout << R"({"limits_present":)" << limits->limits_present << R"(,"max_boost_db":)" << limits->max_boost_db
                      << R"(,"max_attenuation_db":)" << limits->max_attenuation_db
                      << R"(,"max_azimuth_delta":)" << limits->max_azimuth_delta
                      << R"(,"max_elevation_delta":)" << limits->max_elevation_delta << '}';
        } else std::cout << "null";
        std::cout << '}';
    }
    std::cout << ']';
    if (!metadata.studios.empty()) {
        std::cout << R"(,"uhd_studios":[)";
        bool first = true;
        for (const auto& studio : metadata.studios) {
            if (!first) std::cout << ',';
            first = false;
            std::cout << R"({"presentation_index":)" << studio.presentation_index
                      << R"(,"radius_m":)" << unsigned(studio.radius_m)
                      << R"(,"horizontal_angle_deg":)" << unsigned(studio.horizontal_angle_deg)
                      << R"(,"aspect_ratio":)" << unsigned(studio.aspect_ratio) << '}';
        }
        std::cout << ']';
    }
    if (metadata.presentation_scale) {
        constexpr unsigned channels[]{11, 7, 5, 2};
        std::cout << R"(,"presentation_scale":{"applied":false,"layouts":[)";
        const auto& codes = *metadata.presentation_scale;
        std::optional<unsigned> code;
        unsigned from{};
        for (unsigned i = 0; i < codes.size(); ++i) {
            if (codes[i]) {
                code = codes[i];
                from = channels[i];
            }
            if (i) std::cout << ',';
            std::cout << R"({"channels":)" << channels[i];
            if (code) {
                std::cout << R"(,"code":)" << *code << R"(,"from_channels":)" << from;
            } else {
                std::cout << R"(,"unity":true)";
            }
            std::cout << '}';
        }
        std::cout << "]}";
    }
    if (metadata.groups.empty()) return;
    std::cout << R"(,"groups":[)";
    for (std::size_t i = 0; i < metadata.groups.size(); ++i) {
        const auto& group = metadata.groups[i];
        if (i) std::cout << ',';
        std::cout << R"({"id":)" << group.id << R"(,"static":)" << group.fixed
                  << R"(,"default_active":)" << group.default_active << R"(,"active":)" << group.active
                  << R"(,"mask":)" << group.mask;
        if (multiple) std::cout << R"(,"presentation_index":)" << group.presentation_index;
        std::cout << R"(,"members":[)";
        for (std::size_t j = 0; j < group.members.size(); ++j) {
            if (j) std::cout << ',';
            std::cout << group.members[j];
        }
        std::cout << "]}";
    }
    std::cout << ']';
}

void print_uhd_speakers(const SpeakerLayout& speakers) {
    std::cout << '[';
    for (std::size_t i = 0; i < speakers.size(); ++i)
        std::cout << (i ? ",\"" : "\"") << cli::stream_speaker_name(speakers[i].role) << '"';
    std::cout << ']';
}

void print_speaker_positions(std::ostream& out, const SpeakerLayout& speakers) {
    out << '[';
    for (std::size_t i = 0; i < speakers.size(); ++i) {
        if (i) out << ',';
        if (const auto pos = speakers[i].position)
            out << R"({"azimuth":)" << pos->azimuth << R"(,"elevation":)" << pos->elevation << '}';
        else out << "null";
    }
    out << ']';
}

void print_uhd_point_controls(const PointControls& controls) {
    std::cout << R"(,"point_controls":{"snap_angle":)" << controls.snap_angle
              << R"(,"arc_cap":)" << controls.arc_cap << R"(,"excluded":)";
    print_uhd_speakers(controls.excluded);
    std::cout << R"(,"excluded_positions":)";
    print_speaker_positions(std::cout, controls.excluded);
    std::cout << R"(,"spreads":[)";
    for (std::size_t i = 0; i < controls.spreads.size(); ++i) {
        const auto& spread = controls.spreads[i];
        if (i) std::cout << ',';
        std::cout << R"({"begin":)" << spread.begin << R"(,"end":)" << spread.end
                  << R"(,"first":)" << spread.first << R"(,"second":)" << spread.second << '}';
    }
    std::cout << "]}";
}

void print_uhd_point_geometry(const PointGeometry& geometry) {
    std::cout << R"(,"point_geometry":{"screen":)";
    if (geometry.screen)
        std::cout << R"({"width_azimuth":)" << geometry.screen->width_azimuth
                  << R"(,"aspect_ratio":)" << geometry.screen->aspect_ratio << '}';
    else
        std::cout << "null";
    std::cout << R"(,"radii":[)";
    for (std::size_t i = 0; i < geometry.radii.size(); ++i) {
        const auto& r = geometry.radii[i];
        if (i) std::cout << ',';
        std::cout << R"({"begin":)" << r.begin << R"(,"end":)" << r.end
                  << R"(,"radius":)" << r.radius << R"(,"radius_aux":)" << r.radius_aux << '}';
    }
    std::cout << "]}";
}

void print_uhd_mixes(const SceneFrame& scene, const SceneElement& element) {
    if (scene.gain_history_resets().contains(element.id))
        std::cout << R"(,"reset_gain_history":true)";
    if (const auto lambda = scene.gain_smoothing(element.id); lambda != 0.0)
        std::cout << R"(,"gain_smoothing":)" << lambda;
    if (element.layout_mixes.empty()) return;
    std::cout << R"(,"layout_mixes":[)";
    bool first = true;
    for (const auto& mix : element.layout_mixes) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << R"({"begin":)" << mix.begin << R"(,"end":)" << mix.end
                  << R"(,"extend":)" << mix.extend << R"(,"fallback":)" << mix.fallback
                  << R"(,"speakers":)";
        print_uhd_speakers(mix.layout);
        std::cout << R"(,"terms":[)";
        for (std::size_t i = 0; i < mix.terms.size(); ++i) {
            const auto& term = mix.terms[i];
            if (i) std::cout << ',';
            std::cout << R"({"signal_id":)" << static_cast<std::uint64_t>(term.signal)
                      << R"(,"output":)" << term.output << R"(,"gain":)" << term.gain << '}';
        }
        std::cout << "]}";
    }
    std::cout << ']';
}

void print_uhd_beds(const DtsUhdObjectFrame& metadata, const SceneFrame& scene, std::size_t index) {
    if (metadata.beds.empty()) return;
    std::cout << R"(,"beds":[)";
    bool first = true;
    for (const auto& bed : metadata.beds) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << R"({"object_id":)" << bed.object_id << R"(,"presentation_index":)" << bed.presentation_index
                  << R"(,"active":)" << bed.active << R"(,"chunk":)" << bed.audio_chunk_index
                  << R"(,"first_waveform":)" << bed.first_waveform << R"(,"activity_mask":)" << bed.channel_mask
                  << R"(,"speakers":)";
        print_uhd_speakers(bed.layout);
        std::cout << R"(,"gains":[)";
        for (std::size_t i = 0; i < bed.gains.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << bed.gains[i];
        }
        std::cout << ']';
        if (bed.active) {
            const auto& element = scene.data().elements.at(index++);
            const auto& signals = std::get<DirectSpeakers>(element.content).signals;
            std::cout << R"(,"element_id":)" << static_cast<std::uint64_t>(element.id) << R"(,"signals":[)";
            for (std::size_t i = 0; i < signals.size(); ++i) {
                if (i) std::cout << ',';
                std::cout << static_cast<std::uint64_t>(signals[i]);
            }
            std::cout << ']';
            print_uhd_mixes(scene, element);
        }
        std::cout << '}';
    }
    std::cout << ']';
}

// Expose the wire-to-ACN map separately from point source trajectories.
// Raw signals retain their XLL IDs, even when a point shares a waveform.
void print_uhd_hoa(const DtsUhdObjectFrame& metadata, const SceneFrame& scene, std::size_t& element_index) {
    if (metadata.hoa.empty()) return;
    std::cout << R"(,"hoa":[)";
    bool first = true;
    for (const auto& field : metadata.hoa) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << R"({"object_id":)" << field.object_id
                  << R"(,"presentation_index":)" << field.presentation_index
                  << R"(,"active":)" << field.active << R"(,"adapter":)" << field.adapter
                  << R"(,"order":)" << field.order << R"(,"chunk":)" << field.audio_chunk_index
                  << R"(,"first_waveform":)" << field.first_waveform
                  << R"(,"waveforms":)" << field.waveform_count << R"(,"gains":[)";
        for (std::size_t i = 0; i < field.gains.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << field.gains[i];
        }
        std::cout << R"(],"matrix":[)";
        for (std::size_t i = 0; i < field.terms.size(); ++i) {
            if (i) std::cout << ',';
            const auto& term = field.terms[i];
            std::cout << R"({"input":)" << term.input << R"(,"acn":)" << term.acn
                      << R"(,"coefficient":)" << term.coefficient << '}';
        }
        std::cout << ']';
        if (field.active) {
            const auto& element = scene.data().elements.at(element_index++);
            const auto& components = std::get<HoaScene>(element.content).components;
            std::cout << R"(,"element_id":)" << static_cast<std::uint64_t>(element.id)
                      << R"(,"acn_signals":[)";
            for (std::size_t i = 0; i < components.size(); ++i) {
                if (i) std::cout << ',';
                std::cout << static_cast<std::uint64_t>(components[i].signal);
            }
            std::cout << ']';
            print_uhd_mixes(scene, element);
        }
        std::cout << '}';
    }
    std::cout << ']';
}

void print_uhd_pbr(const DtsUhdPbr& pbr, const DtsUhdObjectFrame& metadata) {
    std::cout << R"(,"uhd_pbr":{"sync_present":)" << pbr.sync_present;
    if (pbr.sync_present)
        std::cout << R"(,"sync_offset_bytes":)" << pbr.sync_offset_bytes
                  << R"(,"initial_delay_frames":)" << pbr.initial_delay_frames;
    else
        std::cout << R"(,"sync_offset_bytes":null,"initial_delay_frames":null)";
    std::cout << R"(,"buffer_bytes":)";
    if (pbr.buffer_bytes) std::cout << pbr.buffer_bytes;
    else std::cout << "null";
    std::cout << R"(,"payload_bytes":)" << pbr.payload_bytes << R"(,"buffered_bytes":)" << pbr.buffered_bytes
              << R"(,"muted":)" << pbr.muted << R"(},"base_decoded":)" << !pbr.muted
              << R"(,"scene_bound":)" << !pbr.muted;

    // Activity belongs to the current metadata, including while the XLL
    // buffer fills. Each object can have several sources but only one ID.
    std::bitset<256> active;
    for (const auto& source : metadata.sources) if (source.active) active.set(source.object_id);
    for (const auto& field : metadata.hoa) if (field.active) active.set(field.object_id);
    for (const auto& bed : metadata.beds) if (bed.active) active.set(bed.object_id);
    for (const auto& group : metadata.groups) if (group.active) active.set(group.id);
    std::cout << R"(,"dts_active_ids":[)";
    bool first = true;
    for (unsigned id = 0; id < active.size(); ++id) {
        if (!active[id]) continue;
        if (!first) std::cout << ',';
        first = false;
        std::cout << id;
    }
    std::cout << ']';
}

// A short packet can swallow the start of its successor. Only retain
// earlier payload bytes while a crossing sync is still possible.
std::size_t uhd_boundary(Input& input, std::size_t payload, std::size_t end) {
    const auto expected = end - payload;
    for (;;) {
        const auto found = recover_dts_uhd_sync(input.view().subspan(payload), expected, input.eof());
        if (found.offset >= expected) return end;
        if (found.status == DtsProbeStatus::frame_ready) return payload + found.offset;
        input.peek(payload + found.offset + found.required_bytes);
    }
}

void print_uhd_time_code(std::optional<std::uint64_t> code) {
    if (code) std::cout << R"(,"time_code":)" << *code;
}

void inspect_uhd_sync(Input& input) {
    std::uint64_t last_end{};
    while (!input.peek(1).empty()) {
        const auto sync = find_dts_uhd_sync(input.view(), input.eof());
        if (sync.status == DtsProbeStatus::end) return;
        input.advance(sync.offset);
        if (sync.status == DtsProbeStatus::need_more) {
            input.peek(sync.required_bytes);
            continue;
        }

        const auto follow = [&](auto probe) {
            const auto read = [&](std::size_t start) {
                for (;;) {
                    auto result = probe.probe_frame(input.view().subspan(start), input.eof());
                    if (result.status != DtsProbeStatus::need_more) return result;
                    input.peek(start + result.required_bytes);
                }
            };
            // Keep one physical AU until its successor has been checked.
            // Reads can move the input buffer. Use only owned scalar fields.
            auto current = read(0);
            while (current.status == DtsProbeStatus::frame_ready) {
                const auto& frame = current.frame;
                const auto end = current.consumed_bytes;
                auto next = read(end);
                if (next.status == DtsProbeStatus::error && input.view().size() > end) {
                    const auto boundary = uhd_boundary(input, frame.ftoc_bytes, end);
                    if (boundary < end) {
                        input.advance(boundary);
                        return;
                    }
                }
                if (frame.sync_frame) {
                    std::cout << R"({"offset":)" << input.offset << R"(,"frame_bytes":)" << frame.frame_bytes
                              << R"(,"ftoc_bytes":)" << frame.ftoc_bytes << R"(,"full_channel":)" << sync.full_channel
                              << R"(,"sample_rate":)" << frame.sample_rate << R"(,"sample_count":)" << frame.samples
                              << R"(,"skipped_bytes":)" << input.offset - last_end;
                    print_uhd_time_code(frame.time_code);
                    std::cout << "}\n";
                }
                input.advance(end);
                last_end = input.offset;
                current = std::move(next);
            }
        };
        if (sync.full_channel) follow(DtsUhdProbe{});
        else follow(DtsUhdDirectoryProbe{});
    }
}

void inspect_uhd_objects(Input& input, DtsUhdIndexWidth width, std::optional<unsigned> presentation,
                         DtsUhdNewPoints new_points, DtsUhdBedOrder bed_order) {
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder({}, width, DtsUhdScale::strict, presentation, new_points, bed_order);
    std::int64_t sample{};
    std::cout << std::setprecision(17);
    while (input.next()) {
        const auto parsed = input.parse([&](Bytes b, bool end) { return probe.probe_frame(b, end); });
        const auto& frame = parsed.frame;
        const auto scene = decoder.inspect_unscaled(frame, 0, sample);
        if (!scene) fail(input.offset, scene.error);
        const auto& metadata = scene.metadata;
        std::cout << R"({"offset":)" << input.offset << R"(,"bytes":)" << frame.frame_bytes
                  << R"(,"sync":)" << frame.sync_frame << R"(,"sample_rate":)" << frame.sample_rate
                  << R"(,"start_sample":)" << sample << R"(,"samples":)" << frame.samples;
        print_uhd_time_code(frame.time_code);
        if (bed_order == DtsUhdBedOrder::mask) std::cout << R"(,"dts_bed_order":"mask")";
        if (new_points != DtsUhdNewPoints::strict)
            std::cout << R"(,"dts_new_points":")"
                      << (new_points == DtsUhdNewPoints::object_defaults ? "object-defaults" : "point-start") << '"';
        if (metadata.index_width != DtsUhdIndexWidth::automatic)
            std::cout << R"(,"dts_source_index":")"
                      << (metadata.index_width == DtsUhdIndexWidth::last_index ? "last-index" : "count") << '"';
        const bool multiple = frame.presentations.size() > 1;
        if (frame.pbr) print_uhd_pbr(*frame.pbr, metadata);
        if (multiple || presentation || frame.pbr)
            std::cout << R"(,"uhd_presentation_count":)" << frame.presentations.size()
                      << R"(,"uhd_selectable_mask":)" << scene.selectable_mask
                      << R"(,"uhd_presentation_index":)" << *scene.presentation_index
                      << R"(,"uhd_presentation_mask":)" << scene.presentation_mask
                      << R"(,"uhd_waveform_count":)" << scene.waveform_count;
        print_uhd_presentation(metadata, multiple);
        // Advance the physical timeline once per AU, including initial delay.
        sample += frame.samples;
        input.advance(parsed.consumed_bytes);
        if (frame.pbr && frame.pbr->muted) {
            std::cout << R"(,"signals":[],"objects":[]})" << '\n';
            continue;
        }
        std::cout << R"(,"signals":[)";
        bool first = true;
        for (const auto& plane : scene.frame->data().planes) {
            if (!first) std::cout << ',';
            first = false;
            float peak{};
            for (const auto value : plane.samples) peak = std::max(peak, std::abs(value));
            std::cout << R"({"signal_id":)" << static_cast<std::uint64_t>(plane.id)
                      << R"(,"peak":)" << peak << '}';
        }
        std::cout << R"(],"objects":[)";
        first = true;
        std::size_t element_index{};
        for (const auto& source : metadata.sources) {
            if (!source.active) continue;
            const auto& element = scene.frame->data().elements.at(element_index++);
            if (!first) std::cout << ',';
            first = false;
            const auto& object = std::get<MonoObject>(element.content);
            std::cout << R"({"element_id":)" << static_cast<std::uint64_t>(element.id)
                      << R"(,"signal_id":)" << static_cast<std::uint64_t>(object.signal)
                      << R"(,"object_id":)" << source.object_id << R"(,"source_index":)" << source.source_index;
            if (multiple) std::cout << R"(,"presentation_index":)" << source.presentation_index;
            print_uhd_mixes(*scene.frame, element);
            if (element.point_controls) print_uhd_point_controls(*element.point_controls);
            if (element.point_geometry) print_uhd_point_geometry(*element.point_geometry);
            std::cout << R"(,"points":[)";
            std::size_t tick{};
            const auto point = [&](const ObjectMotion& motion) {
                const auto& step = std::get<PhysicalRamp>(motion);
                const auto& p = step.last.position;
                std::cout << R"({"sample":)" << step.begin_sample << R"(,"xyz":[)" << p.x
                          << ',' << p.y << ',' << p.z << R"(],"gain":)" << step.last.gain
                          << R"(,"active":)" << source.points.at(tick++).active << '}';
            };
            point(object.initial);
            for (const auto& update : object.updates) {
                std::cout << ',';
                point(update);
            }
            std::cout << "]}";
        }
        std::cout << ']';
        print_uhd_hoa(metadata, *scene.frame, element_index);
        print_uhd_beds(metadata, *scene.frame, element_index);
        std::cout << "}\n";
    }
    if (probe.waiting_for_xll()) fail(input.offset, "truncated_dts_uhd_initial_delay");
}

// Report both clocks: a byte position in the selected elementary
// stream, and the source sample's physical extent and decode time.
void sample_header(const auto& sample, std::uint64_t offset, std::uint32_t timescale) {
    std::cout << R"({"offset":)" << offset << R"(,"mp4_offset":)" << sample.offset
              << R"(,"mp4_bytes":)" << sample.size << R"(,"mp4_sync":)" << sample.sync
              << R"(,"decode_time":)" << sample.decode_time << R"(,"duration":)" << sample.duration
              << R"(,"timescale":)" << timescale;
}

auto assemble_ac4(Ac4Assembler& assembler, const Ac4Inspection& info, Bytes data,
                  std::uint64_t offset, std::uint64_t file_offset) {
    auto result = assembler.push(info, data, offset);
    if (!result.error.empty()) fail(file_offset, result.error);
    return std::move(result.completed);
}

void visit_ac4_samples(const ac4::Mp4Track& track, const ac4::ReadAt& read, bool detailed, auto consume) {
    std::vector<std::uint8_t> data;
    for (const auto& sample : track.samples) {
        Ac4Inspection info;
        const auto result = ac4::read_sample(track, sample, read, data, info, detailed);
        if (result.status != ac4::Mp4Result::Status::ok) fail(result.error_offset, result.message);
        consume(sample, info, data);
    }
}

// A v1 sample entry can list only a subset of the TOC. Report its
// original ordinals once, including gaps left by unknown record versions.
void ac4_catalogue(const ac4::Mp4Config& config, const Ac4Inspection& info) {
    std::cout << R"(,"dsi_version":)" << config.dsi_version;
    if (!config.dsi_version) return;
    auto programs = config.v1_programs;
    std::ranges::sort(programs, {}, &ac4::Mp4Config::Presentation::index);
    std::cout << R"(,"dsi_presentations":)" << config.presentations << R"(,"dsi_programs":)";
    streams::list(programs, [&](const auto& p) {
        std::cout << R"({"index":)" << p.index << R"(,"version":)" << p.version
                  << R"(,"enabled":)" << p.enabled;
        streams::field("id", p.id);
        const auto match = ac4::select_presentation(config, info, p.index, {});
        if (match.error.empty()) std::cout << R"(,"toc_index":)" << match.index;
        std::cout << '}';
    });
}

void inspect_ac4_track(const ac4::Mp4Track& track, const ac4::ReadAt& read, bool detailed, unsigned) {
    std::uint64_t offset{};
    ac4::FrameClock clock;
    mp4::AudioClock media;
    Ac4Assembler assembler;
    visit_ac4_samples(track, read, detailed, [&](const auto& sample, const Ac4Inspection& info, Bytes data) {
        std::vector<Ac4Assembled> completed;
        if (detailed) completed = assemble_ac4(assembler, info, data, offset, sample.offset);
        sample_header(sample, offset, track.timescale);
        const auto samples = streams::ac4_header(info.frame, clock);
        std::cout << R"(,"clock_delta_ticks":)" << media.advance(sample, track.timescale, info.frame.sample_rate, samples);
        if (detailed) {
            if (offset == 0) ac4_catalogue(track.entries.front(), info);
            streams::directory(info, completed);
        }
        std::cout << R"(,"bytes":)" << data.size() << "}\n";
        offset += data.size();
    });
    if (const auto error = assembler.finish(); !error.empty()) {
        const auto& last = track.samples.back();
        fail(last.offset + last.size, error);
    }
}

void print_packet(const MhasPacket& packet) {
    std::cout << R"(,"type":)" << packet.type << R"(,"label":)" << packet.label
              << R"(,"header_bytes":)" << packet.header_bytes;
}

void compare_mpegh_clock(mp4::AudioClock& clock, const mpegh::Mp4Sample& sample, unsigned timescale,
                         const MpeghEvent& frame) {
    if (const auto& t = frame.timing)
        std::cout << R"(,"clock_delta_ticks":)" << clock.advance(sample, timescale, t->sample_rate, t->samples);
    else
        clock = {};
}

using MetadataInspection = std::optional<MpeghMetadataAssembler>;

// Validate before starting the JSON row. MHAS offsets refer to packet
// headers; a bare mha1 sample starts directly with the frame payload.
std::optional<MpeghMetadataResult> assemble_metadata(MetadataInspection& inspector, std::uint64_t label,
                                                    Bytes payload, const MpeghEvent& event, bool frame,
                                                    std::uint64_t file_offset) {
    if (!inspector) return {};
    if (event.config) {
#ifdef OOA_HAVE_MPEGH_FD
        const auto error = inspector->configure(label, *event.config, payload, mpegh::make_fd_prefix);
#else
        const auto error = inspector->configure(label, *event.config, payload);
#endif
        if (!error.empty()) fail(file_offset, error);
    }
    if (!frame) return {};
    auto result = inspector->frame(label, payload, event);
    if (!result.error.empty()) fail(file_offset, result.error);
    return result;
}

void finish_metadata(const MetadataInspection& inspector, std::uint64_t end) {
    if (!inspector) return;
    if (const auto error = inspector->finish(); !error.empty()) fail(end, error);
}

void inspect_mha1(const mpegh::Mp4Track& track, const mpegh::ReadAt& read, MetadataInspection& inspector) {
    const auto& entry = track.entries.front();
    std::vector<std::uint8_t> bytes(entry.raw_config_bytes);
    if (!read(entry.config_file_offset, bytes)) fail(entry.config_file_offset, "cannot read mhaC");
    const auto config = inspect_mpegh_config(bytes);
    if (!config.error.empty()) fail(entry.config_file_offset, config.error);
    if (config.config->profile_level != entry.profile_level)
        fail(entry.config_file_offset, "mhaC profile differs from decoder configuration");
    assemble_metadata(inspector, 0, bytes, config, false, entry.config_file_offset);
    std::uint64_t offset{};
    mp4::AudioClock clock;
    for (const auto& sample : track.samples) {
        bytes.resize(sample.size);
        if (!read(sample.offset, bytes)) fail(sample.offset, "cannot read mha1 sample");
        const auto frame = inspect_mpegh_frame(bytes, *config.config);
        if (!frame.error.empty()) fail(sample.offset, frame.error);
        if (sample.sync && (!frame.independent || !frame.preroll))
            fail(sample.offset, "expected independent mha1 sync sample with AudioPreRoll");
        const auto metadata = assemble_metadata(inspector, 0, bytes, frame, true, sample.offset);
        sample_header(sample, offset, track.timescale);
        std::cout << R"(,"sample_entry":"mha1","config_file_offset":)" << entry.config_file_offset;
        streams::field("mhac_profile_level", entry.profile_level);
        streams::field("mhac_reference_layout", entry.reference_layout);
        if (!offset) streams::describe(config, false);
        streams::describe(frame, true);
        streams::metadata(metadata);
        compare_mpegh_clock(clock, sample, track.timescale, frame);
        std::cout << R"(,"bytes":)" << sample.size << "}\n";
        offset += sample.size;
    }
}

void visit_mhm1_samples(const mpegh::Mp4Track& track, const mpegh::ReadAt& read, bool extract_earcons, auto visit) {
    mpegh::SampleReader reader(extract_earcons);
    std::uint64_t offset{};
    for (const auto& sample : track.samples) {
        const auto result = reader.read_sample(sample, read, offset);
        if (result.status != mpegh::Mp4Result::Status::ok) fail(result.error_offset, result.message);
        visit(sample, reader, offset);
        offset += sample.size;
    }
    if (const auto error = reader.finish(); !error.empty()) {
        const auto& last = track.samples.back();
        fail(last.offset + last.size, error);
    }
}

void inspect_mpegh_track(const mpegh::Mp4Track& track, const mpegh::ReadAt& read, bool detailed,
                         MetadataInspection& inspector) {
    if (track.entries.front().raw_config_bytes) {
        if (!detailed) throw std::runtime_error("mha1 contains bare frames, use inspect mpegh");
        return inspect_mha1(track, read, inspector);
    }
    mp4::AudioClock clock;
    visit_mhm1_samples(track, read, false, [&](const auto& sample, const auto& reader, std::uint64_t offset) {
        for (const auto& item : reader.packets) {
            const auto pos = sample.offset + (item.offset - offset);
            const auto metadata = assemble_metadata(inspector, item.packet.label, item.packet.payload,
                                                    item.event, item.packet.type == 2, pos);
            sample_header(sample, item.offset, track.timescale);
            std::cout << R"(,"packet_file_offset":)" << pos;
            streams::field("mhac_profile_level", track.entries.front().profile_level);
            streams::field("mhac_reference_layout", track.entries.front().reference_layout);
            print_packet(item.packet);
            if (detailed) {
                streams::describe(item.packet, item.event);
                streams::metadata(metadata);
                if (item.packet.type == 2) compare_mpegh_clock(clock, sample, track.timescale, item.event);
            }
            std::cout << R"(,"bytes":)" << item.packet.header_bytes + item.packet.payload.size() << "}\n";
        }
    });
}

void visit_movie(const char* path, unsigned stream, bool detailed, auto index, auto matches, auto visit_track) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0) throw std::runtime_error("cannot open input");
    const auto read = [&](std::uint64_t pos, std::span<std::uint8_t> bytes) {
        file.seekg(static_cast<std::streamoff>(pos));
        return bool(file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
    };
    const auto movie = index(size, read);
    if (movie.status != decltype(movie.status)::ok) fail(movie.error_offset, movie.message);
    for (const auto& track : movie.tracks) {
        if (track.index != stream) continue;
        if (track.samples.empty()) throw std::runtime_error("empty audio track");
        visit_track(track, read, detailed, movie.movie_timescale);
        return;
    }
    for (const auto& entry : movie.all_tracks)
        if (entry.index == stream && entry.*matches) fail(entry.error_offset, entry.message);
    throw std::runtime_error("expected a track of the selected audio format");
}

void inspect(Input& input, std::string_view format, MetadataInspection& inspector) {
    DtsUhdProbe uhd;
    MpeghStream mpegh;
    ac4::FrameClock clock;
    Ac4Assembler assembler;
    dts::ExssStatics statics;
    LbrInitializations initializations{};
    while (input.next()) {
        std::size_t bytes{};
        if (format == "dts") {
            auto au = input.parse([&](Bytes b, bool end) { return dts::inspect_exss_chain(b, end, statics); });
            bytes = au.consumed_bytes;
            if (au.hd.multiple_assets()) {
                const auto exss = input.view().subspan(au.exss_offset, au.hd.byte_count);
                for (auto& asset : std::span(au.hd.assets).first(au.hd.asset_count))
                    if (const auto error = dts::inspect_components(asset, exss); !error.empty())
                        fail(input.offset + au.exss_offset + asset.byte_offset, error);
            }
            std::cout << R"({"offset":)" << input.offset;
            print_dts(au, input.view().first(bytes), initializations);
        } else if (format == "dts-uhd") {
            const auto frame = input.parse([&](Bytes b, bool end) { return uhd.probe_frame(b, end); }).frame;
            bytes = frame.frame_bytes;
            std::cout << R"({"offset":)" << input.offset << R"(,"sync":)" << frame.sync_frame
                      << R"(,"sample_rate":)" << frame.sample_rate << R"(,"samples":)" << frame.samples
                      << R"(,"ftoc_bytes":)" << frame.ftoc_bytes << R"(,"metadata_bytes":)" << frame.metadata_bytes
                      << R"(,"audio_bytes":)" << frame.audio_bytes;
            print_uhd_time_code(frame.time_code);
        } else if (format == "ac4" || format == "ac4-toc") {
            Ac4Inspection info;
            if (format == "ac4-toc") info = input.parse(inspect_ac4_frame);
            else info.frame = input.parse(probe_ac4_frame).frame;
            bytes = info.frame.byte_count;
            std::vector<Ac4Assembled> completed;
            if (format == "ac4-toc")
                completed = assemble_ac4(assembler, info, input.view().first(bytes), input.offset, input.offset);
            std::cout << R"({"offset":)" << input.offset;
            streams::ac4_header(info.frame, clock);
            if (format == "ac4-toc") streams::directory(info, completed);
        } else if (format == "mhas" || format == "mpegh") {
            const auto packet = input.parse(probe_mhas_packet).packet;
            bytes = packet.header_bytes + packet.payload.size();
            MpeghEvent event;
            if (format == "mpegh") {
                event = mpegh.push(packet, input.offset);
                if (!event.error.empty()) fail(input.offset, event.error);
            }
            const auto metadata = assemble_metadata(inspector, packet.label, packet.payload, event,
                                                    packet.type == 2, input.offset);
            std::cout << R"({"offset":)" << input.offset;
            print_packet(packet);
            if (format == "mpegh") streams::describe(packet, event);
            streams::metadata(metadata);
        } else throw std::runtime_error("unknown inspection format");
        std::cout << R"(,"bytes":)" << bytes << "}\n";
        input.advance(bytes);
    }
    if (format == "ac4-toc") {
        if (const auto error = assembler.finish(); !error.empty()) fail(input.offset, error);
    } else if (format == "mpegh") {
        if (const auto error = mpegh.finish(); !error.empty()) fail(input.offset, error);
        finish_metadata(inspector, input.offset);
    }
}

// A six-block primary may still be followed by dependent or secondary frames.
std::size_t ac3_unit(Input& input, bool enhanced) {
    unsigned blocks{};
    std::size_t size{};
    for (;;) {
        const auto next = input.peek(size + 8).subspan(size);
        if (next.empty()) return size;
        const auto result = parse_eac3_syncframe_header(next);
        if (result.error != Eac3Error::none) fail(input.offset + size, "invalid AC-3 or E-AC-3 header");
        const auto& h = result.header;
        if ((h.stream_type == Eac3StreamType::ac3_core) == enhanced)
            fail(input.offset + size, "unexpected AC-3 or E-AC-3 format");
        if (h.stream_type != Eac3StreamType::dependent && h.substream_id == 0) {
            if (blocks == 6) return size;
            blocks += h.audio_blocks;
            if (blocks > 6) fail(input.offset + size, "inconsistent E-AC-3 blocks");
        }
        size += h.frame_bytes;
        if (size > 24576) fail(input.offset, "E-AC-3 payload exceeds one carrier period");
        if (input.peek(size).size() < size) fail(input.offset + size - h.frame_bytes, "truncated syncframe");
        if (!enhanced) return size;
    }
}

void pack(Input& input, std::FILE* output, std::string_view format, std::ostream& summary,
          std::uint16_t chunk_frames, std::optional<iec::UhdSequence> uhd, std::optional<unsigned> presentation) {
    std::uint32_t type{};
    if (format == "ac3" || format == "eac3") type = OOA_TRANSPORT_AC3;
    else if (format == "dts") type = OOA_TRANSPORT_DTS_CORE;
    else if (format == "dts-hd") type = OOA_TRANSPORT_DTS_HD;
    else if (format == "dts-hd-2ch") type = OOA_TRANSPORT_DTS_HD_2CH;
    else if (format == "truehd") type = OOA_TRANSPORT_TRUEHD_MAT;
    else if (!uhd && !presentation) throw std::runtime_error("unknown transport format");

    ooa_transport_api_v1 api{};
    ooa_transport* handle{};
    const unsigned minor = uhd && uhd->fefe ? 5 : presentation ? 4 : uhd ? 3 :
                           type == OOA_TRANSPORT_DTS_HD_2CH ? 2 : chunk_frames ? 1 : 0;
    if (ooa_transport_get_api(1, minor, sizeof(api), &api) != OOA_TRANSPORT_OK)
        throw std::runtime_error("transport ABI unavailable");
    const auto opened = presentation ? api.create_dts_compatible(*presentation, &handle)
                      : uhd ? (uhd->fefe ? api.create_dts_uhd_fefe : api.create_dts_uhd)(
                                       uhd->channels, uhd->count, uhd->delay_factor, &handle)
                            : api.create(type, &handle);
    if (opened != OOA_TRANSPORT_OK) throw std::runtime_error("could not open the transport worker");
    const std::unique_ptr<ooa_transport, decltype(api.destroy)> owner(handle, api.destroy);
    const auto source_start = input.offset; // The transport worker counts only AU bytes.
    std::uint64_t units{}, bursts{}, total{}, reads{}, delivered{};
    std::uint32_t rate{};
    std::uint16_t channels{};
    std::vector<std::uint8_t> chunk;
    if (chunk_frames && api.prepare_output(handle, uhd ? uhd->count : 3) != OOA_TRANSPORT_OK)
        throw std::runtime_error("could not prepare the carrier queue");
    const auto drain = [&] {
        if (chunk.empty()) chunk.resize(chunk_frames * channels * 2u);
        ooa_transport_delivery part{};
        const auto status = api.read_output(handle, chunk.data(), static_cast<std::uint32_t>(chunk.size()), &part);
        if (status == OOA_TRANSPORT_END) return false;
        if (status != OOA_TRANSPORT_OK || part.first_carrier_frame != delivered)
            fail(input.offset, "carrier delivery failed");
        write_bytes(output, chunk.data(), part.byte_count);
        delivered += part.carrier_frames;
        ++reads;
        return true;
    };
    auto emit = [&](auto submit, auto& result) {
        ooa_transport_status status;
        do {
            status = submit();
            if (status == OOA_TRANSPORT_OUTPUT_FULL) drain();
        } while (status == OOA_TRANSPORT_OUTPUT_FULL);
        if (status == OOA_TRANSPORT_REJECTED)
            fail(source_start + input.truehd.companion_bytes() + result.error_offset, result.error);
        if (status != OOA_TRANSPORT_OK) fail(input.offset, "transport worker failed");
        for (unsigned i = 0; i < result.burst_count; ++i) {
            const auto& burst = result.bursts[i];
            rate = burst.carrier_rate_hz;
            channels = burst.carrier_channels;
            if (!chunk_frames) write_bytes(output, burst.bytes, burst.byte_count);
            total += burst.byte_count;
            ++bursts;
        }
    };
    ooa_transport_result result{};
    ooa_transport_sequence sequence{};
    dts::UhdFramer framer;
    dts::ExssStatics statics;
    while (input.next()) {
        std::uint32_t size{};
        if (type == OOA_TRANSPORT_TRUEHD_MAT) {
            const auto unit = input.truehd.unit(input.offset, [&](std::size_t n) { return input.peek(n); });
            if (unit.companion_bytes) input.advance(unit.companion_bytes);
            size = static_cast<std::uint32_t>(unit.audio.size());
        } else if (type == OOA_TRANSPORT_AC3) {
            size = ac3_unit(input, format == "eac3");
        } else if (uhd) {
            size = static_cast<std::uint32_t>(input.uhd_size(framer));
        } else {
            // Compatible Core extraction selects a programme across the
            // whole ExSS chain. Type IV still carries a single ExSS 0.
            size = static_cast<std::uint32_t>(input.parse([&](Bytes b, bool end) {
                return presentation ? dts::inspect_exss_chain(b, end, statics)
                                    : dts::inspect_hd_transport(b, end, statics.layers[0]);
            }).consumed_bytes);
        }
        if (uhd) emit([&] { return api.push_sequence(handle, input.view().data(), size, &sequence); }, sequence);
        else emit([&] { return api.push(handle, input.view().data(), size, &result); }, result);
        input.advance(size);
        ++units;
    }
    emit([&] { return api.finish(handle, &result); }, result);
    if (chunk_frames && bursts) {
        while (drain()) {}
        if (delivered * channels * 2 != total) fail(input.offset, "incomplete carrier delivery");
    }
    summary << R"({"format":")" << (presentation ? "dts" : format)
              << R"(","access_units":)" << units << R"(,"bursts":)" << bursts
              << R"(,"carrier_rate_hz":)" << rate << R"(,"carrier_channels":)" << channels
              << R"(,"bytes":)" << total;
    if (input.truehd.interleaved())
        summary << R"(,"companion_frames":)" << input.truehd.companion_frames()
                << R"(,"companion_bytes":)" << input.truehd.companion_bytes();
    if (presentation) summary << R"(,"core_presentation":)" << *presentation;
    if (uhd) {
        summary << R"(,"bursts_per_au":)" << uhd->count << R"(,"delay_factor":)" << uhd->delay_factor;
        if (uhd->fefe) summary << R"(,"uhd_payload":"fefe")";
    }
    if (chunk_frames)
        summary << R"(,"chunk_frames":)" << chunk_frames << R"(,"output_reads":)" << reads
                << R"(,"carrier_frames":)" << delivered;
    summary << "}\n";
}

const char* dts_iv_mapping(std::uint32_t mapping) {
    switch (mapping) {
    case OOA_TRANSPORT_DTS_IV_HD: return "hd";
    case OOA_TRANSPORT_DTS_IV_RAW: return "raw";
    case OOA_TRANSPORT_DTS_IV_FEFE: return "fefe";
    default: throw std::runtime_error("unknown DTS type IV mapping");
    }
}

bool next_capture_block(std::istream& input, std::uint64_t offset, ooa_transport_delivery& block) {
    char line[256];
    while (input.getline(line, sizeof(line))) {
        // gcount includes the newline when present. Keep embedded NULs
        // visible to the decimal parser instead of truncating the row.
        const auto length = input.gcount() - (input.eof() ? 0 : 1);
        std::string_view text(line, static_cast<std::size_t>(length));
        const auto trim = [&] {
            text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t\r\v\f")));
        };
        trim();
        if (text.empty()) continue;
        const auto field = [&](auto& value) {
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc{}) fail(offset, "expected four unsigned numbers in clock row");
            text.remove_prefix(end - text.data());
            trim();
        };
        field(block.first_carrier_frame);
        field(block.carrier_rate_hz);
        field(block.carrier_channels);
        field(block.carrier_frames);
        if (!text.empty()) fail(offset, "extra data in clock row");
        if (block.carrier_channels != 2 && block.carrier_channels != 8)
            fail(offset, "unsupported carrier channel count in clock row");
        if (!block.carrier_frames || block.carrier_frames > UINT32_MAX / (2 * block.carrier_channels) ||
            block.first_carrier_frame > UINT64_MAX - block.carrier_frames)
            fail(offset, "invalid frame extent in clock row");
        return true;
    }
    if (input.bad() || !input.eof()) fail(offset, "clock read failed or row too long");
    return false;
}

void unpack_iec(const char* path, std::FILE* output, std::string_view format, bool resync, const char* clock_path) {
    ooa_transport_api_v1 api{};
    const bool dts = format == "dts-iv";
    const auto minor = !dts ? 10u : clock_path ? 8u : resync ? 7u : 6u;
    if (ooa_transport_get_api(1, minor, sizeof(api), &api) != OOA_TRANSPORT_OK)
        throw std::runtime_error("IEC input requires transport ABI 1." + std::to_string(minor));
    ooa_transport_receiver* handle{};
    const auto type = format == "ac3" ? OOA_TRANSPORT_IEC_AC3 :
                      format == "eac3" ? OOA_TRANSPORT_IEC_EAC3 : OOA_TRANSPORT_IEC_TRUEHD;
    if ((dts ? api.create_dts_receiver(&handle) : api.create_period_receiver(type, &handle)) != OOA_TRANSPORT_OK)
        throw std::runtime_error("could not open the IEC receiver");
    const std::unique_ptr<ooa_transport_receiver, decltype(api.destroy_receiver)> owner(handle, api.destroy_receiver);

    std::ifstream clock;
    if (clock_path) {
        clock.open(clock_path, std::ios::binary);
        if (!clock) throw std::runtime_error("cannot open capture clock");
    }
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(nullptr, std::fclose);
    if (std::string_view(path) != "-") {
        file.reset(std::fopen(path, "rb"));
        if (!file) throw std::runtime_error("cannot open input");
    }
    // Read available pipe data without waiting for a full block or EOF.
    std::uint8_t buffer[32768];
#ifdef _WIN32
    const int fd = _fileno(file ? file.get() : stdin);
    if (!file && _setmode(fd, _O_BINARY) == -1) throw std::runtime_error("cannot set stdin to binary mode");
    const auto read_chunk = [&](void* dst, unsigned size) { return _read(fd, dst, size); };
#else
    const int fd = fileno(file ? file.get() : stdin);
    const auto read_chunk = [&](void* dst, unsigned size) { return ::read(fd, dst, size); };
#endif
    std::uint64_t index{}, offset{}, units{};
    const bool search = resync || clock_path;
    ooa_transport_delivery block{};
    unsigned remaining{}, stride = 1;
    Bytes pending, partial;
    bool eof = false, poll = false;
    for (;;) {
        // Replay can emit buffered AUs without consuming the current
        // offer. After EOF keep offering zero bytes until the final report.
        if (pending.empty() && !eof && !poll) {
            if (clock_path && !remaining && next_capture_block(clock, offset, block)) {
                stride = 2 * block.carrier_channels;
                remaining = stride * block.carrier_frames;
            }
            // A pipe can split an interleaved frame at any byte. Offer
            // complete frames immediately, retaining only the partial tail.
            if (!partial.empty()) std::memmove(buffer, partial.data(), partial.size());
            const auto capacity = remaining ? std::min<unsigned>(remaining, sizeof(buffer)) : sizeof(buffer);
            const auto got = read_chunk(buffer + partial.size(), static_cast<unsigned>(capacity - partial.size()));
            if (got < 0) {
                if (errno == EINTR) continue;
                fail(offset + partial.size(), "read failed");
            }
            eof = got == 0;
            if (eof && remaining) fail(offset + partial.size(), "input ends before the capture clock");
            if (clock_path && !remaining && !eof) fail(offset, "input exceeds the capture clock");
            const Bytes data(buffer, partial.size() + static_cast<std::size_t>(got));
            partial = data.last(data.size() % stride);
            pending = data.first(data.size() - partial.size());
            if (pending.empty() && !eof) continue;
        }
        ooa_transport_timed_unit timed{};
        auto& result = timed.sync;
        auto& unit = result.unit;
        const auto* bytes = eof ? nullptr : poll ? buffer : pending.data();
        const auto size = static_cast<std::uint32_t>(pending.size());
        block.byte_count = size;
        block.carrier_frames = size / stride;
        ooa_transport_received_period period{};
        ooa_transport_status status;
        if (dts) {
            status = clock_path ? api.receive_dts_timed(handle, bytes, size ? &block : nullptr, &timed)
                   : resync ? api.receive_dts_sync(handle, bytes, size, &result)
                            : api.receive_dts(handle, bytes, size, &unit);
        } else {
            status = clock_path ? api.receive_period_timed(handle, bytes, size ? &block : nullptr, &period)
                   : resync ? api.receive_period_sync(handle, bytes, size, &period)
                            : api.receive_period(handle, bytes, size, &period);
        }
        if (status == OOA_TRANSPORT_END) {
            if (dts && unit.pause_carrier_frames)
                std::cout << R"({"type":"trailing_pause","pause_carrier_frames":)" << unit.pause_carrier_frames
                          << R"(,"first_gap_samples":)" << unit.first_gap_samples << '}' << std::endl;
            if (!dts && period.pause_carrier_frames)
                std::cout << R"({"type":"trailing_pause","pause_carrier_frames":)" << period.pause_carrier_frames
                          << R"(,"first_gap_length":)" << period.first_gap_samples
                          << R"(,"stop":)" << (period.stop ? "true" : "false") << '}' << std::endl;
            const auto discarded = dts ? result.discarded_bytes : period.discarded_bytes;
            const auto missing = dts ? timed.missing_carrier_frames : period.missing_carrier_frames;
            if (search && (discarded || missing || period.abandoned_bytes)) {
                std::cout << R"({"type":"trailing_discard","discarded_bytes":)" << discarded;
                if (period.abandoned_bytes) std::cout << R"(,"abandoned_bytes":)" << period.abandoned_bytes;
                if (clock_path) std::cout << R"(,"missing_carrier_frames":)" << missing;
                std::cout << '}' << std::endl;
            }
            if (!std::cout) throw std::runtime_error("cannot write IEC end report");
            return;
        }
        if (status == OOA_TRANSPORT_REJECTED)
            fail(dts ? unit.byte_offset : period.byte_offset, dts ? unit.error : period.error);
        if (clock_path && status == OOA_TRANSPORT_INVALID_ARGUMENT)
            fail(offset, "overlapping capture blocks or changed carrier format");
        if (status != OOA_TRANSPORT_OK && status != OOA_TRANSPORT_NEED_INPUT) fail(offset, "IEC receiver failed");
        const auto consumed = dts ? unit.consumed_bytes : period.consumed_bytes;
        pending = pending.subspan(consumed);
        offset += consumed;
        if (clock_path) {
            remaining -= consumed;
            block.first_carrier_frame += consumed / stride;
        }
        poll = search && status == OOA_TRANSPORT_OK && pending.empty() && !eof;
        if (status == OOA_TRANSPORT_NEED_INPUT) continue;

        const auto count = dts ? unit.byte_count : period.byte_count;
        if (count) write_bytes(output, dts ? unit.bytes : period.bytes, count);
        if (std::fflush(output)) fail(dts ? unit.byte_offset : period.byte_offset, "cannot flush compressed output");
        if (!dts) {
            const auto& desc = period.info.period;
            std::cout << R"({"type":"period","period":)" << index++
                      << R"(,"segment_index":)" << period.segment_index
                      << R"(,"byte_offset":)" << period.byte_offset << R"(,"byte_count":)" << count
                      << R"(,"first_au":)" << units << R"(,"access_units":)" << period.access_units
                      << R"(,"first_carrier_frame":)" << desc.first_carrier_frame;
            if (period.abandoned_bytes) std::cout << R"(,"abandoned_bytes":)" << period.abandoned_bytes;
            if (period.acquisition_skip) std::cout << R"(,"acquisition_skip":)" << period.acquisition_skip;
            if (!search)
                std::cout << R"(,"capture_first_carrier_frame":)" << period.byte_offset / (2 * desc.carrier_channels);
            else
                std::cout << R"(,"discarded_bytes":)" << period.discarded_bytes;
            if (clock_path)
                std::cout << R"(,"capture_first_carrier_frame":)" << period.capture_first_carrier_frame
                          << R"(,"missing_carrier_frames":)" << period.missing_carrier_frames;
            std::cout << R"(,"carrier_rate_hz":)" << desc.carrier_rate_hz
                      << R"(,"carrier_channels":)" << desc.carrier_channels
                      << R"(,"carrier_frames":)" << desc.carrier_frames
                      << R"(,"source_rate_hz":)" << desc.source_rate_hz
                      << R"(,"pause_carrier_frames":)" << period.pause_carrier_frames
                      << R"(,"first_gap_length":)" << period.first_gap_samples
                      << R"(,"stop":)" << (period.stop ? "true" : "false") << '}' << std::endl;
            if (!std::cout) throw std::runtime_error("cannot write IEC period report");
            units += period.access_units;
            continue;
        }
        std::cout << R"({"type":"au","au":)" << index++
                  << R"(,"mapping":")" << dts_iv_mapping(unit.mapping) << '"'
                  << R"(,"byte_offset":)" << unit.byte_offset << R"(,"byte_count":)" << unit.byte_count
                  << R"(,"first_carrier_frame":)" << unit.first_carrier_frame
                  << R"(,"pause_carrier_frames":)" << unit.pause_carrier_frames
                  << R"(,"first_gap_samples":)" << unit.first_gap_samples
                  << R"(,"carrier_rate_hz":)" << unit.carrier_rate_hz
                  << R"(,"carrier_channels":)" << unit.carrier_channels
                  << R"(,"carrier_frames":)" << unit.carrier_frames
                  << R"(,"bursts_per_au":)" << unit.bursts_per_au
                  << R"(,"delay_factor":)" << unit.delay_factor
                  << R"(,"nominal_delay_frames":)" << unit.nominal_delay_frames;
        if (search)
            std::cout << R"(,"segment_index":)" << result.segment_index
                      << R"(,"discarded_bytes":)" << result.discarded_bytes;
        if (clock_path)
            std::cout << R"(,"capture_first_carrier_frame":)" << timed.capture_first_carrier_frame
                      << R"(,"missing_carrier_frames":)" << timed.missing_carrier_frames;
        std::cout << '}' << std::endl;
        if (!std::cout) throw std::runtime_error("cannot write DTS access unit report");
    }
}

template<class Sample>
void to_little_endian(std::span<Sample> samples) {
    if constexpr (std::endian::native == std::endian::big) {
        auto data = std::as_writable_bytes(samples);
        for (std::size_t i = 0; i < data.size(); i += sizeof(Sample))
            std::reverse(data.begin() + i, data.begin() + i + sizeof(Sample));
    }
}

template<class Sample>
void write_little_endian(std::FILE* output, std::span<Sample> samples) {
    to_little_endian(samples);
    write_bytes(output, samples.data(), samples.size_bytes());
}

void write_pcm(std::FILE* output, std::span<float> samples) {
    static_assert(sizeof(float) == 4);
    write_little_endian(output, samples);
}

template<class Sample>
void seek_pcm(std::FILE* output, std::uint64_t frame, unsigned channels) {
    const auto stride = channels * sizeof(Sample);
    if (frame > INT64_MAX / stride) throw std::runtime_error("PCM timeline exceeds output file limits");
    const auto pos = static_cast<std::int64_t>(frame * stride);
#ifdef _WIN32
    const auto error = _fseeki64(output, pos, SEEK_SET);
#else
    const auto error = fseeko(output, pos, SEEK_SET);
#endif
    if (error) throw std::runtime_error("cannot seek in PCM output");
}

#if defined(OOA_HAVE_AC4_ASF) || defined(OOA_HAVE_MPEGH_FD) || defined(OOA_HAVE_DTS_ACE)
// Apply edits to complete output intervals only. Filter lookahead may
// deliver a block one AU late, and one source block may be used repeatedly.
struct PcmExport {
    std::FILE* output;
    std::uint64_t preroll;
    std::optional<mp4::PcmEdits> edits{};
    std::uint64_t units{}, frames{}, media_units{};

    void emit(std::span<float> pcm, unsigned channels) {
        emit(pcm, channels, [](auto, auto) {});
    }

    void emit(std::span<float> pcm, unsigned channels, auto wrote) {
        if (++units <= preroll || pcm.empty()) return;
        const auto count = static_cast<unsigned>(pcm.size() / channels);
        if (!edits) {
            ++media_units;
            wrote(frames, count);
            frames += count;
            write_pcm(output, pcm);
            return;
        }
        to_little_endian(pcm);
        bool used = false;
        edits->write(count, [&](std::uint64_t destination, std::size_t first, std::size_t n) {
            if (destination != frames) seek_pcm<float>(output, destination, channels);
            write_bytes(output, pcm.data() + first * channels, n * channels * sizeof(float));
            wrote(destination, n);
            frames = destination + n;
            used = true;
        });
        media_units += used;
    }

    void finish_movie(unsigned channels, std::ostream& summary) {
        if (edits) {
            frames = edits->finish();
            if (edits->trailing()) {
                // A seek over a gap extends the file on the next write.
                seek_pcm<float>(output, frames - 1, channels);
                const std::vector<float> silence(channels);
                write_bytes(output, silence.data(), channels * sizeof(float));
            }
        }
        summary << R"(,"timeline":"movie","decoded_access_units":)" << units
                << R"(,"empty_edit_frames":)" << (edits ? edits->silence() : 0);
    }

    void finish(unsigned channels, bool movie_time, std::ostream& summary) {
        if (movie_time) finish_movie(channels, summary);
        if (!frames) throw std::runtime_error("no audio after preroll or trimming");
        summary << R"(,"preroll":)" << preroll << R"(,"access_units":)" << media_units
                << R"(,"frames":)" << frames << "}\n";
    }
};
#endif

#ifdef OOA_HAVE_AC4_ASF
enum class Ac4Assignment { dynamic, declared, distributed };

bool ac4_main_format(std::string_view format) {
    return format == "ac4-ajoc-main" || format == "ac4-main";
}

// Edits can repeat or reorder the same source. Keep a range only where
// the assignment changes or where the movie leaves a gap between writes.
struct Ac4Assignments {
    struct Sources {
        unsigned groups{}, direct{};
        std::uint64_t channel_mask{};
        bool operator==(const Sources&) const = default;
    };
    struct Range {
        std::uint64_t end;
        std::vector<OamdSlot> slots;
        bool distribute_bed_channels;
        Sources sources;
    };
    std::map<std::uint64_t, Range> output;

    void record(std::uint64_t first, std::uint64_t count, const std::vector<OamdSlot>& slots, bool distribute,
                Sources sources) {
        if (slots.empty()) return;
        const auto same = [&](const Range& range) {
            return range.sources == sources && range.distribute_bed_channels == distribute && range.slots == slots;
        };
        auto after = output.lower_bound(first);
        auto end = first + count;
        // A reverse edit can place the following range before this one.
        if (after != output.end() && after->first == end && same(after->second)) {
            end = after->second.end;
            after = output.erase(after);
        }
        if (after != output.begin()) {
            auto& prev = std::prev(after)->second;
            if (prev.end == first && same(prev)) {
                prev.end = end;
                return;
            }
        }
        output.emplace_hint(after, first, Range{end, slots, distribute, sources});
    }

    void report(std::ostream& out, bool include_distribution, bool grouped) const {
        // Two identical L/R beds can exchange their channel and object
        // sources at a splice. Describe only the ranges actually exported.
        const auto describe = [&](const Range& range) {
            const auto& [groups, direct, mask] = range.sources;
            if (grouped) {
                const auto count = std::popcount(mask);
                out << R"(,"channel_signal_mask":)" << mask << R"(,"channel_signal_count":)" << count
                    << R"(,"object_signal_count":)" << range.slots.size() - count;
            }
            if (groups) out << R"(,"main_groups":)" << groups << R"(,"direct_object_count":)" << direct;
        };
        const bool varying = std::ranges::any_of(output, [&](const auto& item) {
            return item.second.sources != output.begin()->second.sources;
        });
        if (!varying && !output.empty()) describe(output.begin()->second);
        // TS 103 190-2 tables 64–66, in OamdSpeaker order.
        constexpr const char* names[]{"L", "R", "C", "LFE", "Ls", "Rs", "Lb", "Rb", "Tfl",
                                      "Tfr", "Tsl", "Tsr", "Tbl", "Tbr", "Lw", "Rw", "LFE2"};
        out << R"(,"slot_ranges":[)";
        for (const auto& [first, range] : output) {
            if (first != output.begin()->first) out << ',';
            out << R"({"first_frame":)" << first << R"(,"frames":)" << range.end - first;
            if (varying) describe(range);
            if (include_distribution)
                out << R"(,"distribute_bed_channels":)" << (range.distribute_bed_channels ? "true" : "false");
            out << R"(,"slots":[)";
            for (std::size_t i = 0; i < range.slots.size(); ++i) {
                if (i) out << ',';
                const auto& slot = range.slots[i];
                if (const auto* bed = std::get_if<OamdBedSlot>(&slot)) {
                    out << R"({"kind":"bed","speaker":")" << names[static_cast<unsigned>(bed->speaker)] << '"';
                    if (bed->instance) out << R"(,"instance":)" << bed->instance;
                    out << '}';
                } else if (const auto* isf = std::get_if<OamdIsfSlot>(&slot))
                    out << R"({"kind":"isf","format":)" << isf->format
                        << R"(,"ring":")" << "MULZ"[static_cast<unsigned>(isf->ring)]
                        << R"(","number":)" << isf->number << '}';
                else
                    out << R"({"kind":"dynamic","ordinal":)" << std::get<OamdDynamicSlot>(slot).ordinal << '}';
            }
            out << "]}";
        }
        out << ']';
    }
};

void decode_asf(const char* path, std::optional<unsigned> stream, std::FILE* output, std::string_view format,
                std::uint64_t preroll, bool movie_time, std::optional<unsigned> index,
                std::optional<unsigned> id, Ac4Assignment assignment, std::ostream& summary) {
    const bool bind_slots = assignment != Ac4Assignment::dynamic;
    const bool distributed = assignment == Ac4Assignment::distributed;
    std::uint64_t group_offset{}, transmissions{};
    const bool core = format == "ac4-ajoc-core", adaptive = format == "ac4-ajoc-adaptive";
    const bool qin = format == "ac4-ajoc-adaptive-core-qin";
    const bool adaptive_core = qin || format == "ac4-ajoc-adaptive-core";
    const bool main = ac4_main_format(format), grouped = format == "ac4-main";
    const bool wet = main || adaptive || format == "ac4-ajoc-wet";
    const bool reconstruct = wet || format == "ac4-ajoc-objects";
    const bool direct_qmf = format == "ac4-objects-qmf";
    const bool direct = direct_qmf || format == "ac4-objects";
    ac4::AsfDecoder decoder;
    decoder.set_allow_hfr(true);
    decoder.set_allow_direct_lfe(true);
    decoder.set_allow_direct_dual_lfe((direct || main) && bind_slots);
    decoder.set_allow_wide_objects(bind_slots && (direct || reconstruct));
    decoder.set_allow_distributed_beds(distributed);
    unsigned downmix_count{}, max_decorrelators{};
    unsigned min_downmix = std::numeric_limits<unsigned>::max(), max_downmix{};
    PcmExport sink{output, preroll};
    std::uint64_t drc_frames{}, dialogue_frames{}, emdf_payloads{};
    struct Pending {
        std::uint64_t offset;
        std::vector<OamdSlot> slots;
        bool distribute_bed_channels;
        Ac4Assignments::Sources sources;
    };
    std::deque<Pending> pending;
    Ac4Assignments assignments;
    const auto emit = [&](std::span<float> pcm) {
        sink.emit(pcm, decoder.channels(), [&](std::uint64_t first, std::uint64_t count) {
            const auto& source = pending.front();
            assignments.record(first, count, source.slots, source.distribute_bed_channels, source.sources);
        });
        pending.pop_front();
    };
    double min_level = std::numeric_limits<double>::infinity(), max_level = -min_level;
    const bool requested = index || id;
    unsigned first_index{}, first_count{};
    std::optional<unsigned> first_id;
    const auto consume = [&](const Ac4Inspection& info, Bytes data, std::uint64_t offset,
                             const ac4::Mp4Config* config = nullptr) {
        const auto choice = config ? ac4::select_presentation(*config, info, index, id, bind_slots && (direct || reconstruct))
                                   : ac4::select_presentation(info, index, id);
        if (!choice.error.empty()) fail(offset, choice.error);
        const ac4::AsfDecoder::Input input{info, data, choice.index, requested};
        if (!transmissions) {
            first_index = choice.index;
            first_count = info.frame.presentations;
            first_id = input.program().id;
        }
        if (!decoder.assembling()) group_offset = offset;
        ++transmissions;
        ac4::AsfDecoder::Result result;
        try {
            if (core) result = decoder.decode_ajoc_core(input);
#ifdef OOA_HAVE_AC4_AJOC
            else if (main) result = decoder.decode_main(input, grouped);
            else if (adaptive_core) result = decoder.decode_ajoc_adaptive_core(input, qin, bind_slots);
            else if (reconstruct) result = decoder.decode_ajoc_objects(input, wet, adaptive, bind_slots);
#endif
            else if (direct) result = decoder.decode_objects(input, bind_slots, direct_qmf, bind_slots);
            else result = decoder.decode(input);
        } catch (const ac4::PcmOverflow& error) {
            fail(error.origin == ac4::PcmOverflow::filter ? pending[error.preceding].offset : group_offset, error.message);
        }
        if (!result.error.empty()) fail(group_offset, result.error);
        if (decoder.assembling()) return;
        Ac4Assignments::Sources sources;
        if (core || adaptive_core || reconstruct) {
            downmix_count = 0;
            if (main) {
                sources.groups = static_cast<unsigned>(input.program().groups.size());
                sources.channel_mask = decoder.channel_signal_mask();
            }
            for (const auto group : input.program().groups)
                for (const auto& audio : info.groups[group].audio) {
                    if (audio.ajoc) downmix_count += audio.ajoc_downmix_count;
                    else sources.direct += audio.object_count;
                }
            min_downmix = std::min(min_downmix, downmix_count);
            max_downmix = std::max(max_downmix, downmix_count);
        }
        if (wet) max_decorrelators = std::max(max_decorrelators, result.decorrelators);
        pending.push_back({group_offset, std::move(result.slots), result.distribute_bed_channels, sources});
        min_level = std::min(min_level, result.input.dialnorm_dbfs);
        max_level = std::max(max_level, result.input.dialnorm_dbfs);
        drc_frames += result.input.drc;
        dialogue_frames += result.input.dialogue;
        emdf_payloads += result.input.emdf_payloads;
        if (!result.pcm.empty()) emit(result.pcm);
    };
    if (stream) {
        visit_movie(path, *stream, true, ac4::read_mp4, &ac4::Mp4Summary::ac4,
                    [&](const ac4::Mp4Track& track, const ac4::ReadAt& read, bool detailed, unsigned clock) {
            if (movie_time) {
                const auto available = ac4::movie_samples(track, read);
                if (!track.edits.empty()) sink.edits.emplace(track, clock, track.entries.front().sample_rate, available);
            }
            auto next_time = track.samples.front().decode_time;
            visit_ac4_samples(track, read, detailed, [&](const auto& sample, const auto& info, Bytes data) {
                if (sample.decode_time != next_time) fail(sample.offset, "discontinuous AC-4 decode time");
                next_time += sample.duration;
                consume(info, data, sample.offset, &track.entries.front());
            });
        });
    } else {
        Input input(path, "ac4", {});
        while (input.next()) {
            const auto info = input.parse(inspect_ac4_frame);
            consume(info, input.view().first(info.consumed_bytes), input.offset);
            input.advance(info.consumed_bytes);
        }
    }
    if (decoder.assembling()) fail(group_offset, "truncated AC-4 audio fragment sequence");
    try {
        for (auto tail = decoder.finish(); !tail.empty(); tail = decoder.finish()) {
            emit(tail);
        }
    } catch (const ac4::PcmOverflow& error) {
        fail(pending[error.preceding].offset, error.message);
    }
    if (direct || adaptive_core || reconstruct) {
        const auto profile = direct_qmf ? "ac4_direct_objects_qmf"
                            : direct ? "ac4_direct_objects_asf"
                            : grouped ? "ac4_main_groups"
                            : main ? "ac4_ajoc_main_objects"
                            : adaptive_core ? "ac4_ajoc_adaptive_core"
                            : adaptive ? "ac4_ajoc_adaptive_objects"
                            : wet ? "ac4_ajoc_wet_objects" : "ac4_ajoc_dry_objects";
        summary << R"({"profile":")" << profile << '"'
                << R"(,"channels":)" << decoder.channels()
                << R"(,"objects":)" << decoder.channels();
    } else if (decoder.channels() == 1)
        summary << R"({"profile":"ac4_mono_asf","channels":1,"speaker":"C")";
    else if (decoder.channels() == 2)
        summary << R"({"profile":"ac4_stereo_asf","channels":2,"speakers":["L","R"])";
    else {
        summary << R"({"profile":)" << (core ? R"("ac4_ajoc_core_asf")" : R"("ac4_surround_asf")")
                << R"(,"channels":)" << decoder.channels()
                << R"(,"speakers":["L","R","C","Ls","Rs")";
        if (decoder.channels() >= 7) {
            constexpr const char* pairs[]{R"(,"Lb","Rb")", R"(,"Lw","Rw")", R"(,"Tfl","Tfr")"};
            summary << pairs[(decoder.channel_mode() - 5) / 2];
        }
        if (decoder.channels() % 2 == 0) summary << R"(,"LFE")";
        summary << ']';
    }
    if (core || adaptive_core || reconstruct)
        summary << R"(,"ajoc_downmix_count":)" << downmix_count << R"(,"object_count":)" << decoder.object_count();
    if (main) summary << R"(,"group_gains_applied":true)";
    if (min_downmix < max_downmix)
        summary << R"(,"min_ajoc_downmix_count":)" << min_downmix << R"(,"max_ajoc_downmix_count":)" << max_downmix;
    if (bind_slots) assignments.report(summary, distributed, grouped);
    if (wet) summary << R"(,"max_decorrelators":)" << max_decorrelators;
    if (adaptive_core) summary << R"(,"downmix_order":"qin")";
    const bool dual_lfe = decoder.channel_mode() == ac4::AsfDecoder::object_dual_lfe_first;
    const auto lows = dual_lfe ? 2u : decoder.channel_mode() == ac4::AsfDecoder::object_lfe_first ? 1u : 0u;
    if (decoder.channels() > ac4::max_fullband_objects + lows) summary << R"(,"wide_objects":true)";
    if (lows) summary << R"(,"lfe_signal_index":0)";
    if (dual_lfe) summary << R"(,"lfe2_signal_index":1)";
    const auto stage = grouped ? "main_qmf" : main ? "ajoc_main_qmf" : direct_qmf ? "direct_qmf"
                     : adaptive_core ? "ajoc_core_qmf"
                     : wet ? "ajoc_wet_qmf" : reconstruct ? "ajoc_dry_qmf" : "imdct";
    if (requested)
        summary << R"(,"presentation_index":)" << first_index
                << R"(,"presentation_count":)" << first_count
                << R"(,"presentation_id":)" << (first_id ? std::to_string(*first_id) : "null");
    if (decoder.rate_fraction() > 1)
        summary << R"(,"rate_fraction":)" << decoder.rate_fraction()
                << R"(,"transmission_frames":)" << transmissions
                << R"(,"audio_frame_rate_index":)" << decoder.frame_rate_index();
    summary << R"(,"stage":")" << (decoder.frame_rate_index() == 13 ? "" : "resampled_") << stage << '"'
            << R"(,"frame_rate_index":)" << decoder.transmission_index()
            << R"(,"input_dialnorm_dbfs":{"min":)" << min_level << R"(,"max":)" << max_level << '}'
            << R"(,"input_metadata":{"drc_frames":)" << drc_frames << R"(,"dialogue_frames":)" << dialogue_frames
            << R"(,"emdf_payloads":)" << emdf_payloads << '}'
            << R"(,"sample_rate":)" << decoder.sample_rate();
    sink.finish(decoder.channels(), movie_time, summary);
}

constexpr std::string_view ac4_mix_modes[]{"main", "associated", "combined"};

using io::Ac4MixOptions;

void decode_ac4_mix(const char* path, std::FILE* output, std::uint64_t preroll,
                    const Ac4MixOptions& options, std::ostream& summary) try {
    PcmExport sink{output, preroll};
    const auto report = io::decode_ac4_mix_file(path, options, {
        [&](mp4::PcmTimeline plan) { sink.edits.emplace(std::move(plan)); },
        [&](const auto& info, std::span<float> pcm) { sink.emit(pcm, static_cast<unsigned>(info.speakers.size())); }
    });
    const auto channels = static_cast<unsigned>(report.speakers.size());
    summary << R"({"profile":"ac4_main_associated_asf","channels":)" << channels << R"(,"speakers":[)";
    constexpr const char* labels[]{"L", "R", "C", "Ls", "Rs", "LFE", "Lb", "Rb", "Lw", "Rw", "Tfl", "Tfr"};
    for (unsigned i = 0; i < channels; ++i)
        summary << (i ? ",\"" : "\"") << labels[static_cast<unsigned>(report.speakers[i])] << '"';
    summary << R"(],"main_group":)" << report.main_group << R"(,"associated_group":)" << report.associated_group
            << R"(,"associated_channels":)" << report.associated_channels
            << R"(,"associated_classifier":)" << (report.classifier ? std::to_string(*report.classifier) : "null")
            << R"(,"mix":")" << ac4_mix_modes[static_cast<unsigned>(options.mode)] << '"'
            << R"(,"mix_switches":)" << report.switches
            << R"(,"associated_gain_db":)";
    if (std::isinf(options.associated_gain_db)) summary << R"("-inf")";
    else summary << std::setprecision(17) << options.associated_gain_db;
    summary << R"(,"associated_metadata_frames":)" << report.associated_frames;
    if (options.index || options.id)
        summary << R"(,"presentation_selected":true,"presentation_index":)" << report.first_index
                << R"(,"presentation_count":)" << report.first_count
                << R"(,"presentation_id":)" << (report.first_id ? std::to_string(*report.first_id) : "null");
    summary << R"(,"stage":")" << (report.frame_rate_index == 13 ? "" : "resampled_") << R"(imdct")"
            << R"(,"frame_rate_index":)" << report.frame_rate_index
            << R"(,"input_dialnorm_dbfs":{"min":)" << report.min_level << R"(,"max":)" << report.max_level << '}'
            << R"(,"input_metadata":{"drc_frames":)" << report.drc_frames
            << R"(,"dialogue_frames":)" << report.dialogue_frames
            << R"(,"emdf_payloads":)" << report.emdf_payloads << '}'
            << R"(,"sample_rate":)" << report.sample_rate;
    sink.finish(channels, options.movie_time, summary);
} catch (const io::Failure& error) {
    if (error.offset) fail(*error.offset, error.message);
    throw std::runtime_error(error.message);
}
#endif

// Repeated edits need the exact extent before any PCM is written. A media
// clock at least as fast as the output clock identifies each endpoint
// uniquely. With a coarser clock only mhm1 can hide a variable trim.
std::int64_t mpegh_movie_samples(const mpegh::Mp4Track& track, const mpegh::ReadAt& read, unsigned rate,
                                 unsigned max_frame = 1024) {
    if (track.entries.front().raw_config_bytes)
        return static_cast<std::int64_t>(track.samples.size()) * 1024;
    if (track.timescale >= rate) {
        std::uint64_t ticks = 0;
        const auto limit = (std::uint64_t{max_frame} * track.timescale + rate - 1) / rate;
        for (const auto& sample : track.samples) {
            if (sample.duration > limit) fail(sample.offset, "invalid MPEG-H sample duration");
            ticks += sample.duration;
        }
        return static_cast<std::int64_t>(ticks / track.timescale * rate +
            (ticks % track.timescale * rate + track.timescale / 2) / track.timescale);
    }
    std::int64_t total = 0;
    visit_mhm1_samples(track, read, false, [&](const auto& sample, const auto& reader, std::uint64_t) {
        for (const auto& item : reader.packets) {
            if (item.packet.type != 2) continue;
            if (!item.event.timing) fail(sample.offset, "unsupported MPEG-H frame clock");
            total += item.event.timing->samples;
        }
    });
    return total;
}

// Timed side tracks and bed mixes associate a cue with the next outer
// frame. Compact extraction also accepts standalone groups.
std::uint64_t visit_timed_mhas(const char* path, bool extract, auto visit) {
    Input input(path, "mhas", {});
    MpeghEarcons reader;
    MpeghStream programme;
    std::optional<MpeghEarconPcm> pending;
    while (input.next()) {
        const auto result = input.parse(probe_mhas_packet);
        const auto& packet = result.packet;
        auto side = reader.push(packet, input.offset, extract);
        if (!side.error.empty()) fail(input.offset, side.error);
        const auto event = programme.push(packet, input.offset);
        if (!event.error.empty()) fail(input.offset, event.error);
        if (side.pcm) pending = std::move(side.pcm);
        const bool main = packet.type == 2 && packet.label <= 16;
        visit(packet, event, input.offset, main && pending ? &*pending : nullptr);
        if (main) pending.reset();
        input.advance(result.consumed_bytes);
    }
    if (const auto error = reader.finish(); !error.empty()) fail(input.offset, error);
    if (pending) fail(pending->info_offset, "missing main frame after MPEG-H earcon");
    if (const auto error = programme.finish(); !error.empty()) fail(input.offset, error);
    return input.offset;
}

auto* timed_earcon(auto& reader) {
    if (const auto& late = reader.earcon_frames[1])
        fail(late->info_offset, "timed earcon must precede the main frame in its mhm1 sample");
    auto& cue = reader.earcon_frames[0];
    return cue ? &*cue : nullptr;
}

#ifdef OOA_HAVE_MPEGH_FD
struct MpeghSelection {
    std::uint64_t access_unit{};
    bool use_initial{};
    std::optional<unsigned> preset_id;
    std::vector<mpegh::InteractionControl> controls;
};

void report_mpegh_selection(std::ostream& out, std::uint64_t au, const mpegh::Interaction& interaction) {
    const auto preset = interaction.preset_id();
    out << (au ? "," : "") << R"({"access_unit":)" << au
        << R"(,"preset_id":)" << (preset ? std::to_string(*preset) : "null") << R"(,"groups":[)";
    const auto states = interaction.states();
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto& state = states[i];
        out << (i ? "," : "") << R"({"id":)" << interaction.scene().groups[i].id;
        if (state.switch_id) out << R"(,"switch_id":)" << *state.switch_id;
        out << R"(,"selected":)" << state.selected << R"(,"on":)" << state.on
            << R"(,"gain_db":)" << state.gain_db << '}';
    }
    out << "]}";
}

const char* mpegh_speaker(SpeakerRole role, std::uint32_t index) {
    // In explicit 22.2 layouts either low-frequency signal may come first.
    if (index == 26) return "LFE2";
    if (index == 36) return "LFE3";
    using enum SpeakerRole;
    switch (role) {
    case front_left: return "L";
    case front_right: return "R";
    case centre: return "C";
    case rear_left: return "Lb";
    case rear_right: return "Rb";
    case wide_left: return "Lw";
    case wide_right: return "Rw";
    case top_front_left: return "Tfl";
    case top_front_right: return "Tfr";
    case top_rear_left: return "Tbl";
    case top_rear_right: return "Tbr";
    case top_side_left: return "Tsl";
    case top_side_right: return "Tsr";
    case top_front_centre: return "Tfc";
    case top_rear_centre: return "Tbc";
    case bottom_front_centre: return "Bfc";
    case bottom_front_left: return "Bfl";
    case bottom_front_right: return "Bfr";
    default: return cli::stream_speaker_name(role);
    }
}

void decode_mpegh(const char* path, std::optional<unsigned> stream, std::FILE* output,
                  std::string_view format, std::optional<mpegh::InteractionOptions> mae,
                  std::span<const MpeghSelection> selections,
                  std::optional<unsigned> downmix_layout, std::uint64_t preroll, bool movie_time,
                  bool mix_earcons, bool downmix_eq, bool active_downmix, bool metadata_at_end,
                  std::ostream& summary) {
    using Mode = mpegh::FdDecoder::Mode;
#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
    constexpr bool directions = true;
#else
    constexpr bool directions = false;
#endif
    const bool object_hoa = format == "mpegh-oam-hoa";
    const bool mixed = object_hoa || format == "mpegh-bed-hoa";
    std::optional<mpegh::FdDecoder::HoaOptions> hoa;
    if (mixed || format == "mpegh-hoa")
        hoa = mpegh::FdDecoder::HoaOptions{.higher = true, .directions = directions, .vectors = true};
    const auto mode = format == "mpegh-hoa" ? Mode::hoa_only
                    : object_hoa || format == "mpegh-oam-spread" ? Mode::group_spread
                    : format == "mpegh-oam" || format == "mpegh-oam-mae" ? Mode::objects : Mode::bed;
    const bool direct_bed = mode == Mode::bed && !mae && !downmix_layout && !hoa;
    // Mixed exports retain the source groups, including duplicate speakers.
    mpegh::FdDecoder decoder(mode, mae, downmix_layout, direct_bed, downmix_eq, metadata_at_end, active_downmix,
                             /* separate_beds */ mixed, hoa);
    // The selection clock counts outer input AUs. Both fully trimmed AUs
    // and delayed downmixes can advance that clock without emitting PCM.
    std::uint64_t input_au{}, user_packets{};
    std::optional<unsigned> last_preset;
    std::ostringstream changes;
    changes << std::boolalpha << std::setprecision(std::numeric_limits<float>::max_digits10);
    const auto begin_frame = [&](std::uint64_t offset) {
        auto* interaction = decoder.interaction();
        if (!interaction) return; // The decoder rejects audio before a scene.
        // A command for this AU follows any in-band user packets. Keep
        // the report bounded by the number of requested CLI selections.
        if (!selections.empty()) {
            const auto au = input_au++;
            const auto& choice = selections.front();
            if (choice.access_unit == au) {
                const auto preset = choice.use_initial ? interaction->initial_preset_id() : choice.preset_id;
                if (auto error = interaction->select(preset, choice.controls); !error.empty()) fail(offset, error);
                selections = selections.subspan(1);
                report_mpegh_selection(changes, au, *interaction);
            } else if (!au) {
                report_mpegh_selection(changes, au, *interaction);
            }
        }
        last_preset = interaction->preset_id();
    };
    const auto accept = [&](const MhasPacket& packet, std::uint64_t offset, const MpeghEvent* event = nullptr) {
        if (packet.type == 2) begin_frame(offset);
        if (packet.type == 12) ++user_packets;
        return event ? decoder.accept(packet, *event) : decoder.push(packet, offset);
    };
    PcmExport sink{output, preroll};
    std::uint64_t preframes{}, dependent{};
    mpegh::EarconMix mixer;
    std::uint64_t packets{}, sequences{}, cue_frames{};
    const auto deliver = [&](mpegh::FdResult result, std::uint64_t offset, const MpeghEarconPcm* cue) {
        preframes += result.preroll_count;
        if (!result.independent) ++dependent;
        if (mix_earcons) {
            if (const auto error = mixer.apply(result.pcm, decoder.cicp_speakers(), cue); !error.empty())
                fail(cue ? cue->data_offset : offset, error);
            if (cue) {
                ++packets;
                sequences += cue->last;
                cue_frames += cue->frames;
            }
        }
        sink.emit(result.pcm, decoder.channels());
    };
    // Cues travel with the source AU, including when a later packet
    // supplies the last analysis hop. Non-audio packets do not advance it.
    std::optional<MpeghEarconPcm> queued_cue;
    std::uint64_t queued_offset{};
    const auto consume = [&](mpegh::FdResult result, std::uint64_t offset, const MpeghEarconPcm* cue = nullptr) {
        if (!result.error.empty()) fail(offset, result.error);
        if (!result.input_frames) return;
        if (!decoder.delayed_downmix()) {
            deliver(result, offset, cue);
        } else {
            if (result.ready) deliver(result, queued_offset, queued_cue ? &*queued_cue : nullptr);
            queued_offset = offset;
            if (cue) queued_cue = *cue;
            else queued_cue.reset();
        }
    };
    if (!stream && mix_earcons) {
        visit_timed_mhas(path, true, [&](const auto& packet, const auto& event, auto offset, const auto* cue) {
            consume(accept(packet, offset, &event), offset, cue);
        });
    } else if (!stream) {
        Input input(path, "mhas", {});
        while (input.next()) {
            const auto packet = input.parse(probe_mhas_packet);
            consume(accept(packet.packet, input.offset), input.offset);
            input.advance(packet.consumed_bytes);
        }
        if (const auto error = decoder.finish(); !error.empty()) fail(input.offset, error);
    } else {
        visit_movie(path, *stream, true, mpegh::read_mp4, &mpegh::Mp4Summary::mpegh,
                    [&](const mpegh::Mp4Track& track, const mpegh::ReadAt& read, bool, unsigned clock) {
            const auto& entry = track.entries.front();
            if (mix_earcons && entry.raw_config_bytes)
                throw std::runtime_error("mha1 contains bare frames, expected mhm1 for earcons");
            std::vector<std::uint8_t> bytes(entry.raw_config_bytes);
            if (entry.raw_config_bytes) {
                if (!read(entry.config_file_offset, bytes)) fail(entry.config_file_offset, "cannot read mhaC");
                if (const auto error = decoder.configure(bytes); !error.empty()) fail(entry.config_file_offset, error);
                if (bytes.front() != entry.profile_level)
                    fail(entry.config_file_offset, "mhaC profile differs from decoder configuration");
            }
            constexpr unsigned rate = 48000;
            if (movie_time && !track.edits.empty())
                sink.edits.emplace(track, clock, rate, mpegh_movie_samples(track, read, rate));
            mp4::AudioClock media;
            auto next_time = track.samples.front().decode_time;
            const auto emit = [&](const auto& sample, mpegh::FdResult audio, std::uint64_t where,
                                  const MpeghEarconPcm* cue = nullptr) {
                if (sample.decode_time != next_time) fail(sample.offset, "discontinuous MPEG-H decode time");
                next_time += sample.duration;
                if (!audio.error.empty()) fail(where, audio.error);
                if (movie_time && media.advance(sample, track.timescale, rate, *audio.input_frames))
                    fail(where, "MPEG-H sample duration disagrees with decoded audio");
                consume(audio, where, cue);
            };
            if (entry.raw_config_bytes) {
                for (const auto& sample : track.samples) {
                    bytes.resize(sample.size);
                    if (!read(sample.offset, bytes)) fail(sample.offset, "cannot read mha1 sample");
                    begin_frame(sample.offset);
                    const auto audio = decoder.decode(bytes);
                    if (audio.error.empty() && sample.sync && !audio.has_preroll_extension)
                        fail(sample.offset, "expected independent mha1 sync sample with AudioPreRoll");
                    emit(sample, audio, sample.offset);
                }
            } else {
                visit_mhm1_samples(track, read, mix_earcons, [&](const auto& sample, const auto& reader, std::uint64_t offset) {
                    const auto* cue = mix_earcons ? timed_earcon(reader) : nullptr;
                    // The sample reader ensures exactly one audio packet.
                    for (const auto& item : reader.packets) {
                        const auto pos = sample.offset + (item.offset - offset);
                        const auto event = accept(item.packet, pos, &item.event);
                        if (!event.error.empty()) fail(pos, event.error);
                        if (event.input_frames) emit(sample, event, pos, cue);
                    }
                });
            }
            // Raw sample entries and pre-indexed MHAS both need the FD
            // decoder's end check, even if the timeline trims the last AU.
            if (const auto error = decoder.finish(); !error.empty()) {
                const auto& last = track.samples.back();
                fail(last.offset + last.size, error);
            }
        });
    }
    if (!selections.empty()) throw std::runtime_error("MAE selection beyond the last MPEG-H access unit");
    if (const auto last = decoder.drain(); last.ready)
        deliver(last, queued_offset, queued_cue ? &*queued_cue : nullptr);
    const auto profile = object_hoa ? "mpegh_oam_hoa_fd"
                       : mixed ? "mpegh_bed_hoa_fd"
                       : decoder.accepts_hoa() ? "mpegh_hoa_fd"
                       : decoder.object_count() ? "mpegh_oam_fd"
                       : decoder.cicp_layout() == 2 && !decoder.downmix_id() ? "mpegh_stereo_fd" : "mpegh_bed_fd";
    summary << R"({"profile":")" << profile << R"(","sample_rate":48000,"channels":)" << decoder.channels();
    if (metadata_at_end) summary << R"(,"metadata_timing":"ooa-end")";
    if (mix_earcons)
        summary << R"(,"earcon_mix":"ooa-v1","earcon_packets":)" << packets
                << R"(,"earcon_sequences":)" << sequences << R"(,"earcon_source_frames":)" << cue_frames;
    if (decoder.object_count() || mixed) summary << R"(,"bed_channels":)" << decoder.speakers().size();
    if (decoder.object_count()) summary << R"(,"object_count":)" << decoder.object_count();
    if (mixed) {
        summary << R"(,"hoa_channel_order":"acn","bed_group_starts":[)";
        for (unsigned i = 0; i < decoder.speakers().size(); ++i)
            if (decoder.bed_group_start_mask() & (1u << i)) summary << (i ? "," : "") << i;
        summary << ']';
    }
    if (mae) {
        if (!decoder.interaction()) throw std::runtime_error("missing MPEG-H interaction scene");
        if (const auto id = decoder.interaction_options()->downmix_id) summary << R"(,"mae_downmix_id":)" << *id;
        summary << R"(,"mae_preset_id":)" << (last_preset ? std::to_string(*last_preset) : "null");
        if (user_packets) summary << R"(,"mae_user_packets":)" << user_packets;
        if (input_au) summary << R"(,"mae_selections":[)" << changes.str() << ']';
    }
    if (const auto id = decoder.downmix_id()) {
        // Input-major rows: the gains of each source speaker in target PCM order.
        const auto sources = decoder.downmix_sources();
        const auto gains = decoder.downmix_gains();
        const auto outputs = gains.size() / sources.size();
        summary << R"(,"downmix_id":)" << *id << R"(,"downmix_source_speakers":[)";
        for (std::size_t i = 0; i < sources.size(); ++i) {
            const auto index = sources[i].index;
            summary << (i ? "," : "") << (index ? std::to_string(*index) : "null");
        }
        if (std::ranges::any_of(sources, [](const auto& s) { return !s.index; })) {
            summary << R"(],"downmix_source_positions":[)";
            for (std::size_t i = 0; i < sources.size(); ++i) {
                const auto& s = sources[i];
                if (i) summary << ',';
                if (s.index) summary << "null";
                else summary << R"({"azimuth":)" << s.azimuth << R"(,"elevation":)" << s.elevation
                             << R"(,"lfe":)" << (s.role == SpeakerRole::lfe ? "true" : "false") << '}';
            }
        }
        summary << R"(],"downmix_matrix":[)";
        const auto precision = summary.precision(9);
        for (std::size_t i = 0; i < sources.size(); ++i) {
            summary << (i ? ",[" : "[");
            for (std::size_t o = 0; o < outputs; ++o)
                summary << (o ? "," : "") << gains[i * outputs + o];
            summary << ']';
        }
        summary << ']';
        if (decoder.active_downmix()) summary << R"(,"active_downmix":true)";
        const auto& responses = decoder.downmix_responses();
        if (!responses.empty()) {
            summary << R"(,"downmix_eq_bands":[)";
            for (std::size_t i = 0; i < responses.size(); ++i) {
                summary << (i ? ",[" : "[");
                for (std::size_t b = 0; b < responses[i].size(); ++b)
                    summary << (b ? "," : "") << responses[i][b];
                summary << ']';
            }
            summary << ']';
        }
        summary.precision(precision);
    }
    if (decoder.accepts_hoa())
        summary << R"(,"hoa_order":)" << decoder.hoa_order() << R"(,"hoa_normalization":"n3d")";
    if (decoder.accepts_spread()) {
        const auto mask = decoder.uniform_spread_mask();
        summary << R"(,"uniform_spread":)";
        if (mask && !decoder.uniform_spread()) {
            summary << R"(null,"object_uniform_spreads":[)";
            for (unsigned i = 0; i < decoder.object_count(); ++i)
                summary << (i ? "," : "") << ((mask >> i) & 1u ? "true" : "false");
            summary << ']';
        } else {
            summary << (decoder.uniform_spread() ? "true" : "false");
        }
    }
    summary << R"(,"cicp_layout":)" << decoder.cicp_layout() << R"(,"cicp_speakers":[)";
    for (unsigned i = 0; i < decoder.cicp_speakers().size(); ++i)
        summary << (i ? "," : "") << decoder.cicp_speakers()[i];
    summary << R"(],"speakers":[)";
    for (unsigned i = 0; i < decoder.speakers().size(); ++i)
        summary << (i ? ",\"" : "\"") << mpegh_speaker(decoder.speakers()[i], decoder.cicp_speakers()[i]) << '"';
    summary << R"(],"embedded_preroll_units":)" << preframes
            << R"(,"dependent_access_units":)" << dependent;
    sink.finish(decoder.channels(), movie_time, summary);
}
#endif

void print_earcon(const MpeghEarconPcm& pcm, std::string_view timeline, const mpegh::EarconInterval& main,
                  std::uint64_t start, std::size_t first, std::size_t count) {
    std::cout << R"({"info_offset":)" << pcm.info_offset << R"(,"config_offset":)" << pcm.config_offset
              << R"(,"data_offset":)" << pcm.data_offset << R"(,"last":)" << pcm.last
              << R"(,"sample_rate":)" << pcm.sample_rate << R"(,"frames":)" << count
              << R"(,"channels":)" << pcm.channels << R"(,"loudness_code":)" << pcm.loudness_code;
    streams::field("attenuation_code", pcm.attenuation_code);
    if (!timeline.empty()) {
        std::cout << R"(,"timeline":")" << timeline << R"(","start_sample":)" << start
                  << R"(,"packet_sample_offset":)" << first << R"(,"packet_frames":)" << pcm.frames
                  << R"(,"sequence":)" << main.sequence << R"(,"access_unit":)" << main.access_unit
                  << R"(,"main_offset":)" << main.main_offset << R"(,"main_start_sample":)" << main.start_sample
                  << R"(,"main_frames":)" << main.frames << R"(,"trim_start":)" << main.trim_start
                  << R"(,"trim_end":)" << main.trim_end << R"(,"preroll_count":)" << main.preroll_count;
    }
    std::cout << R"(,"signal_ids":)";
    streams::numbers(std::span(pcm.signal_ids).first(pcm.channels));
    std::cout << R"(,"speakers":)";
    streams::numbers(std::span(pcm.speakers).first(pcm.channels));
    std::cout << "}\n";
}

// The compact export accepts standalone cues. The two timed exports
// associate each complete cue with the following outer programme frame.
void earcons(const char* path, std::optional<unsigned> stream, std::FILE* output,
             std::ostream& summary, std::string_view timeline) {
    const bool timed = !timeline.empty();
    const bool movie = timeline == "movie";
    unsigned channels{};
    std::uint64_t frames{}, sequences{}, end{}, written_end{};
    mpegh::EarconClock clock;
    std::optional<mp4::PcmEdits> edits;
    const auto consume = [&](MpeghEarconPcm* pcm, const MpeghEvent* event = nullptr, std::uint64_t pos = 0) {
        mpegh::EarconInterval main;
        if (event) {
            if (const auto error = clock.advance(*event, pos, pcm, main); !error.empty())
                fail(pcm ? pcm->data_offset : pos, error);
        }
        if (pcm) {
            if (output) {
                if (channels && channels != pcm->channels) fail(pcm->data_offset, "earcon channel layout changed");
                // One packet may contribute to several movie edits.
                to_little_endian(std::span(pcm->samples));
            }
            channels = pcm->channels;
            sequences += pcm->last;
        }
        const auto place = [&](std::uint64_t dest, std::size_t first, std::size_t length) {
            if (!pcm || first >= pcm->frames || !length) return;
            const auto count = std::min(length, pcm->frames - first);
            if (output) {
                if (timed) seek_pcm<std::int16_t>(output, dest, channels);
                write_bytes(output, pcm->samples.data() + first * channels, count * channels * sizeof(std::int16_t));
                written_end = std::max(written_end, dest + count);
            } else {
                print_earcon(*pcm, timeline, main, dest, first, count);
            }
            frames += count;
        };
        if (edits) edits->write(main.frames, place);
        else if (pcm) place(main.start_sample, 0, pcm->frames);
    };
    if (stream) {
        visit_movie(path, *stream, false, mpegh::read_mp4, &mpegh::Mp4Summary::mpegh,
                    [&](const mpegh::Mp4Track& track, const mpegh::ReadAt& read, bool, unsigned movie_clock) {
            if (track.entries.front().raw_config_bytes)
                throw std::runtime_error("mha1 contains bare frames, expected mhm1 for earcons");
            if (movie && !track.edits.empty())
                edits.emplace(track, movie_clock, 48000, mpegh_movie_samples(track, read, 48000, 3072));
            mp4::AudioClock media;
            auto next_time = track.samples.front().decode_time;
            visit_mhm1_samples(track, read, output != nullptr, [&](const auto& sample, auto& reader, std::uint64_t off) {
                end = sample.offset + sample.size;
                if (!timed) {
                    for (auto& pcm : reader.earcon_frames)
                        if (pcm) consume(&*pcm);
                    return;
                }
                auto* cue = timed_earcon(reader);
                if (sample.decode_time != next_time) fail(sample.offset, "discontinuous MPEG-H decode time");
                next_time += sample.duration;
                for (const auto& item : reader.packets) {
                    if (item.packet.type != 2) continue;
                    const auto pos = sample.offset + (item.offset - off);
                    if (movie && item.event.timing &&
                        media.advance(sample, track.timescale, 48000, item.event.timing->samples))
                        fail(pos, "MPEG-H sample duration disagrees with programme clock");
                    consume(cue, &item.event, pos);
                }
            });
        });
    } else if (timed) {
        end = visit_timed_mhas(path, output != nullptr, [&](const auto& packet, const auto& event, auto pos, auto* cue) {
            if (packet.type == 2 && packet.label <= 16) consume(cue, &event, pos);
        });
    } else {
        Input input(path, "mhas", {});
        MpeghEarcons reader;
        while (input.next()) {
            const auto result = input.parse(probe_mhas_packet);
            auto side = reader.push(result.packet, input.offset, output != nullptr);
            if (!side.error.empty()) fail(input.offset, side.error);
            if (side.pcm) consume(&*side.pcm);
            input.advance(result.consumed_bytes);
        }
        end = input.offset;
        if (const auto error = reader.finish(); !error.empty()) fail(end, error);
    }
    const auto duration = edits ? static_cast<std::uint64_t>(edits->finish()) : clock.samples();
    if (!output) return;
    if (!channels) fail(end, "no MPEG-H earcon PCM");
    if (timed && written_end < duration) {
        // Holes read as silence. Extend through a short tail or a final gap.
        seek_pcm<std::int16_t>(output, duration - 1, channels);
        constexpr std::int16_t silence[2]{};
        write_bytes(output, silence, channels * sizeof(std::int16_t));
    }
    summary << R"({"format":"s16le","sample_rate":48000,"channels":)" << channels
            << R"(,"frames":)" << (timed ? duration : frames) << R"(,"sequences":)" << sequences;
    if (timed) summary << R"(,"timeline":")" << timeline << R"(","earcon_frames":)" << frames;
    summary << "}\n";
}

#ifdef OOA_HAVE_DTS_ACE
constexpr std::string_view ace_refinements[]{"per-band", "per-bin", "per-bin-tail"};
constexpr std::string_view ace_partitions[]{"joint", "component", "centered", "slot"};
using AcePairCounts = std::bitset<5>; // Zero to four stereo streams within nine full-band slots.

void print_ace_layout(std::ostream& summary, const dts::ace::Format& format, const SpeakerLayout& layout,
                      const dts::ace::ChannelOrder& order, AcePairCounts calibration = {}) {
    summary << R"(,"declared_speakers":[)";
    for (std::size_t i = 0; i < layout.size(); ++i)
        summary << (i ? ",\"" : "\"") << cli::stream_speaker_name(layout[i].role) << '"';
    summary << R"(],"declared_positions":)";
    print_speaker_positions(summary, layout);
    const bool supplied = !order.source_for_output.empty();
    const bool complete = std::ranges::all_of(order.coded_roles, [](auto r) { return r.has_value(); });
    const auto binding = calibration.any() ? "calibration" : supplied ? "external" : complete ? "unique" : "partial";
    summary << R"(,"binding":")" << binding << R"(","coded_speakers":[)";
    for (std::size_t i = 0; i < order.coded_roles.size(); ++i) {
        if (i) summary << ',';
        if (const auto role = order.coded_roles[i]) summary << '"' << cli::stream_speaker_name(*role) << '"';
        else summary << "null";
    }
    summary << R"(],"coded_role_ids":[)";
    for (std::size_t i = 0; i < order.coded_roles.size(); ++i) {
        if (i) summary << ',';
        if (const auto role = order.coded_roles[i]) summary << static_cast<std::uint32_t>(*role);
        else summary << "null";
    }
    summary << R"(],"speakers":)";
    if (calibration.any()) {
        summary << R"(null,"stereo_stream_counts":[)";
        bool first = true;
        for (unsigned i = 0; i < calibration.size(); ++i) {
            if (!calibration[i]) continue;
            summary << (first ? "" : ",") << i;
            first = false;
        }
        summary << ']';
    } else if (complete) {
        summary << '[';
        for (std::size_t i = 0; i < layout.size(); ++i)
            summary << (i ? ",\"" : "\"") << cli::stream_speaker_name(supplied ? layout[i].role : *order.coded_roles[i]) << '"';
        summary << ']';
    } else {
        // A channel mask alone does not bind multiple stereo streams to
        // particular speaker pairs. Preserve their coded order explicitly.
        summary << R"(null,"stream_order":[)";
        if (format.lfe) summary << R"("lfe",)";
        for (unsigned i = 0; i < format.mono; ++i)
            summary << (i ? "," : "") << "\"mono_" << i << '"';
        for (unsigned i = 0; i < format.stereo; ++i)
            summary << (i || format.mono ? "," : "") << "\"pair_" << i << "_0\",\"pair_" << i << "_1\"";
        summary << ']';
    }
}

struct AceInputOptions {
    std::optional<std::string_view> source;
    std::optional<std::uint32_t> mask;
    bool calibration{};
};

struct AceTrace {
    const char* path{};
    bool failure_only{};
};

// Account for an entire Matroska Block at its next boundary. Each AU
// belongs to the Block containing its first byte, including split AUs.
struct AceBlockEdits {
    std::vector<mp4::Window> windows;
    std::int64_t sample{}, begin{}, padding_ns{};

    void boundary(std::int64_t end, std::int64_t next_padding, const container::AudioTrack& track) {
        const auto rate = static_cast<int>(track.sample_rate);
        const auto trim = time::samples_from_ns(padding_ns, rate);
        if ((begin == end && padding_ns) || trim < begin - end || trim > end - begin)
            throw std::runtime_error("Matroska DiscardPadding exceeds ACE Block sample count");
        const auto delay = time::samples_from_ns(static_cast<std::int64_t>(track.codec_delay_ns), rate);
        const auto first = std::max(delay, trim < 0 ? begin - trim : begin);
        const auto last = trim > 0 ? end - trim : end;
        if (first < last) {
            if (!windows.empty() && windows.back().end == first) windows.back().end = last;
            else windows.push_back({first, last});
        }
        begin = end;
        padding_ns = next_padding;
    }
};

void print_ace_timeline(const mp4::PcmTimeline& plan) {
    if (plan.cuts.empty()) throw std::runtime_error("no ACE samples after trimming");
    std::cout << R"({"movie_frames":)" << plan.frames << R"(,"movie_cuts":)";
    streams::list(plan.cuts, [](const auto& cut) {
        const auto& [media, destination] = cut;
        std::cout << '[' << destination << ',' << media.begin << ',' << media.end - media.begin << ']';
    });
    std::cout << "}\n";
}

void inspect_ace(Input& input, const AceInputOptions& options, bool movie_time) try {
    const auto& [source, mask, calibration] = options;
    const auto channel_mask = input.ace_mask(mask);
    const auto roles = source ? cli::ace_source_order(*source) : std::vector<SpeakerRole>{};
    auto mkv = input.matroska_map();
    AceBlockEdits blocks;
    DtsUhdProbe probe;
    dts::ace::Format previous;
    std::cout << std::setprecision(17);
    while (input.next()) {
        const auto [frame, packet] = input.parse_ace(probe, previous, {channel_mask, roles, calibration});
        dts::ace::ChannelOrder order;
        if (frame.sync_frame) order = dts::ace::channel_order(packet, roles);
        std::cout << R"({"offset":)" << input.offset;
        if (const auto* sample = input.uhd_sample()) {
            std::cout << R"(,"source_byte":)" << sample->offset;
            if (frame.sync_frame) std::cout << R"(,"udts_channel_mask":)" << channel_mask;
        } else if (mkv) {
            if (!input.offset)
                std::cout << R"(,"timestamp_scale_ns":)" << mkv->timestamp_scale_ns
                          << R"(,"track_sample_rate":)" << mkv->track.sample_rate;
            std::cout << R"(,"source_ranges":[)";
            bool first = true;
            if (movie_time && frame.sample_rate != mkv->track.sample_rate)
                throw std::runtime_error("Matroska sample rate disagrees with ACE");
            mkv->consume(frame.frame_bytes, [&](auto offset, auto size, const auto* block) {
                if (block && movie_time)
                    blocks.boundary(blocks.sample + (first ? 0 : frame.samples), block->discard_padding_ns, mkv->track);
                if (!first) std::cout << ',';
                first = false;
                std::cout << R"({"source_byte":)" << offset << R"(,"bytes":)" << size;
                if (block) std::cout << R"(,"block_pts_ns":)" << *block->pts;
                std::cout << '}';
            });
            blocks.sample += frame.samples;
            std::cout << ']';
        }
        print_uhd_time_code(frame.time_code);
        std::cout << R"(,"bytes":)" << frame.frame_bytes
                  << R"(,"sync":)" << frame.sync_frame << R"(,"sample_rate":)" << frame.sample_rate
                  << R"(,"samples":)" << frame.samples << R"(,"audio_bytes":)" << frame.audio_bytes
                  << R"(,"object_gain":)" << packet.format.object_gain
                  << R"(,"streamset_id":)" << previous.streamset_id
                  << R"(,"ace_header_bytes":)" << packet.header_bytes << R"(,"padding_bytes":)" << packet.padding
                  << R"(,"lfe_bytes":)" << packet.lfe.size() << R"(,"streams":[)";
        for (unsigned i = 0; i < previous.streams(); ++i) {
            if (i) std::cout << ',';
            std::cout << R"({"channels":)" << (i < previous.mono ? 1 : 2)
                      << R"(,"bands":)" << previous.bands[i] << R"(,"bytes":)" << packet.payloads[i].size() << '}';
        }
        std::cout << R"(],"uhd_static_metadata":[)";
        if (previous.static_metadata) print_uhd_static_metadata(*previous.static_metadata);
        std::cout << ']';
        if (previous.rem) {
            std::cout << R"(,"rem_matrix_count":)" << previous.rem->matrices.size()
                      << R"(,"smoothing_code":)";
            if (previous.smoothing_code) std::cout << *previous.smoothing_code;
            else std::cout << "null";
        }
        if (frame.sync_frame) print_ace_layout(std::cout, previous, packet.layout, order);
        std::cout << "}\n";
        input.advance(frame.frame_bytes);
    }
    if (movie_time) {
        if (mkv) {
            blocks.boundary(blocks.sample, 0, mkv->track);
            print_ace_timeline(mp4::PcmTimeline(blocks.windows, {0, blocks.sample}));
        } else print_ace_timeline(input.ace_movie_timeline());
    }
} catch (std::string_view error) {
    input.fail_ace(error);
}

void print_ace_allocation(std::ostream& row, const dts::ace::Stream& s, const dts::ace::StreamTrace& trace) {
    const auto list = [&](const char* name, const auto& values, unsigned count) {
        row << ",\"" << name << "\":[";
        for (unsigned b = 0; b < count; ++b) row << (b ? "," : "") << values[b];
        row << ']';
    };
    row << R"(,"channels":)" << s.channels << R"(,"coding_mode":)" << s.coding_mode
        << R"(,"lts_lag":)" << s.lag << R"(,"lts_filter":)";
    if (s.lts_filter < 0) row << "null";
    else row << s.lts_filter;
    row << R"(,"lts_flag":)";
    if (s.lts_bit < 0) row << "null";
    else row << s.lts_bit;
    list("lts_marks", trace.lts_marks, static_cast<unsigned>(trace.lts_marks.size()));
    row << R"(,"payload_bits":)" << trace.payload;
    if (s.coding_mode == 1) return; // No spectral allocation fields.
    row << R"(,"active":)" << s.active << R"(,"coded_bands":)" << s.coded_bands
        << R"(,"intercept":)" << trace.intercept << R"(,"unallocated":)" << s.unallocated;
    if (s.coded_bands) row << R"(,"model":)" << s.model;
    if (trace.intercept >= 0) row << R"(,"parameter":)" << s.parameter;
    row << R"(,"masking":")" << (s.options.masking == dts::ace::Masking::envelope ? "envelope" : "peak") << '"';
    list("alloc", s.alloc, s.coded_bands);
    list("refinement", s.refinement, s.coded_bands);
    list("peak", trace.estimated, s.coded_bands);
    list("marks", trace.marks, static_cast<unsigned>(trace.marks.size()));
    row << R"(,"spare_nonzero":)" << trace.spare_nonzero;
    for (unsigned c = s.first; c < s.first + s.active; ++c)
        list(c ? "lognorm_1" : "lognorm_0", trace.initial_lognorm[c], s.coded_bands);
}

void decode_ace(Input& input, std::FILE* output, std::optional<std::uint64_t> preroll, bool movie_time,
                dts::ace::DecodeOptions options, const AceInputOptions& selection,
                AceTrace diagnostics, std::ostream& summary) try {
    const auto& [source, mask, calibration] = selection;
    const auto channel_mask = input.ace_mask(mask);
    DtsUhdProbe probe;
    dts::ace::Decoder decoder(options);
    PcmExport sink{output, preroll.value_or(0)};
    if (movie_time) sink.edits.emplace(input.ace_movie_timeline());
    const auto roles = source ? cli::ace_source_order(*source) : std::vector<SpeakerRole>{};
    std::unique_ptr<std::FILE, decltype(&std::fclose)> trace(nullptr, std::fclose);
    dts::ace::Decoder::Observer observe;
    std::uint64_t access_unit = 0;
    bool trace_sync = false;
    const auto write_trace = [&](const auto& fields) {
        std::ostringstream row;
        row << std::setprecision(17) << std::boolalpha
            << R"({"au":)" << access_unit << R"(,"offset":)" << input.offset << R"(,"sync":)" << trace_sync;
        fields(row);
        row << "}\n";
        const auto line = std::move(row).str();
        write_bytes(trace.get(), line.data(), line.size());
    };
    if (diagnostics.path) {
        trace.reset(std::fopen(diagnostics.path, "wbx"));
        if (!trace) throw std::runtime_error("expected a new writable ACE trace file");
    }
    if (trace && !diagnostics.failure_only) {
        observe = [&](unsigned stream, const dts::ace::Stream& s, const dts::ace::StreamTrace& details) {
            write_trace([&](std::ostream& row) {
                row << R"(,"stream":)" << stream;
                print_ace_allocation(row, s, details);
            });
        };
    }
    dts::ace::AllocationStats stats;
    dts::ace::Format format;
    SpeakerLayout layout;
    dts::ace::ChannelOrder order;
    AcePairCounts pair_counts;
    std::vector<float> interleaved;
    const auto emit = [&](std::span<const dts::ace::Plane> block) {
        if (block.empty()) return;
        interleaved.resize(1024 * block.size());
        for (std::size_t c = 0; c < block.size(); ++c) {
            const auto& plane = block[order.source_for_output.empty() ? c : order.source_for_output[c]];
            for (std::size_t i = 0; i < 1024; ++i)
                interleaved[i * block.size() + c] = plane[i];
        }
        sink.emit(interleaved, format.channels());
    };
    while (input.next()) {
        const auto [frame, packet] = input.parse_ace(probe, format, {channel_mask, roles, calibration});
        if (calibration) pair_counts.set(format.stereo);
        if (layout.empty()) {
            layout = packet.layout;
            order = dts::ace::channel_order(packet, roles);
            if (calibration) {
                // A later grouping can split the first AU's pairs. Preserve
                // only the LFE and supplied hints, always in encoded order.
                order.source_for_output.clear();
                for (auto i = format.lfe; i < format.channels(); ++i)
                    if (roles.empty() || roles[i] == SpeakerRole::custom) order.coded_roles[i].reset();
            }
        }
        trace_sync = frame.sync_frame;
        try {
            emit(decoder.decode(packet, frame.sync_frame, observe));
        } catch (std::string_view error) {
            if (const auto& where = decoder.failure()) {
                std::cerr << "ACE stream " << where->stream << " failed at stream bit " << where->bit
                          << " of access unit " << access_unit << '\n';
                if (trace) {
                    write_trace([&](std::ostream& row) {
                        row << R"(,"failed_stream":)" << where->stream << R"(,"failed_bit":)" << where->bit
                            << R"(,"error":")" << error << '"';
                    });
                }
            }
            throw;
        }
        stats += decoder.allocation_stats();
        input.advance(frame.frame_bytes);
        ++access_unit;
    }
    emit(decoder.finish());
    if (trace && std::fclose(trace.release())) throw std::runtime_error("cannot close ACE trace file");
    if (!sink.media_units) fail(input.offset, "preroll leaves no audio to decode");

    summary << R"({"format":"f32le","backend_profile":"native_ace_experimental")";
    if (input.uhd_sample()) summary << R"(,"udts_channel_mask":)" << channel_mask;
    if (movie_time) sink.finish_movie(format.channels(), summary);
    summary << R"(,"access_units":)" << sink.media_units
            << R"(,"lookahead_samples":1024,"sample_rate":)" << format.rate
            << R"(,"channels":)" << format.channels() << R"(,"frames":)" << sink.frames;
    if (preroll) summary << R"(,"preroll_units":)" << *preroll;
    const auto& models = stats.models;
    summary << R"(,"allocation_prediction":")"
            << (options.prediction == dts::ace::Prediction::unary21 ? "unary21" : "uniform11")
            << R"(","lts_flag":")" << (options.lts_flag == dts::ace::LtsFlag::change ? "change" : "reuse")
            << R"(","first_refinement":")" << ace_refinements[static_cast<unsigned>(options.refinement)]
            << R"(","vector_partition":")" << ace_partitions[static_cast<unsigned>(options.partition)]
            << R"(","masking":")" << (options.masking == dts::ace::Masking::envelope ? "envelope" : "peak")
            << R"(","allocation_models":[)";
    for (std::size_t i = 0; i < models.size(); ++i)
        summary << (i ? "," : "") << models[i];
    summary << R"(],"estimated_masking_streams":)" << models[0] + models[2] + models[3]
            << R"(,"streams_with_spare_bytes":)" << stats.streams_with_spare_bytes
            << R"(,"nonzero_spare_streams":)" << stats.nonzero_spare_streams
            << R"(,"max_spare_bits":)" << stats.max_spare_bits
            << R"(,"over_budget_streams":)" << stats.over_budget_streams
            << R"(,"max_deficit_bits":)" << stats.max_deficit_bits;
    print_ace_layout(summary, format, layout, order, pair_counts);
    summary << "}\n";
} catch (std::string_view error) {
    input.fail_ace(error);
}
#endif

#ifdef OOA_HAVE_DTS_CORE
using dts::ExternalMix;

void report_external(std::ostream& summary, const ExternalMix& external) {
    const auto& pcm = external.stream();
    const auto& decoder = external.decoder();
    summary << R"(,"external":{"presentation":)" << *decoder.selection().presentation
            << R"(,"asset_mask":)" << pcm.mix_assets << R"(,"access_units":)" << pcm.units
            << R"(,"sample_rate":)" << pcm.rate << R"(,"frames":)" << pcm.frames
            << R"(,"converted":)" << (external.lookahead() ? "true" : "false");
    if (pcm.mix_lookahead)
        summary << R"(,"exss_resampled":true,"exss_mix_lookahead_samples":)" << pcm.mix_lookahead;
    if (external.lookahead()) summary << R"(,"lookahead_samples":)" << external.lookahead();
    summary << R"(,"mixed_frames":)" << external.mixed_frames()
            << R"(,"trailing_frames":)" << external.trailing_frames()
            << R"(,"speakers":[)";
    for (std::size_t i = 0; i < pcm.roles.size(); ++i)
        summary << (i ? ",\"" : "\"") << cli::stream_speaker_name(pcm.roles[i]) << '"';
    summary << "]}";
}
#else
class ExternalMix;
#endif

template<class Decoder>
void decode(Input& input, std::FILE* output, Decoder decoder, std::optional<std::uint64_t> preroll,
            std::ostream& summary, const char* native = nullptr, std::string_view joint = {},
            [[maybe_unused]] ExternalMix* external = nullptr) {
    dts::PcmStream pcm(input, decoder, preroll.value_or(0));
    DtsPcmProfile profile{};
    std::uint64_t fallbacks{}, heights{}, xll_muted{}, xll_faded{}, core_frames{};
    unsigned max_core_aus{};
    unsigned drc_assets{}, drc_rev2{}, drc_custom{};
    unsigned xll_assets{}, core_mask{}, muted_mask{}, fade_in_mask{};
    while (auto block = pcm.pull()) {
        if constexpr (requires { decoder.drc_report(); }) {
            const auto& report = decoder.drc_report();
            drc_assets |= report.asset_mask;
            drc_rev2 |= report.rev2_mask;
            drc_custom |= report.custom_mask;
            const auto& xll = decoder.xll_report();
            xll_assets |= xll.asset_mask;
            core_mask |= xll.core_mask;
            muted_mask |= xll.muted_mask;
            fade_in_mask |= xll.fade_in_mask;
        }
        if (pcm.frames == block.frames) profile = block.profile;
        else if (profile != block.profile) profile = DtsPcmProfile::unknown;
        if constexpr (requires { decoder.mixed_profiles(); })
            if (decoder.mixed_profiles()) profile = DtsPcmProfile::unknown;
        if (block.standard_heights) {
            if constexpr (requires { decoder.exss_core_aus(); }) heights += std::max(1u, decoder.exss_core_aus());
            else ++heights;
        }
        if constexpr (requires { decoder.grouped_fallback_aus(); }) {
            fallbacks += decoder.exss_core_aus() > 1 ? decoder.grouped_fallback_aus() : block.compatibility_fallback;
        } else if (block.compatibility_fallback) ++fallbacks;
        if constexpr (requires { decoder.muted(); decoder.fade_in(); }) {
            if (decoder.muted()) ++xll_muted;
            if (decoder.fade_in()) ++xll_faded;
        }
#ifdef OOA_HAVE_DTS_CORE
        if constexpr (requires { decoder.preroll_frames(); })
            if (external) external->mix(block, decoder.preroll_frames());
#endif
        write_pcm(output, block.pcm);
        if constexpr (requires { decoder.exss_core_aus(); }) {
            max_core_aus = std::max(max_core_aus, decoder.exss_core_aus());
            ++core_frames;
        }
    }
    constexpr const char* names[]{"mixed", "core", "es", "96_24", "hd_hra", "hd_ma",
                                  "hd_ma_x", "hd_ma_x_imax", "express"};
    bool report_xll = requires { decoder.muted(); decoder.fade_in(); };
    if constexpr (requires { decoder.backend_profile(); }) {
        native = decoder.backend_profile();
        report_xll = decoder.standalone() != nullptr;
    }
    if constexpr (requires { decoder.embedded_six(); })
        if (decoder.embedded_six()) native = "native_express_embedded_51";
    const char* backend = native ? native : names[static_cast<unsigned>(profile)];
    summary << R"({"format":"f32le","backend_profile":")" << backend
              << R"(","access_units":)" << pcm.units;
    if (max_core_aus > 1)
        summary << R"(,"core_frames":)" << core_frames << R"(,"exss_core_max_aus":)" << max_core_aus;
    if (!joint.empty()) summary << R"(,"joint_coding":")" << joint << '"';
    if constexpr (requires { decoder.selection(); }) {
        const auto& selection = decoder.selection();
        if (selection.asset_id)
            summary << R"(,"presentation":)" << *selection.presentation
                    << R"(,"asset_index":)" << *selection.asset_id;
    }
    if constexpr (requires { decoder.drc_report(); }) {
        summary << R"(,"asset_mask":)" << pcm.mix_assets
                << R"(,"exss_drc":{"requested_percent":)" << decoder.drc_report().requested_percent
                << R"(,"asset_mask":)" << drc_assets << R"(,"rev2_mask":)" << drc_rev2
                << R"(,"custom_mask":)" << drc_custom << '}'
                << R"(,"exss_xll":{"asset_mask":)" << xll_assets
                << R"(,"core_mask":)" << core_mask << R"(,"muted_mask":)" << muted_mask
                << R"(,"fade_in_mask":)" << fade_in_mask << '}';
        if (pcm.mix_lookahead)
            summary << R"(,"exss_resampled":true,"exss_mix_lookahead_samples":)" << pcm.mix_lookahead;
    }
#ifdef OOA_HAVE_DTS_CORE
    if (external) {
        external->drain();
        report_external(summary, *external);
    }
#endif
    if (preroll) summary << R"(,"preroll_units":)" << *preroll;
    if (report_xll)
        summary << R"(,"xll_muted_units":)" << xll_muted << R"(,"xll_fade_in_units":)" << xll_faded;
    const auto roles = [&](std::span<const SpeakerRole> list) {
        summary << '[';
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (i) summary << ',';
            if constexpr (requires { decoder.lbr_order(); }) {
                if (list[i] == SpeakerRole::custom) {
                    summary << "null";
                    continue;
                }
            }
            summary << '"' << cli::stream_speaker_name(list[i]) << '"';
        }
        summary << ']';
    };
    if constexpr (requires { decoder.lbr_order(); }) {
        const auto& order = decoder.lbr_order();
        if (const auto bits = decoder.lfe_bits_override())
            summary << R"(,"lbr_lfe_bits_override":)" << *bits;
        if (!order.source.empty()) {
            summary << R"(,"lbr_source_order":)";
            roles(order.source);
        }
        if (!order.contributors.empty()) {
            summary << R"(,"lbr_contributors":)";
            roles(order.contributors);
        }
    }
    summary << R"(,"fallback_units":)" << fallbacks
              << R"(,"height_units":)" << heights
              << R"(,"sample_rate":)" << pcm.rate << R"(,"frames":)" << pcm.frames
              << R"(,"channels":)" << pcm.roles.size() << R"(,"speakers":)";
    roles(pcm.roles);
    summary << "}\n";
}

template<class T>
bool parse_count(std::string_view text, std::optional<T>& target) {
    T value{};
    const auto last = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), last, value);
    if (parsed.ec != std::errc{} || parsed.ptr != last) return false;
    target = value;
    return true;
}

#ifdef OOA_HAVE_MPEGH_FD
bool parse_mae_selection(std::string_view text, std::vector<MpeghSelection>& choices) {
    MpeghSelection choice;
    if (const auto colon = text.find(':'); colon != std::string_view::npos) {
        std::optional<std::uint64_t> au;
        if (!parse_count(text.substr(0, colon), au)) return false;
        choice.access_unit = *au;
        text.remove_prefix(colon + 1);
    }
    if (!choices.empty() && choices.back().access_unit >= choice.access_unit) return false;
    if (text == "initial") choice.use_initial = true;
    else if (text != "default" && (!parse_count(text, choice.preset_id) || *choice.preset_id >= 32)) return false;
    choices.push_back(std::move(choice));
    return true;
}

bool parse_mae_control(std::string_view text, bool is_switch, MpeghSelection& choice) {
    std::optional<unsigned> id;
    auto comma = text.find(',');
    if (comma == std::string_view::npos || !parse_count(text.substr(0, comma), id) ||
        *id >= (is_switch ? 32u : 128u)) return false;
    mpegh::InteractionControl control{.id = *id, .switch_group = is_switch};
    while (comma != std::string_view::npos) {
        text.remove_prefix(comma + 1);
        comma = text.find(',');
        const auto field = text.substr(0, comma);
        if (!control.on && (field == "on" || field == "off")) {
            control.on = field == "on";
        } else if (is_switch && !control.member && field.starts_with("member=")) {
            if (!parse_count(field.substr(7), control.member) || *control.member >= 128) return false;
        } else if (!control.gain_db && field.starts_with("gain=")) {
            std::istringstream gain(std::string(field.substr(5)));
            gain.imbue(std::locale::classic());
            float db;
            if (!(gain >> std::noskipws >> db) || !gain.eof() || !std::isfinite(db)) return false;
            control.gain_db = db;
        } else {
            return false;
        }
    }
    choice.controls.push_back(control);
    return true;
}
#endif

#ifdef OOA_HAVE_AC4_ASF
// Each item is AU:MODE, in increasing AU order.
bool parse_mix_switches(std::string_view text, Ac4MixOptions& options) {
    while (!text.empty()) {
        const auto comma = text.find(',');
        const auto item = text.substr(0, comma);
        const auto colon = item.find(':');
        if (colon == std::string_view::npos) return false;
        std::optional<std::uint64_t> au;
        if (!parse_count(item.substr(0, colon), au)) return false;
        const auto mode = std::ranges::find(ac4_mix_modes, item.substr(colon + 1));
        if (mode == std::end(ac4_mix_modes)) return false;
        if (!options.switches.empty() && options.switches.back().first >= *au) return false;
        options.switches.emplace_back(*au, static_cast<ac4::AssociatedMix::Mode>(mode - ac4_mix_modes));
        if (comma == std::string_view::npos) break;
        text.remove_prefix(comma + 1);
        if (text.empty()) return false;
    }
    return !options.switches.empty();
}
#endif

constexpr const char* usage =
    "ooa streams inspect dts|dts-uhd INPUT\n"
    "ooa streams inspect dts-uhd-sync INPUT  (scan raw bytes for DTS-UHD sync access units)\n"
    "ooa streams inspect ac4|ac4-toc|mhas INPUT [--coded-stream N]\n"
    "ooa streams inspect mpegh INPUT [--coded-stream N] [--metadata hex]\n"
    "    Report OAM and HOA fragments and complete payloads in coded order. Bit offsets start at each frame payload.\n"
#ifdef OOA_HAVE_AC4_ASF
    "ooa streams decode ac4-asf|ac4-objects|ac4-ajoc-core"
#ifdef OOA_HAVE_AC4_AJOC
    "|ac4-objects-qmf|ac4-ajoc-objects|ac4-ajoc-wet|ac4-ajoc-adaptive|ac4-ajoc-adaptive-core|ac4-ajoc-adaptive-core-qin|ac4-ajoc-main|ac4-main"
#endif
    " INPUT NEW.f32le [--preroll N] [--coded-stream MP4_TRACK [--timeline coded|movie]]\n"
    "    [--presentation INDEX | --presentation-id ID] selects one AC-4 presentation (MP4 DSI v1 or TOC).\n"
    "    PCM before object gain. ac4-ajoc-core exports the static 5.0/5.1 downmix.\n"
#ifdef OOA_HAVE_AC4_AJOC
    "    ac4-main aligns object and optional channel groups with group gains applied. Assignment defaults to declared.\n"
    "    ac4-ajoc-main accepts only object groups, including at least one A-JOC Full group.\n"
    "    ac4-ajoc-adaptive-core exports downmix objects. Select -qin for four or more full-band tracks.\n"
#endif
    "    [--assignment dynamic|declared|distributed] Use declared for signal ranges in AC-4 object modes.\n"
    "    declared and distributed accept up to 30 full-band direct or Full A-JOC signals at md_compat 7.\n"
    "    distributed also accepts distributed beds and reports distribute_bed_channels per range.\n"
    "    For direct beds with LFE and LFE2, declared and distributed put them at signal indices 0 and 1.\n"
    "ooa streams decode ac4-mix INPUT NEW.f32le [--mix main|associated|combined] [--associated-gain DB]\n"
    "    [--mix-switch AU:MODE[,AU:MODE...]] with the ac4-asf options. Part 2 main and associated\n"
    "    channel groups in the presentation layout. DB is the user gain in [-inf, 0], AU counts transmission frames.\n"
#endif
#ifdef OOA_HAVE_MPEGH_FD
    "ooa streams decode mpegh-fd|mpegh-oam|mpegh-oam-spread|mpegh-hoa|mpegh-bed-hoa|mpegh-oam-hoa|mpegh-mae|mpegh-oam-mae INPUT NEW.f32le [--mae [AU:]PRESET ...] [--downmix-id N] [--downmix-layout CICP [--downmix-eq] [--active-downmix]] [--metadata-timing ooa-end] [--preroll N] [--coded-stream MP4_TRACK [--timeline coded|movie]]\n"
    "    48 kHz MPEG-H FD. LC and Baseline support beds and dry objects. HOA requires LC.\n"
    "    MHAS or single-stream mhm1/mha1. Use mpegh-oam-spread for OAM spread metadata. mpegh-hoa exports ACN/N3D (orders 1-3).\n"
    "    mpegh-bed-hoa interleaves bed groups in speaker order followed by one ACN/N3D field per sample.\n"
    "    mpegh-oam-hoa interleaves optional beds, dry objects, then one ACN/N3D field per sample.\n"
#ifdef OOA_HAVE_MPEGH_FDP
    "    Frequency-domain prediction enabled (local tables).\n"
#endif
#ifdef OOA_HAVE_MPEGH_HOA_CODEBOOK
    "    HOA vector codebooks enabled (NbitsQ=4).\n"
#endif
#ifdef OOA_HAVE_MPEGH_HOA_HUFFMAN
    "    Huffman HOA vector tables enabled (6-15 bits).\n"
#endif
#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
    "    HOA supports ambient, scalar vector and directional signals with full-band spatial prediction.\n"
#else
    "    HOA supports ambient and scalar vector signals.\n"
#endif
    "    mpegh-mae and mpegh-oam-mae apply the initial MAE selection to beds and object programmes.\n"
    "    --mae stream follows the initial preset and MHAS user interaction packets in any MPEG-H FD mode.\n"
    "    --mae [AU:]PRESET enables MAE in any MPEG-H FD mode. Use initial (lowest ID), default (group defaults) or ID 0..31.\n"
    "    Repeat in increasing coded AU order from zero, before trimming and edits. Commands follow packets for that AU.\n"
    "    Follow a selection with --mae-group ID,FIELD or --mae-switch ID,FIELD. Combine on or off, gain=DB and\n"
    "    switch member=N with commas, e.g. --mae default --mae-switch 7,member=77,gain=-3\n"
    "    --downmix-id 0..127 selects MAE preset conditions. With a matrix, its ID must match.\n"
    "    mpegh-fd exports 22.2 in CICP 13 table order or the declared order of its 24 indices.\n"
    "    LFE2 (26) and LFE3 (36) keep their identities in either order.\n"
    "    mpegh-fd and mpegh-mae accept --downmix-layout CICP to apply a coded bed matrix.\n"
    "    --metadata-timing ooa-end applies dependent OAM or HOA updates on their last fragment.\n"
    "    --downmix-eq enables frequency-selective input EQ and compensates the filter delay.\n"
    "    --active-downmix allows authored active matrices with a one-AU lookahead.\n"
    "    mpegh-fd and mpegh-mae accept --earcon-mix ooa-v1 for timed MHAS or mhm1 cues on speaker beds.\n"
#endif
    "ooa streams inspect mpegh-earcon INPUT [--coded-stream MP4_TRACK] [--timeline programme|movie]\n"
    "ooa streams extract mpegh-earcon INPUT NEW.s16le [--coded-stream MP4_TRACK] [--timeline programme|movie]\n"
    "    Raw MHAS or a single-stream mhm1 track. Default concatenates unmixed cues.\n"
    "    Timed cues precede their main frame. Programme uses its retained 48 kHz clock. Movie adds MP4 edits.\n"
    "ooa streams inspect dts-uhd-objects INPUT [--dts-uhd-presentation N] [--dts-source-index auto|last-index|count]\n"
    "    [--dts-new-points strict|object-defaults|point-start] [--dts-bed-order strict|mask]\n"
#ifdef OOA_HAVE_DTS_ACE
    "ooa streams inspect dts-ace INPUT [--coded-stream N [--timeline coded|movie]] [--ace-channel-mask N]\n"
    "    [--ace-source-order NAME,NAME,...] [--ace-calibration]\n"
    "DTS ACE is experimental. Multiple pairs keep coded order by default.\n"
#endif
    "ooa pack ac3|eac3|dts|dts-hd|dts-hd-2ch|truehd INPUT NEW.iec [--chunk-frames N]\n"
    "ooa pack dts-compatible INPUT NEW.iec --presentation N [--chunk-frames N]\n"
    "ooa pack dts-uhd INPUT NEW.iec --delay-factor 1|2|4|8 [--bursts-per-au 1|2|4|8]\n"
    "    [--carrier-channels 2|8] [--uhd-payload raw|fefe] [--chunk-frames N] [--coded-stream MP4_TRACK]\n"
    "Experimental DTS-UHD mappings. Defaults to raw, 4 bursts and 8 carrier channels.\n"
    "ooa unpack ac3|eac3|truehd INPUT.iec NEW.raw [--resync | --clock FILE]\n"
    "    Use - for binary stdin. Reports JSON per period. TrueHD emits whole FBA units as they finish.\n"
    "ooa unpack dts-iv INPUT.iec NEW.dts [--resync | --clock FILE]\n"
    "    Use - for binary stdin. Reports JSON per AU and any trailing three-frame pause train.\n"
    "    --resync searches for valid sequences after gaps and reports segment indices and discarded bytes.\n"
    "    --clock reads decimal rows of first_carrier_frame carrier_rate_hz carrier_channels carrier_frames.\n"
    "    LE16 capture rates: AC-3 32/44.1/48 kHz, E-AC-3 and DTS 128/176.4/192 kHz, MAT 176.4/192 kHz.\n"
    "ooa streams decode "
#ifdef OOA_HAVE_DTS_ACE
    "dts-ace|"
#endif
#ifdef OOA_HAVE_DTS
    "dts|dts-bed|"
#elif defined(OOA_HAVE_DTS_CORE)
    "dts|"
#endif
#ifdef OOA_HAVE_DTS_CORE
    "dts-native-auto|dts-core|dts-mix|dts-mono-a|dts-mono-b|dts-es|dts-xll-core|dts-xll-core-loro|dts-fixed-heights|"
#ifdef OOA_HAVE_DTS_LBR
    "dts-express|dts-express-stereo|dts-express-coded|dts-express-ecs-v1|"
#endif
#ifdef OOA_HAVE_DTS_HRA
    "dts-hra|"
#endif
#ifdef OOA_HAVE_DTS_X96
    "dts-96-24|"
#endif
#endif
    "dts-xll|dts-xll-loro INPUT NEW.f32le [--preroll N]\n"
    "XLL -loro modes require a Lo/Ro matrix covering all decoded channels in the primary group.\n"
#ifdef OOA_HAVE_DTS_CORE
    "dts-native-auto selects a channel bed from the first AU and unfolds supported fixed heights.\n"
#ifdef OOA_HAVE_DTS
    "dts unfolds supported fixed heights. dts-bed keeps the encoded channel bed.\n"
    "Both report the decoded DTS profile and use DCA numbering for XXCH joint coding.\n"
#else
    "dts selects dts-native-auto in this build.\n"
#endif
    "dts-mix requires --presentation 0..7. Set --mix-drc 0..100 for pre-mix compression (default 100).\n"
    "dts-mix --external FILE [--external-presentation N] adds an independent raw or .dtshd DTS programme.\n"
    "    Both start at their first sample, equal speakers add at unity gain, 44.1 and 48 kHz convert.\n"
#endif
    "Preroll decodes the first N complete access units without writing their PCM.\n"
#ifdef OOA_HAVE_DTS_CORE
    "For dual mono (AMODE 1), use dts-mono-a or dts-mono-b to select one programme.\n"
#endif
#ifdef OOA_HAVE_DTS_HRA
    "For dts-hra, --joint-coding local|dca selects set-local or DCA rear channel numbering.\n"
#endif
#ifdef OOA_HAVE_DTS_LBR
    "dts-express-stereo requires an embedded stereo mix in the selected LBR asset.\n"
    "dts-express-coded exports full-band slots in coding order, then LFE if present.\n"
    "For Express with LFE output, --lbr-lfe-bits 16|24 specifies the ADPCM predictor width.\n"
    "dts-express --lbr-source-order NAME,... binds full-band slots. For a multichannel ECS,\n"
    "    mark the slots outside the embedded 5.1 mix with _.\n"
    "dts-express-ecs-v1 requires --lbr-source-order NAME,... and --lbr-contributors NAME,...\n"
    "    for the experimental OOA 7.1 inverse matrix. Contributor indices start at zero.\n"
#endif
#ifdef OOA_HAVE_DTS_ACE
    "For dts-ace, --coded-stream N selects MP4 or Matroska track N on the coded timeline.\n"
    "inspect --timeline movie appends the MP4 edit or Matroska trim map after the last AU.\n"
    "decode --timeline movie applies MP4 edits. --ace-channel-mask N supplies a decimal Table B-5 mask\n"
    "    for inspect or decode. It must match udts when present.\n"
    "decode dts-ace accepts --ace-prediction uniform11 (default) or unary21 (experimental).\n"
    "Use --ace-refinement per-band (default), per-bin or per-bin-tail (experimental) for first refinement.\n"
    "Use --ace-masking peak (default) or envelope (experimental) for allocation models 0, 2 and 3.\n"
    "Use --ace-lts-flag reuse (default) or change (Table 9-41) for long-term prediction.\n"
    "Use --ace-partition joint (default), component, centered or slot (experimental) for vector splits.\n"
    "Use --ace-source-order NAME,NAME,... with short or full speaker names and _ for unknown slots.\n"
    "Complete bindings export in declared order. Partial bindings keep coded order.\n"
    "Use --ace-calibration to export unbound coded slots across stream-set regrouping for PCM matching.\n"
    "Use --ace-trace FILE to write per-stream allocation diagnostics to a new JSON Lines file.\n"
    "Use --ace-trace-failure FILE instead to record only a spectral payload error. Success leaves it empty.\n"
#endif
    "Append --coded-stream N for the original DTS, AC-3, E-AC-3 or TrueHD bytes of MKV/MP4/MOV track N.\n"
    "Uses coded order, including samples outside presentation edits.\n"
    "DTS Core, HD and Express accept raw streams or .dtshd files in coded order, including priming.\n"
    "For DTS Core, XLL and Express, --presentation 0..7 selects an independent programme\n"
    "from the highest-numbered ExSS directory.\n"
    "pack truehd accepts FBA, SMPTE-prefixed FBA or interleaved .thd+ac3 files and carries only FBA.\n"
    "IEC bursts contain compressed data, never play them as PCM.\n";
} // namespace

int ooa_streams_main(int argc, char** argv) {
    std::cout << std::boolalpha;
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    const std::string_view action = argc > 1 ? argv[1] : "";
    const std::string_view format = argc > 2 ? argv[2] : "";
    const bool inspecting = action == "inspect";
    const bool earcon = format == "mpegh-earcon";
    const bool extracting = action == "extract" && earcon;
    std::string_view earcon_time;
    const bool packing = action == "pack";
    const bool unpack_dts = action == "unpack" && format == "dts-iv";
    const bool unpacking = unpack_dts || (action == "unpack" &&
                            (format == "ac3" || format == "eac3" || format == "truehd"));
#ifdef OOA_HAVE_DTS_CORE
    using Output = dts::CoreDecoder::Output;
    struct NativeMode { std::string_view name; Output mode; const char* profile; };
    constexpr NativeMode native_modes[]{
        {"dts-core", Output::core, "native_core"},
        {"dts-mono-a", Output::mono_a, "native_mono_a"},
        {"dts-mono-b", Output::mono_b, "native_mono_b"},
        {"dts-es", Output::es, "native_es"},
#ifdef OOA_HAVE_DTS_HRA
        {"dts-hra", Output::hra, "native_hra"},
#endif
#ifdef OOA_HAVE_DTS_X96
        {"dts-96-24", Output::x96, "native_96_24"},
#endif
        {"dts-xll-core", Output::xll, "native_xll_core"},
        {"dts-xll-core-loro", Output::xll_loro, "native_xll_core_loro"},
        {"dts-fixed-heights", Output::fixed_heights, "native_fixed_heights"},
    };
    const auto native = std::ranges::find(native_modes, format, &NativeMode::name);
    std::optional<DtsPresentation> compatibility;
#ifdef OOA_HAVE_DTS
    if (format == "dts") compatibility = DtsPresentation::automatic;
    if (format == "dts-bed") compatibility = DtsPresentation::compatibility_bed;
#endif
    const bool native_auto = format == "dts-native-auto" || format == "dts" || compatibility;
    const bool native_core = native_auto || native != std::end(native_modes) || format == "dts-mix";
    auto coding = dts::core::JointCoding::automatic;
    std::string_view joint;
#else
    constexpr bool native_core = false;
#endif
#ifdef OOA_HAVE_DTS_LBR
    using LbrMix = dts::lbr::Mix;
    struct ExpressMode { std::string_view name; LbrMix mode; const char* profile; };
    constexpr ExpressMode express_modes[]{
        {"dts-express", LbrMix::original, "native_express"},
        {"dts-express-stereo", LbrMix::embedded_stereo, "native_express_stereo"},
        {"dts-express-coded", LbrMix::coded, "native_express_coded"},
        {"dts-express-ecs-v1", LbrMix::ecs_v1, "ooa_express_ecs_v1"},
    };
    const auto lbr = std::ranges::find(express_modes, format, &ExpressMode::name);
    const bool express = lbr != std::end(express_modes);
    const bool express_ecs = express && lbr->mode == LbrMix::ecs_v1;
    std::optional<std::string_view> lbr_source, lbr_contributors;
    std::optional<unsigned> lbr_lfe_bits;
#else
    constexpr bool express = false;
#endif
#ifdef OOA_HAVE_DTS_ACE
    const bool ace = format == "dts-ace";
    std::optional<dts::ace::Prediction> prediction;
    std::optional<dts::ace::LtsFlag> lts;
    std::optional<dts::ace::Masking> masking;
    std::optional<dts::ace::Refinement> refinement;
    std::optional<dts::ace::Partition> partition;
    AceInputOptions ace_input;
    AceTrace ace_trace;
#else
    constexpr bool ace = false;
#endif
#ifdef OOA_HAVE_AC4_ASF
    const bool asf = action == "decode" && (format == "ac4-asf" || format == "ac4-objects" || format == "ac4-ajoc-core"
        || format == "ac4-mix"
#ifdef OOA_HAVE_AC4_AJOC
        || format == "ac4-objects-qmf" || format == "ac4-ajoc-objects" || format == "ac4-ajoc-wet" || format == "ac4-ajoc-adaptive"
        || format == "ac4-ajoc-adaptive-core" || format == "ac4-ajoc-adaptive-core-qin" || ac4_main_format(format)
#endif
    );
#else
    constexpr bool asf = false;
#endif
#ifdef OOA_HAVE_MPEGH_FD
    bool mix_earcons = false, mae_stream = false;
    std::vector<MpeghSelection> mae_selections;
    std::optional<unsigned> downmix_id;
    const bool fd = action == "decode" && (format == "mpegh-fd" || format == "mpegh-oam" ||
                                           format == "mpegh-oam-spread" || format == "mpegh-hoa" ||
                                           format == "mpegh-bed-hoa" || format == "mpegh-mae" ||
                                           format == "mpegh-oam-mae" || format == "mpegh-oam-hoa");
#else
    constexpr bool fd = false;
#endif
    const bool fd_bed = fd && (format == "mpegh-fd" || format == "mpegh-mae");
    const bool loro = format == "dts-xll-loro";
    const bool xll = format == "dts-xll" || loro;
    const bool decoding = fd || asf || (action == "decode" && (native_core || express || ace || xll));
    std::optional<std::uint64_t> preroll;
    std::optional<unsigned> downmix_layout;
    bool downmix_eq{}, active_downmix{}, metadata_at_end{};
    std::optional<bool> movie_time;
    const bool pack_uhd = packing && format == "dts-uhd";
    const bool pack_core = packing && format == "dts-compatible";
    std::optional<unsigned> delay_factor, burst_count, carrier_channels;
    std::optional<bool> fefe;
    std::optional<std::uint16_t> chunk_frames;
    std::optional<unsigned> presentation, ac4_id, mix_drc, external_presentation;
    const char* external_path = nullptr;
#ifdef OOA_HAVE_AC4_ASF
    std::optional<Ac4Assignment> assignment;
    Ac4MixOptions mix_options;
    bool mix_mode_set{}, mix_gain_set{};
#endif
    std::optional<DtsUhdIndexWidth> source_index;
    std::optional<DtsUhdNewPoints> new_points;
    std::optional<DtsUhdBedOrder> bed_order;
    const int first_option = inspecting ? 4 : 5;
    const bool resync = unpacking && argc == first_option + 1 && std::string_view(argv[first_option]) == "--resync";
    if (resync) --argc;
    const auto is_option = [&](std::string_view arg) {
        return (fd && (arg == "--mae" || arg == "--mae-group" || arg == "--mae-switch")) ||
               arg == "--metadata" || arg == "--metadata-timing" || arg == "--assignment" ||
               arg == "--timeline" || arg == "--downmix-id" ||
               arg == "--earcon-mix" || arg == "--downmix-layout" || arg == "--downmix-eq" || arg == "--active-downmix" ||
               arg == "--preroll" || arg == "--coded-stream" ||
               arg == "--presentation" || arg == "--presentation-id" || arg == "--mix-drc" || arg == "--joint-coding" ||
               arg == "--external" || arg == "--external-presentation" ||
               arg == "--lbr-source-order" || arg == "--lbr-contributors" || arg == "--lbr-lfe-bits" ||
               arg == "--ace-prediction" || arg == "--ace-refinement" || arg == "--ace-partition" ||
               arg == "--ace-lts-flag" || arg == "--ace-masking" || arg == "--ace-source-order" ||
               arg == "--ace-trace" || arg == "--ace-trace-failure" || arg == "--ace-calibration" ||
               arg == "--ace-channel-mask" || arg == "--chunk-frames" ||
               arg == "--dts-source-index" || arg == "--dts-uhd-presentation" || arg == "--dts-new-points" ||
               arg == "--dts-bed-order" || arg == "--delay-factor" || arg == "--bursts-per-au" ||
               arg == "--carrier-channels" || arg == "--uhd-payload" || arg == "--resync" || arg == "--clock" ||
               arg == "--mix" || arg == "--associated-gain" || arg == "--mix-switch";
    };
    const char* clock_path = nullptr;
    if (unpacking && argc == first_option + 2 && std::string_view(argv[first_option]) == "--clock" &&
        !is_option(argv[first_option + 1])) {
        clock_path = argv[first_option + 1];
        argc -= 2;
    }
    if (!(inspecting || packing || unpacking || decoding || extracting) || argc < first_option ||
        ((unpacking || format == "dts-uhd-sync") && argc != first_option) ||
        std::any_of(argv + 3, argv + first_option, is_option)) {
        std::cerr << usage;
        return 2;
    }
    std::optional<unsigned> stream;
    const bool ac4_movie = inspecting && (format == "ac4" || format == "ac4-toc");
    const bool mpegh_movie = inspecting && (format == "mhas" || format == "mpegh");
    const bool coded_track = format != "dts-uhd" || packing;
    bool metadata_hex{};
    for (int next = first_option; next < argc;) {
        const int i = next++;
#ifdef OOA_HAVE_DTS_ACE
        if (ace && (decoding || inspecting) && !ace_input.calibration && std::string_view(argv[i]) == "--ace-calibration") {
            ace_input.calibration = true;
            continue;
        }
#endif
        if (fd_bed && !downmix_eq && std::string_view(argv[i]) == "--downmix-eq") {
            downmix_eq = true;
            continue;
        }
        if (fd_bed && !active_downmix && std::string_view(argv[i]) == "--active-downmix") {
            active_downmix = true;
            continue;
        }
        if (next == argc) {
            std::cerr << usage;
            return 2;
        }
        ++next;
        if (fd && !metadata_at_end && std::string_view(argv[i]) == "--metadata-timing") {
            if (std::string_view(argv[i + 1]) != "ooa-end" || fd_bed) {
                std::cerr << "expected --metadata-timing ooa-end with MPEG-H objects or HOA\n";
                return 2;
            }
            metadata_at_end = true;
            continue;
        }
        if (inspecting && format == "mpegh" && !metadata_hex && std::string_view(argv[i]) == "--metadata") {
            if (std::string_view(argv[i + 1]) != "hex") {
                std::cerr << "expected --metadata hex\n";
                return 2;
            }
            metadata_hex = true;
            continue;
        }
        if (inspecting && format == "dts-uhd-objects" && !presentation &&
            std::string_view(argv[i]) == "--dts-uhd-presentation") {
            if (parse_count(argv[i + 1], presentation) && *presentation < 32) continue;
            std::cerr << "expected a DTS-UHD selectable presentation in 0..31\n";
            return 2;
        }
        if (inspecting && format == "dts-uhd-objects" && !bed_order &&
            std::string_view(argv[i]) == "--dts-bed-order") {
            const std::string_view mode(argv[i + 1]);
            if (mode == "strict") bed_order = DtsUhdBedOrder::strict;
            else if (mode == "mask") bed_order = DtsUhdBedOrder::mask;
            else {
                std::cerr << "expected strict or mask for DTS-UHD bed order\n";
                return 2;
            }
            continue;
        }
        if (inspecting && format == "dts-uhd-objects" && !new_points &&
            std::string_view(argv[i]) == "--dts-new-points") {
            const std::string_view mode = argv[i + 1];
            if (mode == "strict") new_points = DtsUhdNewPoints::strict;
            else if (mode == "object-defaults") new_points = DtsUhdNewPoints::object_defaults;
            else if (mode == "point-start") new_points = DtsUhdNewPoints::point_start;
            else {
                std::cerr << "expected strict, object-defaults or point-start for new DTS-UHD points\n";
                return 2;
            }
            continue;
        }
        if (inspecting && format == "dts-uhd-objects" && !source_index &&
            std::string_view(argv[i]) == "--dts-source-index") {
            const std::string_view mode = argv[i + 1];
            if (mode == "auto") source_index = DtsUhdIndexWidth::automatic;
            else if (mode == "last-index") source_index = DtsUhdIndexWidth::last_index;
            else if (mode == "count") source_index = DtsUhdIndexWidth::count;
            else {
                std::cerr << "expected a DTS-UHD source index convention: auto, last-index or count\n";
                return 2;
            }
            continue;
        }
        if (pack_uhd) {
            const std::string_view opt = argv[i];
            if (opt == "--delay-factor" && !delay_factor && parse_count(argv[i + 1], delay_factor)) continue;
            if (opt == "--bursts-per-au" && !burst_count && parse_count(argv[i + 1], burst_count)) continue;
            if (opt == "--carrier-channels" && !carrier_channels && parse_count(argv[i + 1], carrier_channels)) continue;
            if (opt == "--uhd-payload" && !fefe) {
                const std::string_view value = argv[i + 1];
                if (value != "raw" && value != "fefe") {
                    std::cerr << "expected raw or fefe for the DTS-UHD payload\n";
                    return 2;
                }
                fefe = value == "fefe";
                continue;
            }
        }
        if (packing && !chunk_frames && std::string_view(argv[i]) == "--chunk-frames") {
            if (parse_count(argv[i + 1], chunk_frames) && *chunk_frames) continue;
            std::cerr << "expected a carrier frame count in 1..65535\n";
            return 2;
        }
#ifdef OOA_HAVE_DTS_HRA
        if (decoding && format == "dts-hra" && joint.empty() && std::string_view(argv[i]) == "--joint-coding") {
            joint = argv[i + 1];
            if (joint == "local") coding = dts::core::JointCoding::local;
            else if (joint == "dca") coding = dts::core::JointCoding::dca;
            else {
                std::cerr << "expected local or dca for XXCH joint coding\n";
                return 2;
            }
            continue;
        }
#endif
        if (decoding && format == "dts-mix" && !external_path && std::string_view(argv[i]) == "--external" &&
            !is_option(argv[i + 1])) {
            external_path = argv[i + 1];
            continue;
        }
        if (decoding && format == "dts-mix" && !external_presentation &&
            std::string_view(argv[i]) == "--external-presentation") {
            if (parse_count(argv[i + 1], external_presentation) && *external_presentation < 8) continue;
            std::cerr << "expected a zero-based external DTS presentation index\n";
            return 2;
        }
        if (decoding && format == "dts-mix" && !mix_drc && std::string_view(argv[i]) == "--mix-drc") {
            if (parse_count(argv[i + 1], mix_drc) && *mix_drc <= 100) continue;
            std::cerr << "expected a pre-mix DRC percentage in 0..100\n";
            return 2;
        }
        if (((decoding && (express || native_core || xll)) || pack_core) &&
            !presentation && std::string_view(argv[i]) == "--presentation") {
            if (parse_count(argv[i + 1], presentation) && *presentation < 8) continue;
            std::cerr << "expected a zero-based DTS presentation index\n";
            return 2;
        }
#ifdef OOA_HAVE_DTS_LBR
        if (decoding && express && lbr->mode != LbrMix::embedded_stereo && !lbr_lfe_bits &&
            std::string_view(argv[i]) == "--lbr-lfe-bits") {
            if (parse_count(argv[i + 1], lbr_lfe_bits) && (*lbr_lfe_bits == 16 || *lbr_lfe_bits == 24)) continue;
            std::cerr << "expected 16 or 24 for --lbr-lfe-bits\n";
            return 2;
        }
        if (decoding && (format == "dts-express" || express_ecs) && !lbr_source &&
            std::string_view(argv[i]) == "--lbr-source-order") {
            lbr_source = argv[i + 1];
            continue;
        }
        if (decoding && express_ecs && !lbr_contributors && std::string_view(argv[i]) == "--lbr-contributors") {
            lbr_contributors = argv[i + 1];
            continue;
        }
#endif
#ifdef OOA_HAVE_DTS_ACE
        if ((decoding || inspecting) && ace && !ace_input.mask && std::string_view(argv[i]) == "--ace-channel-mask") {
            if (parse_count(argv[i + 1], ace_input.mask) && dts::valid_ace_channel_mask(*ace_input.mask)) continue;
            std::cerr << "expected a decimal ACE channel mask (Table B-5)\n";
            return 2;
        }
        if ((decoding || inspecting) && ace && !ace_input.source && std::string_view(argv[i]) == "--ace-source-order") {
            ace_input.source = argv[i + 1];
            continue;
        }
        if (decoding && ace && !ace_trace.path &&
            (std::string_view(argv[i]) == "--ace-trace" || std::string_view(argv[i]) == "--ace-trace-failure") &&
            !is_option(argv[i + 1])) {
            ace_trace = {argv[i + 1], std::string_view(argv[i]) == "--ace-trace-failure"};
            continue;
        }
        if (decoding && ace && !prediction && std::string_view(argv[i]) == "--ace-prediction") {
            const std::string_view value = argv[i + 1];
            if (value == "uniform11") prediction = dts::ace::Prediction::uniform11;
            else if (value == "unary21") prediction = dts::ace::Prediction::unary21;
            else {
                std::cerr << "expected uniform11 or unary21 for ACE prediction\n";
                return 2;
            }
            continue;
        }
        if (decoding && ace && !masking && std::string_view(argv[i]) == "--ace-masking") {
            const std::string_view value = argv[i + 1];
            if (value == "peak") masking = dts::ace::Masking::peak;
            else if (value == "envelope") masking = dts::ace::Masking::envelope;
            else {
                std::cerr << "expected peak or envelope for ACE masking\n";
                return 2;
            }
            continue;
        }
        if (decoding && ace && !lts && std::string_view(argv[i]) == "--ace-lts-flag") {
            const std::string_view value = argv[i + 1];
            if (value == "reuse") lts = dts::ace::LtsFlag::reuse;
            else if (value == "change") lts = dts::ace::LtsFlag::change;
            else {
                std::cerr << "expected reuse or change for the ACE LTS flag\n";
                return 2;
            }
            continue;
        }
        if (decoding && ace && !refinement && std::string_view(argv[i]) == "--ace-refinement") {
            const auto mode = std::ranges::find(ace_refinements, std::string_view(argv[i + 1]));
            if (mode == std::end(ace_refinements)) {
                std::cerr << "expected per-band, per-bin or per-bin-tail for ACE refinement\n";
                return 2;
            }
            refinement = static_cast<dts::ace::Refinement>(mode - ace_refinements);
            continue;
        }
        if (decoding && ace && !partition && std::string_view(argv[i]) == "--ace-partition") {
            const auto mode = std::ranges::find(ace_partitions, std::string_view(argv[i + 1]));
            if (mode == std::end(ace_partitions)) {
                std::cerr << "expected joint, component, centered or slot for ACE partition\n";
                return 2;
            }
            partition = static_cast<dts::ace::Partition>(mode - ace_partitions);
            continue;
        }
#endif
#ifdef OOA_HAVE_AC4_ASF
        if (asf && format == "ac4-mix" && !mix_mode_set && std::string_view(argv[i]) == "--mix") {
            const auto mode = std::ranges::find(ac4_mix_modes, std::string_view(argv[i + 1]));
            if (mode == std::end(ac4_mix_modes)) {
                std::cerr << "expected --mix main, associated or combined\n";
                return 2;
            }
            mix_options.mode = static_cast<ac4::AssociatedMix::Mode>(mode - ac4_mix_modes);
            mix_mode_set = true;
            continue;
        }
        if (asf && format == "ac4-mix" && !mix_gain_set && std::string_view(argv[i]) == "--associated-gain") {
            char* end = nullptr;
            errno = 0;
            const double db = std::strtod(argv[i + 1], &end);
            if (end == argv[i + 1] || *end || errno == ERANGE || std::isnan(db) || db > 0) {
                std::cerr << "expected an associated gain in dB, at most 0\n";
                return 2;
            }
            mix_options.associated_gain_db = db;
            mix_gain_set = true;
            continue;
        }
        if (asf && format == "ac4-mix" && mix_options.switches.empty() && std::string_view(argv[i]) == "--mix-switch") {
            if (parse_mix_switches(argv[i + 1], mix_options)) continue;
            std::cerr << "expected --mix-switch AU:MODE[,AU:MODE...] in increasing AU order\n";
            return 2;
        }
        if (asf && (format == "ac4-objects" || format == "ac4-objects-qmf" || ac4_main_format(format) ||
                    format == "ac4-ajoc-adaptive-core" || format == "ac4-ajoc-adaptive-core-qin" ||
                    format == "ac4-ajoc-objects" || format == "ac4-ajoc-wet" || format == "ac4-ajoc-adaptive") &&
            !assignment && std::string_view(argv[i]) == "--assignment") {
            const std::string_view mode(argv[i + 1]);
            if (mode == "dynamic" && ac4_main_format(format)) {
                std::cerr << format << " requires declared or distributed assignments\n";
                return 2;
            }
            if (mode == "dynamic") assignment = Ac4Assignment::dynamic;
            else if (mode == "declared") assignment = Ac4Assignment::declared;
            else if (mode == "distributed") assignment = Ac4Assignment::distributed;
            else {
                std::cerr << "expected --assignment dynamic, declared or distributed\n";
                return 2;
            }
            continue;
        }
#endif
        if (asf && !presentation && !ac4_id &&
            (std::string_view(argv[i]) == "--presentation" || std::string_view(argv[i]) == "--presentation-id")) {
            auto& selector = std::string_view(argv[i]) == "--presentation" ? presentation : ac4_id;
            if (parse_count(argv[i + 1], selector)) continue;
            std::cerr << "expected an unsigned AC-4 presentation index or ID\n";
            return 2;
        }
        if (earcon && earcon_time.empty() && std::string_view(argv[i]) == "--timeline") {
            earcon_time = argv[i + 1];
            if (earcon_time != "programme" && earcon_time != "movie") {
                std::cerr << "expected --timeline programme or movie for MPEG-H earcons\n";
                return 2;
            }
            continue;
        }
        if ((asf || fd || ((decoding || inspecting) && ace)) && !movie_time && std::string_view(argv[i]) == "--timeline") {
            const std::string_view value(argv[i + 1]);
            if (value != "coded" && value != "movie") {
                std::cerr << "expected --timeline coded or movie\n";
                return 2;
            }
            movie_time = value == "movie";
            continue;
        }
        if (coded_track && !stream && std::string_view(argv[i]) == "--coded-stream") {
            if (parse_count(argv[i + 1], stream)) continue;
            std::cerr << "expected a zero-based stream index\n";
            return 2;
        }
#ifdef OOA_HAVE_MPEGH_FD
        if (fd && !mae_stream && std::string_view(argv[i]) == "--mae") {
            if (mae_selections.empty() && std::string_view(argv[i + 1]) == "stream") {
                mae_stream = true;
                continue;
            }
            if (parse_mae_selection(argv[i + 1], mae_selections)) continue;
            std::cerr << "expected --mae stream or --mae [AU:]initial|default|0..31 in increasing AU order\n";
            return 2;
        }
        if (fd && (std::string_view(argv[i]) == "--mae-group" || std::string_view(argv[i]) == "--mae-switch")) {
            const bool is_switch = std::string_view(argv[i]) == "--mae-switch";
            if (!mae_selections.empty() && parse_mae_control(argv[i + 1], is_switch, mae_selections.back())) continue;
            std::cerr << "expected --mae before a group or switch ID with on, off, gain=DB or switch member=N\n";
            return 2;
        }
        if (fd && !downmix_id && std::string_view(argv[i]) == "--downmix-id") {
            if (parse_count(argv[i + 1], downmix_id) && *downmix_id < 128) continue;
            std::cerr << "expected an MPEG-H downmix ID in 0..127\n";
            return 2;
        }
        if (fd_bed && !mix_earcons && std::string_view(argv[i]) == "--earcon-mix") {
            if (std::string_view(argv[i + 1]) != "ooa-v1") {
                std::cerr << "expected --earcon-mix ooa-v1\n";
                return 2;
            }
            mix_earcons = true;
            continue;
        }
#endif
        if (fd_bed && !downmix_layout && std::string_view(argv[i]) == "--downmix-layout") {
            if (parse_count(argv[i + 1], downmix_layout) && *downmix_layout > 0 && *downmix_layout < 64) continue;
            std::cerr << "expected an MPEG-H downmix target layout in 1..63\n";
            return 2;
        }
        if (decoding && !preroll && std::string_view(argv[i]) == "--preroll") {
            if (parse_count(argv[i + 1], preroll)) continue;
            std::cerr << "expected a non-negative preroll access unit count\n";
            return 2;
        }
        std::cerr << usage;
        return 2;
    }
#ifdef OOA_HAVE_MPEGH_FD
    std::optional<mpegh::InteractionOptions> mae;
    if (mae_stream || !mae_selections.empty() || format == "mpegh-mae" || format == "mpegh-oam-mae") {
        mae.emplace().downmix_id = downmix_id;
    } else if (downmix_id) {
        std::cerr << "--downmix-id requires MPEG-H MAE selection\n";
        return 2;
    }
#endif
    if ((downmix_eq || active_downmix) && !downmix_layout) {
        std::cerr << (downmix_eq ? "--downmix-eq" : "--active-downmix") << " requires --downmix-layout\n";
        return 2;
    }
    if (earcon_time == "movie" && !stream) {
        std::cerr << "earcon movie timeline requires --coded-stream\n";
        return 2;
    }
#ifdef OOA_HAVE_DTS_LBR
    if (express_ecs && (!lbr_source || !lbr_contributors)) {
        std::cerr << "dts-express-ecs-v1 requires --lbr-source-order and --lbr-contributors\n";
        return 2;
    }
#endif
    if (movie_time && (!stream || (*movie_time && preroll.value_or(0)))) {
        std::cerr << "--timeline requires --coded-stream, movie edits replace manual preroll\n";
        return 2;
    }
    std::optional<iec::UhdSequence> uhd;
    if ((pack_core || (decoding && format == "dts-mix")) && !presentation) {
        std::cerr << format << " requires --presentation 0..7\n";
        return 2;
    }
    if (external_presentation && !external_path) {
        std::cerr << "--external-presentation requires --external\n";
        return 2;
    }
    if (pack_uhd) {
        uhd = iec::UhdSequence{carrier_channels.value_or(8), burst_count.value_or(4), delay_factor.value_or(0),
                               fefe.value_or(false)};
        if (!uhd->valid()) {
            std::cerr << "expected --delay-factor and bursts per AU in 1,2,4,8 and 2 or 8 carrier channels\n";
            return 2;
        }
    }
    std::FILE* output{};
    try {
        std::ostringstream summary;
        MetadataInspection inspector;
        if (metadata_hex) inspector.emplace();
        if (!inspecting) {
            output = std::fopen(argv[4], "wbx");
            if (!output) throw std::runtime_error("expected a new writable output file");
        }
        if (unpacking) {
#ifdef SIGPIPE
            // A closed report pipe must unwind through output-file cleanup.
            std::signal(SIGPIPE, SIG_IGN);
#endif
            unpack_iec(argv[3], output, format, resync, clock_path);
        } else if (extracting || (inspecting && earcon)) {
            earcons(argv[3], stream, output, summary, earcon_time);
        } else if (ac4_movie && stream) {
            visit_movie(argv[3], *stream, format == "ac4-toc", ac4::read_mp4, &ac4::Mp4Summary::ac4, inspect_ac4_track);
        } else if (mpegh_movie && stream) {
            visit_movie(argv[3], *stream, format == "mpegh", mpegh::read_mp4, &mpegh::Mp4Summary::mpegh,
                        [&](const auto& track, const auto& read, bool detailed, unsigned) {
                inspect_mpegh_track(track, read, detailed, inspector);
                const auto& last = track.samples.back();
                finish_metadata(inspector, last.offset + last.size);
            });
#ifdef OOA_HAVE_MPEGH_FD
        } else if (fd) {
            decode_mpegh(argv[3], stream, output, format, mae, mae_selections, downmix_layout, preroll.value_or(0),
                         movie_time.value_or(false), mix_earcons, downmix_eq, active_downmix, metadata_at_end, summary);
#endif
#ifdef OOA_HAVE_AC4_ASF
        } else if (asf && format == "ac4-mix") {
            mix_options.stream = stream;
            mix_options.movie_time = movie_time.value_or(false);
            mix_options.index = presentation;
            mix_options.id = ac4_id;
            decode_ac4_mix(argv[3], output, preroll.value_or(0), mix_options, summary);
        } else if (asf) {
            decode_asf(argv[3], stream, output, format, preroll.value_or(0), movie_time.value_or(false),
                       presentation, ac4_id, assignment.value_or(ac4_main_format(format) ?
                           Ac4Assignment::declared : Ac4Assignment::dynamic), summary);
#endif
        } else if (inspecting) {
            Input input(argv[3], format, stream);
#ifdef OOA_HAVE_DTS_ACE
            if (ace) inspect_ace(input, ace_input, movie_time.value_or(false));
            else
#endif
            if (format == "dts-uhd-sync") inspect_uhd_sync(input);
            else if (format == "dts-uhd-objects")
                inspect_uhd_objects(input, source_index.value_or(DtsUhdIndexWidth::automatic), presentation,
                                    new_points.value_or(DtsUhdNewPoints::strict), bed_order.value_or(DtsUhdBedOrder::strict));
            else inspect(input, format, inspector);
        } else {
            Input input(argv[3], decoding && !ace ? "dts" : format, stream);
            if (packing) pack(input, output, format, summary, chunk_frames.value_or(0), uhd, presentation);
#ifdef OOA_HAVE_DTS_ACE
            else if (ace) {
                dts::ace::DecodeOptions options;
                if (prediction) options.prediction = *prediction;
                if (lts) options.lts_flag = *lts;
                if (refinement) options.refinement = *refinement;
                if (partition) options.partition = *partition;
                if (masking) options.masking = *masking;
                decode_ace(input, output, preroll, movie_time.value_or(false), options, ace_input, ace_trace, summary);
            }
#endif
#ifdef OOA_HAVE_DTS_CORE
            else if (native_auto)
                decode(input, output, dts::NativeAutoDecoder{input.core_selection(presentation), compatibility},
                       preroll, summary);
            else if (format == "dts-mix") {
                std::optional<ExternalMix> external;
                if (external_path) external.emplace(external_path, external_presentation.value_or(0), mix_drc.value_or(100));
                decode(input, output, dts::ExssMixDecoder{*presentation, mix_drc.value_or(100), true}, preroll, summary,
                       "native_exss_mix", {}, external ? &*external : nullptr);
            }
            else if (native_core)
                decode(input, output, dts::CoreDecoder{native->mode, coding, input.core_selection(presentation)},
                       preroll, summary, native->profile, joint);
#endif
#ifdef OOA_HAVE_DTS_LBR
            else if (express) {
                dts::LbrOrder order;
                if (lbr_source) order.source = cli::source_order(*lbr_source, 10);
                if (lbr_contributors) order.contributors = cli::source_order(*lbr_contributors, 8);
                const auto name = lbr_source && !express_ecs ? "native_express_ordered" : lbr->profile;
                decode(input, output, dts::LbrDecoder{presentation, lbr->mode, std::move(order), lbr_lfe_bits},
                       preroll, summary, name);
            }
#endif
            else {
                using XllOutput = dts::XllBedDecoder::Output;
                decode(input, output, dts::XllBedDecoder{presentation, loro ? XllOutput::loro : XllOutput::bed},
                       preroll, summary, loro ? "native_xll_loro" : "native_xll_bed");
            }
        }
        if (output) {
            const int error = std::fclose(output);
            output = nullptr;
            if (error) {
                std::remove(argv[4]);
                throw std::runtime_error("close failed");
            }
            std::cout << summary.str();
        }
        return std::cout.flush() ? 0 : 1;
    } catch (const std::exception& error) {
        if (output) {
            std::fclose(output);
            std::remove(argv[4]);
        }
        std::cerr << error.what() << '\n';
        return 1;
    }
}
