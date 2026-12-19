// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_probe.hpp>
#include <ooa/dts_access_unit.hpp>
#include <ooa/dts_decoder.hpp>
#include "../src/dts/hd_objects.hpp"
#include "../src/dts/lbr_clock.hpp"
#include "../src/dts/lbr_frame.hpp"
#ifdef OOA_HAVE_DTS_ACE
#include "../src/dts/ace.hpp"
#include "../src/dts/ace_layout.hpp"
#endif
#include "../src/dts/uhd_mp4.hpp"
#include "../src/transport/dts_uhd_burst.hpp"
#include "../src/dts/xll_bed.hpp"
#ifdef OOA_HAVE_DTS_CORE
#include "../src/dts/core.hpp"
#include "../src/dts/exss_mix.hpp"
#endif
#ifdef OOA_HAVE_DTS_LBR
#include "../src/dts/lbr.hpp"
#endif
#include <ooa/dts_uhd_probe.hpp>
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/eac3_access_unit.hpp>
#include <ooa/mhas_probe.hpp>
#include <ooa/transport.h>

#ifdef OOA_HAVE_CODED_TRACK
#include "../src/cli/media.hpp"
#endif

#include <algorithm>
#include <bit>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

[[noreturn]] void fail(std::uint64_t offset, std::string_view reason) {
    throw std::runtime_error("byte " + std::to_string(offset) + ": " + std::string(reason));
}

#ifdef OOA_HAVE_CODED_TRACK
cli::PacketCodec track_codec(std::string_view name) {
    using Params = const AVCodecParameters&;
    if (name == "dts" || name == "dts-compatible" || name == "dts-hd" || name == "dts-hd-2ch" || name == "dts-ace")
        return {"DTS", [](Params p) { return p.codec_id == AV_CODEC_ID_DTS; }, nullptr, true};
    if (name == "truehd")
        return {"TrueHD", [](Params p) { return p.codec_id == AV_CODEC_ID_TRUEHD; }, nullptr, true};
    if (name == "ac3")
        return {"AC-3", [](Params p) { return p.codec_id == AV_CODEC_ID_AC3; }, nullptr, true};
    if (name == "eac3")
        return {"E-AC-3", [](Params p) { return p.codec_id == AV_CODEC_ID_EAC3; }, nullptr, true};
    throw std::runtime_error("expected a DTS, TrueHD, AC-3 or E-AC-3 track");
}
#endif

// Preserve lookahead across elementary units, reading one chunk or demuxed
// packet at a time. Offsets always refer to the selected elementary stream.
class Input {
    std::ifstream file_;
    std::optional<dts::Mp4Track> uhd_track_;
    std::size_t uhd_next_{};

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
            throw std::runtime_error(type == dts::UhdTrackType::ace ? "expected a DTS-UHD Profile 2 track"
                                                                     : "expected a DTS-UHD track");
        }
        uhd_track_ = std::move(*track);
        return true;
    }
#ifdef OOA_HAVE_CODED_TRACK
    std::optional<cli::InputFile> track_;
    cli::Packet packet_;
#endif
    bool end_{};
    std::vector<std::uint8_t> buffer_;
    std::size_t first_{};

public:
    std::uint64_t offset{};

    Input(const char* path, [[maybe_unused]] std::string_view format,
          [[maybe_unused]] std::optional<unsigned> stream) {
        if (stream && format == "dts-uhd") {
            if (!open_uhd_track(path, *stream, dts::UhdTrackType::transport))
                throw std::runtime_error("expected a DTS-UHD MP4 input");
            return;
        }
        if (stream && format == "dts-ace" && open_uhd_track(path, *stream, dts::UhdTrackType::ace)) return;
#ifdef OOA_HAVE_CODED_TRACK
        if (stream) {
            // Keep the original sample sequence, including MP4 pre-roll. A
            // coded stream has no presentation timeline or playback cuts.
            track_.emplace(path, stream, track_codec(format));
            if (!track_->matroska() && !track_->mov())
                throw std::runtime_error("expected a Matroska, MP4 or MOV track");
            packet_ = cli::make_packet();
            return;
        }
#elif defined(OOA_HAVE_DTS_ACE)
        if (stream) throw std::runtime_error("expected a DTS-UHD MP4 input");
#endif
        file_.open(path, std::ios::binary);
        if (!file_) throw std::runtime_error("cannot open input");
    }
    bool eof() const { return end_; }
    Bytes view() const { return Bytes(buffer_).subspan(first_); }
    void advance(std::size_t count) {
        offset += count;
        first_ += count;
    }
    void read() {
        buffer_.erase(buffer_.begin(), buffer_.begin() + first_);
        first_ = 0;
        if (uhd_track_) {
            end_ = uhd_next_ == uhd_track_->samples.size();
            if (end_) return;
            const auto& sample = uhd_track_->samples[uhd_next_++];
            buffer_.resize(sample.size);
            file_.seekg(static_cast<std::streamoff>(sample.offset));
            if (!file_.read(reinterpret_cast<char*>(buffer_.data()), sample.size))
                fail(sample.offset, "cannot read DTS-UHD sample");
            return;
        }
#ifdef OOA_HAVE_CODED_TRACK
        if (track_) {
            end_ = !track_->read_demuxed(packet_.get());
            if (!end_) buffer_.insert(buffer_.end(), packet_->data, packet_->data + packet_->size);
            return;
        }
#endif
        const auto n = buffer_.size();
        constexpr std::size_t chunk = 32768;
        buffer_.resize(n + chunk);
        file_.read(reinterpret_cast<char*>(buffer_.data() + n), chunk);
        end_ = file_.eof();
        if (file_.bad() || (file_.fail() && !eof())) fail(offset + n, "read failed");
        buffer_.resize(n + static_cast<std::size_t>(file_.gcount()));
    }
    Bytes peek(std::size_t count) {
        while (view().size() < count && !eof()) read();
        return view();
    }
    bool next() {
        if (!peek(1).empty()) return true;
        if (!offset) fail(0, "empty input");
        return false;
    }

    // Called at a nonempty unit boundary. Incomplete units at EOF fail in the probe.
    template<class Probe>
    auto parse(Probe probe) {
        for (;;) {
            auto result = probe(view(), eof());
            if (!result.error.empty()) {
                std::size_t position = 0;
                if constexpr (requires { result.byte_offset; }) position = result.byte_offset;
                fail(offset + position, result.error);
            }
            if (result.consumed_bytes) return result;
            read();
        }
    }
    const dts::Mp4Sample* uhd_sample() const {
        return uhd_track_ ? &uhd_track_->samples[uhd_next_ - 1] : nullptr;
    }

    std::size_t uhd_size(dts::UhdFramer& framer) {
        const auto* sample = uhd_sample();
        const auto unit = parse([&](Bytes b, bool end) { return framer.probe(b, end || sample != nullptr); });
        if (sample) {
            const auto& config = uhd_track_->entries.front();
            if (unit.consumed_bytes != sample->size || unit.sync != sample->sync ||
                unit.full_channel != (config.profile == 2) || unit.clock != config.clock_rate ||
                unit.ticks != config.frame_ticks || unit.sample_rate != config.sample_rate)
                fail(sample->offset, "DTS-UHD access unit disagrees with MP4 sample or udts");
        }
        return unit.consumed_bytes;
    }

#ifdef OOA_HAVE_DTS_ACE
    auto parse_ace(DtsUhdProbe& probe, dts::ace::Format& format) {
        // One complete AU per sample. A short sample cannot borrow bytes
        // from its neighbour, even when the file stores them back to back.
        const auto* sample = uhd_sample();
        const auto frame = parse([&](Bytes b, bool end) {
            return probe.probe_frame(b, end || sample != nullptr);
        }).frame;
        auto packet = dts::ace::parse_packet(frame, view().first(frame.frame_bytes), format);
        if (sample) {
            const auto& config = uhd_track_->entries.front();
            if (frame.frame_bytes != sample->size || frame.sync_frame != sample->sync ||
                frame.sample_rate != config.sample_rate ||
                (frame.sync_frame && !dts::matches_ace_layout(config, packet.layout)))
                fail(sample->offset, "ACE access unit disagrees with MP4 sample or udts");
        }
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

void print_lbr(Bytes data, std::size_t header, const DtsHdFrame& hd) {
    const auto kind = header == 16 ? "init" : header ? "sync" : "continuation";
    std::cout << R"(,"lbr":{"header":")" << kind << '"';
    if (header == 16) {
        const auto init = dts::lbr::read_initialization(data.first<16>());
        constexpr const char* ratios[]{"reserved", "2/3", "1/2", "1/3", "1/4", "1", "1/8", "reserved"};
        std::cout << R"(,"major":)" << (init.version >> 8) << R"(,"minor":)" << (init.version & 255)
                  << R"(,"speaker_mask":)" << init.groups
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
    } catch (std::string_view reason) {
        std::cout << R"(,"chunk_error":")" << reason << '"';
    }
    std::cout << '}';
}

void print_dts(const DtsAccessUnitResult& au, Bytes packet) {
    if (au.has_core()) {
        constexpr const char* packings[]{"be16", "le16", "be14", "le14"};
        const auto& core = au.core;
        std::cout << R"(,"core_bytes":)" << core.frame_bytes
                  << R"(,"packing":")" << packings[static_cast<unsigned>(core.packing)]
                  << R"(","core_rate_hz":)" << core.sample_rate << R"(,"core_samples":)" << core.samples
                  << R"(,"audio_mode":)" << core.audio_mode << R"(,"lfe":)" << core.lfe;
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
                          component.header_bytes, hd);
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

const char* role_name(SpeakerRole role);

void print_uhd_speakers(const SpeakerLayout& speakers) {
    std::cout << '[';
    for (std::size_t i = 0; i < speakers.size(); ++i)
        std::cout << (i ? ",\"" : "\"") << role_name(speakers[i].role) << '"';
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
        if (frame.time_code) std::cout << R"(,"time_code":)" << *frame.time_code;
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

void inspect(Input& input, std::string_view format) {
    DtsUhdProbe uhd;
    while (input.next()) {
        std::size_t bytes{};
        if (format == "dts") {
            auto au = input.parse(dts::inspect_exss_chain);
            bytes = au.consumed_bytes;
            if (au.hd.multiple_assets()) {
                const auto exss = input.view().subspan(au.exss_offset, au.hd.byte_count);
                for (auto& asset : std::span(au.hd.assets).first(au.hd.asset_count))
                    if (const auto error = dts::inspect_components(asset, exss); !error.empty())
                        fail(input.offset + au.exss_offset + asset.byte_offset, error);
            }
            std::cout << R"({"offset":)" << input.offset;
            print_dts(au, input.view().first(bytes));
        } else if (format == "dts-uhd") {
            const auto frame = input.parse([&](Bytes b, bool end) { return uhd.probe_frame(b, end); }).frame;
            bytes = frame.frame_bytes;
            std::cout << R"({"offset":)" << input.offset << R"(,"sync":)" << frame.sync_frame
                      << R"(,"sample_rate":)" << frame.sample_rate << R"(,"samples":)" << frame.samples
                      << R"(,"ftoc_bytes":)" << frame.ftoc_bytes << R"(,"metadata_bytes":)" << frame.metadata_bytes
                      << R"(,"audio_bytes":)" << frame.audio_bytes;
        } else if (format == "ac4") {
            const auto frame = input.parse(probe_ac4_frame).frame;
            bytes = frame.byte_count;
            std::cout << R"({"offset":)" << input.offset << R"(,"version":)" << frame.bitstream_version
                      << R"(,"sequence":)" << frame.sequence_counter << R"(,"sample_rate":)" << frame.sample_rate
                      << R"(,"rate_num":)" << frame.frame_rate_num << R"(,"rate_den":)" << frame.frame_rate_den
                      << R"(,"presentations":)" << frame.presentations << R"(,"crc":)" << frame.crc_present;
        } else if (format == "mhas") {
            const auto packet = input.parse(probe_mhas_packet).packet;
            bytes = packet.header_bytes + packet.payload.size();
            std::cout << R"({"offset":)" << input.offset << R"(,"type":)" << packet.type
                      << R"(,"label":)" << packet.label << R"(,"header_bytes":)" << packet.header_bytes;
        } else throw std::runtime_error("unknown inspection format");
        std::cout << R"(,"bytes":)" << bytes << "}\n";
        input.advance(bytes);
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
    const unsigned minor = presentation ? 4 : uhd ? 3 : type == OOA_TRANSPORT_DTS_HD_2CH ? 2 : chunk_frames ? 1 : 0;
    if (ooa_transport_get_api(1, minor, sizeof(api), &api) != OOA_TRANSPORT_OK)
        throw std::runtime_error("transport ABI unavailable");
    const auto opened = presentation ? api.create_dts_compatible(*presentation, &handle)
                      : uhd ? api.create_dts_uhd(uhd->channels, uhd->count, uhd->delay_factor, &handle)
                            : api.create(type, &handle);
    if (opened != OOA_TRANSPORT_OK) throw std::runtime_error("could not open the transport worker");
    const std::unique_ptr<ooa_transport, decltype(api.destroy)> owner(handle, api.destroy);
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
        if (status == OOA_TRANSPORT_REJECTED) fail(result.error_offset, result.error);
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
    while (input.next()) {
        std::uint32_t size{};
        if (type == OOA_TRANSPORT_TRUEHD_MAT) {
            const auto header = input.peek(2);
            if (header.size() < 2) fail(input.offset, "truncated TrueHD length");
            size = 2u * ((header[0] & 15u) * 256u + header[1]);
            if (size < 8 || input.peek(size).size() < size) fail(input.offset, "invalid TrueHD length");
        } else if (type == OOA_TRANSPORT_AC3) {
            size = ac3_unit(input, format == "eac3");
        } else if (uhd) {
            size = static_cast<std::uint32_t>(input.uhd_size(framer));
        } else {
            const auto inspect = presentation ? dts::inspect_programmes : inspect_dts_access_unit;
            size = static_cast<std::uint32_t>(input.parse(inspect).consumed_bytes);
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
    if (presentation) summary << R"(,"core_presentation":)" << *presentation;
    if (uhd)
        summary << R"(,"bursts_per_au":)" << uhd->count << R"(,"delay_factor":)" << uhd->delay_factor;
    if (chunk_frames)
        summary << R"(,"chunk_frames":)" << chunk_frames << R"(,"output_reads":)" << reads
                << R"(,"carrier_frames":)" << delivered;
    summary << "}\n";
}

const char* role_name(SpeakerRole role) {
    using enum SpeakerRole;
    switch (role) {
    case front_left: return "FL";
    case front_right: return "FR";
    case centre: return "FC";
    case lfe: return "LFE";
    case surround_left: return "Ls";
    case surround_right: return "Rs";
    case side_left: return "Lss";
    case side_right: return "Rss";
    case rear_left: return "Lsr";
    case rear_right: return "Rsr";
    case back_centre: return "BC";
    case front_left_of_centre: return "FLC";
    case front_right_of_centre: return "FRC";
    case top_front_left: return "TFL";
    case top_front_right: return "TFR";
    case top_front_centre: return "TFC";
    case top_centre: return "TC";
    case top_middle_left: return "TML";
    case top_middle_right: return "TMR";
    case wide_left: return "WL";
    case wide_right: return "WR";
    case lfe2: return "LFE2";
    case top_rear_left: return "TBL";
    case top_rear_right: return "TBR";
    case top_rear_centre: return "TBC";
    case bottom_front_centre: return "BFC";
    case bottom_front_left: return "BFL";
    case bottom_front_right: return "BFR";
    default: throw std::runtime_error("unknown output speaker");
    }
}

void write_pcm(std::FILE* output, std::span<float> samples) {
    static_assert(sizeof(float) == 4);
    if constexpr (std::endian::native == std::endian::big) {
        auto data = std::as_writable_bytes(std::span(samples));
        for (std::size_t i = 0; i < data.size(); i += 4)
            std::reverse(data.begin() + i, data.begin() + i + 4);
    }
    write_bytes(output, samples.data(), samples.size() * sizeof(float));
}

#ifdef OOA_HAVE_DTS_ACE
SpeakerLayout ace_source_order(std::string_view names, const SpeakerLayout& layout) {
    SpeakerLayout source;
    for (;;) {
        const auto end = names.find(',');
        const auto speaker = std::ranges::find_if(layout, [&](const Speaker& s) {
            return names.substr(0, end) == role_name(s.role);
        });
        if (speaker == layout.end() || source.size() == layout.size())
            throw std::runtime_error("expected coded speaker names from declared_speakers");
        source.push_back(*speaker);
        if (end == names.npos) return source;
        names.remove_prefix(end + 1);
    }
}

void print_ace_layout(std::ostream& summary, const dts::ace::Format& format, const SpeakerLayout& layout,
                      const dts::ace::ChannelOrder& order) {
    summary << R"(,"declared_speakers":[)";
    for (std::size_t i = 0; i < layout.size(); ++i)
        summary << (i ? ",\"" : "\"") << role_name(layout[i].role) << '"';
    summary << R"(],"declared_positions":)";
    print_speaker_positions(summary, layout);
    const bool supplied = !order.source_for_output.empty();
    const bool complete = std::ranges::all_of(order.coded_roles, [](auto r) { return r.has_value(); });
    summary << R"(,"binding":")" << (supplied ? "external" : complete ? "unique" : "partial")
            << R"(","coded_speakers":[)";
    for (std::size_t i = 0; i < order.coded_roles.size(); ++i) {
        if (i) summary << ',';
        if (const auto role = order.coded_roles[i]) summary << '"' << role_name(*role) << '"';
        else summary << "null";
    }
    summary << R"(],"speakers":)";
    if (complete) {
        summary << '[';
        for (std::size_t i = 0; i < layout.size(); ++i)
            summary << (i ? ",\"" : "\"") << role_name(supplied ? layout[i].role : *order.coded_roles[i]) << '"';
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

void inspect_ace(Input& input) try {
    DtsUhdProbe probe;
    dts::ace::Format previous;
    std::cout << std::setprecision(17);
    while (input.next()) {
        const auto [frame, packet] = input.parse_ace(probe, previous);
        std::cout << R"({"offset":)" << input.offset;
        if (const auto* sample = input.uhd_sample()) std::cout << R"(,"source_byte":)" << sample->offset;
        std::cout << R"(,"bytes":)" << frame.frame_bytes
                  << R"(,"sync":)" << frame.sync_frame << R"(,"sample_rate":)" << frame.sample_rate
                  << R"(,"samples":)" << frame.samples << R"(,"audio_bytes":)" << frame.audio_bytes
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
        if (frame.sync_frame) print_ace_layout(std::cout, previous, packet.layout, dts::ace::channel_order(packet));
        std::cout << "}\n";
        input.advance(frame.frame_bytes);
    }
} catch (std::string_view error) {
    fail(input.offset, error);
}

void decode_ace(Input& input, std::FILE* output, std::optional<std::uint64_t> preroll,
                dts::ace::Prediction prediction, std::optional<std::string_view> source,
                std::ostream& summary) try {
    DtsUhdProbe probe;
    dts::ace::Decoder decoder(prediction);
    dts::ace::AllocationStats stats;
    dts::ace::Format format;
    SpeakerLayout layout;
    dts::ace::ChannelOrder order;
    std::uint64_t units = 0, warmed = 0;
    std::vector<float> interleaved;
    const auto emit = [&](std::span<const dts::ace::Plane> block) {
        if (block.empty()) return;
        if (warmed < preroll.value_or(0)) { ++warmed; return; }
        interleaved.resize(1024 * block.size());
        for (std::size_t c = 0; c < block.size(); ++c) {
            const auto& plane = block[source ? order.source_for_output[c] : c];
            for (std::size_t i = 0; i < 1024; ++i)
                interleaved[i * block.size() + c] = plane[i];
        }
        write_pcm(output, interleaved);
        ++units;
    };
    while (input.next()) {
        const auto [frame, packet] = input.parse_ace(probe, format);
        if (layout.empty()) {
            layout = packet.layout;
            order = dts::ace::channel_order(packet, source ? ace_source_order(*source, layout) : SpeakerLayout{});
        }
        emit(decoder.decode(packet, frame.sync_frame));
        stats += decoder.allocation_stats();
        input.advance(frame.frame_bytes);
    }
    emit(decoder.finish());
    if (!units) fail(input.offset, "preroll leaves no audio to decode");

    summary << R"({"format":"f32le","backend_profile":"native_ace_experimental","access_units":)" << units
            << R"(,"lookahead_samples":1024,"sample_rate":)" << format.rate
            << R"(,"channels":)" << format.channels() << R"(,"frames":)" << units * 1024;
    if (preroll) summary << R"(,"preroll_units":)" << warmed;
    const auto& models = stats.models;
    summary << R"(,"allocation_prediction":")"
            << (prediction == dts::ace::Prediction::unary21 ? "unary21" : "uniform11")
            << R"(","allocation_models":[)";
    for (std::size_t i = 0; i < models.size(); ++i)
        summary << (i ? "," : "") << models[i];
    summary << R"(],"estimated_masking_streams":)" << models[0] + models[2] + models[3]
            << R"(,"streams_with_spare_bytes":)" << stats.streams_with_spare_bytes
            << R"(,"nonzero_spare_streams":)" << stats.nonzero_spare_streams
            << R"(,"max_spare_bits":)" << stats.max_spare_bits
            << R"(,"over_budget_streams":)" << stats.over_budget_streams
            << R"(,"max_deficit_bits":)" << stats.max_deficit_bits;
    print_ace_layout(summary, format, layout, order);
    summary << "}\n";
} catch (std::string_view error) {
    fail(input.offset, error);
}
#endif

template<class Decoder>
void decode(Input& input, std::FILE* output, Decoder decoder, std::optional<std::uint64_t> preroll,
            std::ostream& summary, const char* native = nullptr, std::string_view joint = {}) {
    DtsPcmProfile profile{};
    std::vector<SpeakerRole> roles;
    unsigned rate{};
    std::uint64_t frames{}, units{}, fallbacks{}, heights{}, warmed{}, xll_muted{}, xll_faded{};
    std::uint64_t core_frames{}, core_origin{};
    unsigned max_core_aus{};
    unsigned drc_assets{}, drc_rev2{}, drc_custom{};
    unsigned xll_assets{}, core_mask{}, muted_mask{}, fade_in_mask{};
    const auto consume = [&](DtsPcmResult& block) {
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
        if (!units) {
            rate = block.sample_rate;
            roles = block.speakers;
            profile = block.profile;
        } else if (rate != block.sample_rate || roles != block.speakers) {
            fail(input.offset, "PCM format changed");
        } else if (profile != block.profile) profile = DtsPcmProfile::unknown;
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
        write_pcm(output, block.pcm);
        frames += block.frames;
        if constexpr (requires { decoder.exss_core_aus(); }) units += std::max(1u, decoder.exss_core_aus());
        else ++units;
    };
    while (input.next()) {
        auto inspect = dts::inspect_programmes;
        if constexpr (requires { decoder.selection(); })
            if (decoder.selection().presentation) inspect = dts::inspect_exss_chain;
        const auto size = input.parse(inspect).consumed_bytes;
        const auto au = input.view().first(size);
        if constexpr (requires { decoder.pending_core_aus(); })
            if (!decoder.pending_core_aus()) core_origin = input.offset;
        const auto error_origin = [&] {
            if constexpr (requires { decoder.pending_core_aus(); })
                if (!decoder.pending_core_aus()) return core_origin;
            return input.offset;
        };
        const bool warming = warmed < preroll.value_or(0);
        if (warming) {
            std::string_view error;
            if constexpr (std::is_same_v<Decoder, dts::XllBedDecoder>) error = decoder.preroll(au);
            else if constexpr (std::is_same_v<Decoder, DtsDecoder>) error = decoder.preroll(au).error;
            else if constexpr (requires { decoder.decode(au, true); }) error = decoder.decode(au, true).error;
            else error = decoder.decode(au).error;
            if (!error.empty()) fail(error_origin(), error);
            ++warmed;
            input.advance(size);
            continue;
        }
        auto block = decoder.decode(au);
        if constexpr (requires { decoder.pending_core_aus(); }) {
            if (decoder.pending_core_aus() && block.error.empty()) {
                input.advance(size);
                continue;
            }
            max_core_aus = std::max(max_core_aus, decoder.exss_core_aus());
            ++core_frames;
        }
        // A resampled mix delivers each AU when the next one arrives.
        if constexpr (requires { decoder.holding(); }) {
            if (block.error.empty() && !block && decoder.holding()) {
                input.advance(size);
                continue;
            }
        }
        if (!block) fail(error_origin(), block.error);
        consume(block);
        input.advance(size);
    }
    if constexpr (requires { decoder.finish(); }) {
        if (decoder.holding()) {
            auto block = decoder.finish();
            if (!block.error.empty()) fail(input.offset, block.error);
            if (block) consume(block);
        }
    }
    if constexpr (requires { decoder.pending_core_aus(); })
        if (decoder.pending_core_aus()) fail(input.offset, "truncated_dts_exss_core");
    if (!units) fail(input.offset, "preroll leaves no audio to decode");
    if constexpr (requires { decoder.missing_xll(); })
        if (decoder.missing_xll()) fail(input.offset, "truncated_dts_xll_initial_delay");
    constexpr const char* names[]{"mixed", "core", "es", "96_24", "hd_hra", "hd_ma",
                                  "hd_ma_x", "hd_ma_x_imax", "express"};
    const char* backend = native ? native : names[static_cast<unsigned>(profile)];
    summary << R"({"format":"f32le","backend_profile":")" << backend
              << R"(","access_units":)" << units;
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
        summary << R"(,"asset_mask":)" << decoder.asset_mask()
                << R"(,"exss_drc":{"requested_percent":)" << decoder.drc_report().requested_percent
                << R"(,"asset_mask":)" << drc_assets << R"(,"rev2_mask":)" << drc_rev2
                << R"(,"custom_mask":)" << drc_custom << '}'
                << R"(,"exss_xll":{"asset_mask":)" << xll_assets
                << R"(,"core_mask":)" << core_mask << R"(,"muted_mask":)" << muted_mask
                << R"(,"fade_in_mask":)" << fade_in_mask << '}';
        if (decoder.resampling()) summary << R"(,"exss_resampled":true)";
    }
    if (preroll) summary << R"(,"preroll_units":)" << warmed;
    if constexpr (requires { decoder.muted(); decoder.fade_in(); })
        summary << R"(,"xll_muted_units":)" << xll_muted << R"(,"xll_fade_in_units":)" << xll_faded;
    summary << R"(,"fallback_units":)" << fallbacks
              << R"(,"height_units":)" << heights
              << R"(,"sample_rate":)" << rate << R"(,"frames":)" << frames
              << R"(,"channels":)" << roles.size() << R"(,"speakers":[)";
    for (std::size_t i = 0; i < roles.size(); ++i)
        summary << (i ? ",\"" : "\"") << role_name(roles[i]) << '"';
    summary << "]}\n";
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

constexpr const char* usage =
    "ooa_streams inspect dts|dts-uhd|ac4|mhas INPUT\n"
    "ooa_streams inspect dts-uhd-objects INPUT [--dts-uhd-presentation N] [--dts-source-index auto|last-index|count]\n"
    "    [--dts-new-points strict|object-defaults|point-start] [--dts-bed-order strict|mask]\n"
#ifdef OOA_HAVE_DTS_ACE
    "ooa_streams inspect dts-ace INPUT\n"
    "DTS ACE is experimental. Multiple pairs keep coded order by default.\n"
#endif
    "ooa_streams pack ac3|eac3|dts|dts-hd|dts-hd-2ch|truehd INPUT NEW.iec [--chunk-frames N]\n"
    "ooa_streams pack dts-compatible INPUT NEW.iec --presentation N [--chunk-frames N]\n"
    "ooa_streams pack dts-uhd INPUT NEW.iec --delay-factor 1|2|4|8 [--bursts-per-au 1|2|4|8]\n"
    "    [--carrier-channels 2|8] [--chunk-frames N] [--coded-stream MP4_TRACK]\n"
    "Experimental raw DTS-UHD mapping. Defaults to 4 bursts and 8 carrier channels.\n"
    "ooa_streams decode "
#ifdef OOA_HAVE_DTS_ACE
    "dts-ace|"
#endif
#ifdef OOA_HAVE_DCA
    "dts|dts-bed|"
#endif
#ifdef OOA_HAVE_DTS_CORE
    "dts-core|dts-mix|dts-mono-a|dts-mono-b|dts-es|dts-xll-core|dts-fixed-heights|"
#ifdef OOA_HAVE_DTS_LBR
    "dts-express|dts-express-stereo|"
#endif
#ifdef OOA_HAVE_DTS_HRA
    "dts-hra|"
#endif
#if defined(OOA_HAVE_DTS_X96) && defined(OOA_HAVE_DTS_VQ)
    "dts-96-24|"
#endif
#endif
    "dts-xll INPUT NEW.f32le [--preroll N]\n"
#ifdef OOA_HAVE_DTS_CORE
    "dts-mix requires --presentation 0..7. Set --mix-drc 0..100 for pre-mix compression (default 100).\n"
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
#endif
#ifdef OOA_HAVE_DTS_ACE
    "For dts-ace, append --coded-stream N to select MP4 track N in coded order.\n"
    "decode dts-ace accepts --ace-prediction uniform11 (default) or unary21 (experimental).\n"
    "Supply --ace-source-order NAME,NAME,... with known coded roles to export in declared order.\n"
#endif
#ifdef OOA_HAVE_CODED_TRACK
    "Append --coded-stream N for the original DTS, AC-3, E-AC-3 or TrueHD bytes of MKV/MP4/MOV track N.\n"
    "Uses coded order, including samples outside presentation edits.\n"
#endif
    "For native DTS Core, XLL and Express, --presentation 0..7 selects one independent ExSS 0 programme.\n"
    "IEC bursts contain compressed data, never play them as PCM.\n";
} // namespace

int main(int argc, char** argv) {
    std::cout << std::boolalpha;
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    const std::string_view action = argc > 1 ? argv[1] : "";
    const std::string_view format = argc > 2 ? argv[2] : "";
    const bool inspecting = action == "inspect";
    const bool packing = action == "pack";
    bool dca = false;
#ifdef OOA_HAVE_DCA
    dca = format == "dts" || format == "dts-bed";
#endif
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
#if defined(OOA_HAVE_DTS_X96) && defined(OOA_HAVE_DTS_VQ)
        {"dts-96-24", Output::x96, "native_96_24"},
#endif
        {"dts-xll-core", Output::xll, "native_xll_core"},
        {"dts-fixed-heights", Output::fixed_heights, "native_fixed_heights"},
    };
    const auto native = std::ranges::find(native_modes, format, &NativeMode::name);
    const bool native_core = native != std::end(native_modes) || format == "dts-mix";
    auto coding = dts::core::JointCoding::automatic;
    std::string_view joint;
#else
    constexpr bool native_core = false;
#endif
#ifdef OOA_HAVE_DTS_LBR
    const bool express_stereo = format == "dts-express-stereo";
    const bool express = format == "dts-express" || express_stereo;
#else
    constexpr bool express = false;
#endif
#ifdef OOA_HAVE_DTS_ACE
    const bool ace = format == "dts-ace";
    std::optional<dts::ace::Prediction> prediction;
    std::optional<std::string_view> ace_source;
#else
    constexpr bool ace = false;
#endif
    const bool decoding = action == "decode" && (dca || native_core || express || ace || format == "dts-xll");
    std::optional<std::uint64_t> preroll;
    const bool pack_uhd = packing && format == "dts-uhd";
    const bool pack_core = packing && format == "dts-compatible";
    std::optional<unsigned> delay_factor, burst_count, carrier_channels;
    std::optional<std::uint16_t> chunk_frames;
    std::optional<unsigned> presentation, mix_drc;
    std::optional<DtsUhdIndexWidth> source_index;
    std::optional<DtsUhdNewPoints> new_points;
    std::optional<DtsUhdBedOrder> bed_order;
    const int first_option = inspecting ? 4 : 5;
    const auto is_option = [](std::string_view arg) {
        return arg == "--preroll" || arg == "--coded-stream" || arg == "--presentation" || arg == "--mix-drc" ||
               arg == "--joint-coding" ||
               arg == "--ace-prediction" || arg == "--ace-source-order" || arg == "--chunk-frames" ||
               arg == "--dts-source-index" || arg == "--dts-uhd-presentation" || arg == "--dts-new-points" ||
               arg == "--dts-bed-order" || arg == "--delay-factor" || arg == "--bursts-per-au" ||
               arg == "--carrier-channels";
    };
    if (!(inspecting || packing || decoding) || argc < first_option || (argc - first_option) % 2 ||
        std::any_of(argv + 3, argv + first_option, is_option)) {
        std::cerr << usage;
        return 2;
    }
    std::optional<unsigned> stream;
#ifdef OOA_HAVE_CODED_TRACK
    const bool coded_track = format != "dts-uhd" || packing;
#else
    const bool coded_track = (ace && !packing) || pack_uhd;
#endif
    for (int i = first_option; i < argc; i += 2) {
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
        if (decoding && format == "dts-mix" && !mix_drc && std::string_view(argv[i]) == "--mix-drc") {
            if (parse_count(argv[i + 1], mix_drc) && *mix_drc <= 100) continue;
            std::cerr << "expected a pre-mix DRC percentage in 0..100\n";
            return 2;
        }
        if (((decoding && (express || native_core || format == "dts-xll")) || pack_core) &&
            !presentation && std::string_view(argv[i]) == "--presentation") {
            if (parse_count(argv[i + 1], presentation) && *presentation < 8) continue;
            std::cerr << "expected a zero-based DTS presentation index\n";
            return 2;
        }
#ifdef OOA_HAVE_DTS_ACE
        if (decoding && ace && !ace_source && std::string_view(argv[i]) == "--ace-source-order") {
            ace_source = argv[i + 1];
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
#endif
        if (coded_track && !stream && std::string_view(argv[i]) == "--coded-stream") {
            if (parse_count(argv[i + 1], stream)) continue;
            std::cerr << "expected a zero-based stream index\n";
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
    std::optional<iec::UhdSequence> uhd;
    if ((pack_core || (decoding && format == "dts-mix")) && !presentation) {
        std::cerr << format << " requires --presentation 0..7\n";
        return 2;
    }
    if (pack_uhd) {
        uhd = iec::UhdSequence{carrier_channels.value_or(8), burst_count.value_or(4), delay_factor.value_or(0)};
        if (!uhd->valid()) {
            std::cerr << "expected --delay-factor and bursts per AU in 1,2,4,8 and 2 or 8 carrier channels\n";
            return 2;
        }
    }
    std::FILE* output{};
    try {
        if (inspecting) {
            Input input(argv[3], format, stream);
#ifdef OOA_HAVE_DTS_ACE
            if (ace) inspect_ace(input);
            else
#endif
            if (format == "dts-uhd-objects")
                inspect_uhd_objects(input, source_index.value_or(DtsUhdIndexWidth::automatic), presentation,
                                    new_points.value_or(DtsUhdNewPoints::strict), bed_order.value_or(DtsUhdBedOrder::strict));
            else inspect(input, format);
        } else {
            Input input(argv[3], decoding && !ace ? "dts" : format, stream);
            output = std::fopen(argv[4], "wbx");
            if (!output) throw std::runtime_error("expected a new writable output file");
            std::ostringstream summary;
            if (packing) pack(input, output, format, summary, chunk_frames.value_or(0), uhd, presentation);
#ifdef OOA_HAVE_DTS_ACE
            else if (ace) decode_ace(input, output, preroll, prediction.value_or(dts::ace::Prediction::uniform11),
                                     ace_source, summary);
#endif
#ifdef OOA_HAVE_DCA
            else if (dca) {
                const auto mode = format == "dts-bed" ? DtsPresentation::compatibility_bed : DtsPresentation::automatic;
                decode(input, output, DtsDecoder{mode}, preroll, summary);
            }
#endif
#ifdef OOA_HAVE_DTS_CORE
            else if (format == "dts-mix")
                decode(input, output, dts::ExssMixDecoder{*presentation, mix_drc.value_or(100), true}, preroll, summary,
                       "native_exss_mix");
            else if (native_core)
                decode(input, output, dts::CoreDecoder{native->mode, coding, presentation}, preroll, summary, native->profile, joint);
#endif
#ifdef OOA_HAVE_DTS_LBR
            else if (express) {
                using enum dts::lbr::Mix;
                decode(input, output, dts::LbrDecoder{presentation, express_stereo ? embedded_stereo : original},
                       preroll, summary, express_stereo ? "native_express_stereo" : "native_express");
            }
#endif
            else decode(input, output, dts::XllBedDecoder{presentation}, preroll, summary, "native_xll_bed");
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
