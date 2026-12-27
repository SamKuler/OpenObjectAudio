// SPDX-License-Identifier: Apache-2.0
#include "truehd.hpp"
#include "truehd_input.hpp"
#include "truehd_poses.hpp"
#ifdef OOA_CLI_MYSOFA
#include "truehd_sofa.hpp"
#endif

#include <boost/program_options/errors.hpp>
#include <fstream>
#include <iostream>
#include <vector>

namespace cli {
namespace fs = std::filesystem;

bool truehd_rate_supported(const ooa_api_v1& api, int rate) {
    return std::ranges::find(truehd_rates, rate) != std::end(truehd_rates) &&
           supports(api, OOA_CAP_TRUEHD_DECODE, rate == 48000 ? 0 : OOA_TRUEHD_NATIVE_RATES);
}

bool truehd_fourth_rate_supported(const ooa_api_v1& api, int rate) {
    return std::ranges::find(truehd_fourth_rates, rate) != std::end(truehd_fourth_rates) &&
           supports(api, OOA_CAP_TRUEHD_DECODE, rate == 48000 ? 0 : OOA_TRUEHD_FOURTH_96K);
}

bool truehd_speaker_rate_supported(const ooa_api_v1& api, int rate, uint32_t clock) {
    const auto flags = rate == 48000 && !clock ? 0u : OOA_TRUEHD_RENDER_96K | clock;
    return std::ranges::find(truehd_fourth_rates, rate) != std::end(truehd_fourth_rates) &&
           supports(api, OOA_CAP_TRUEHD_RENDER, flags);
}

TruehdSource truehd_source(const fs::path& path, std::optional<unsigned> stream, bool listing, bool available) {
    if (!fs::is_regular_file(path)) return TruehdSource::other;
    std::ifstream input(path, std::ios::binary);
    if (TruehdRawInput::recognizes(input)) return TruehdSource::raw;
    if (listing) return TruehdSource::other;
    input.clear();
    input.seekg(0);
    if (!TruehdContainer::recognizes(input)) return TruehdSource::other;
    const auto context = open_input(path);
    bool truehd = false, ac3 = false;
    for (const auto &track : context.file().tracks) {
        if ((stream && *stream != track.index) || track.encrypted) continue;
        truehd |= track.codec == ooa::container::Codec::truehd;
        ac3 |= supported_audio(track);
    }
    if (truehd && ac3 && !available) return TruehdSource::other;
    if (truehd && ac3) throw std::runtime_error("multiple supported audio tracks; select one with --stream N");
    return truehd ? TruehdSource::container : TruehdSource::other;
}

namespace {
json::array channels(const ooa_truehd_block& block, std::vector<uint32_t>& wave_roles) {
    json::array items;
    for (uint32_t i = 0; i < block.channels; ++i) {
        if (block.slots) {
            items.push_back(slot(block.slots[i]));
        } else if (block.speaker_roles) {
            auto s = sized<ooa_speaker>();
            s.role = block.speaker_roles[i];
            items.emplace_back(speaker(s));
            // Compatibility Ls/Rs occupy the WAVE side pair. Render targets
            // retain their own geometry and the sidecar keeps the ABI roles.
            if (block.layout == OOA_TRUEHD_SIGNALS) {
                if (s.role == OOA_SURROUND_LEFT) s.role = OOA_SIDE_LEFT;
                if (s.role == OOA_SURROUND_RIGHT) s.role = OOA_SIDE_RIGHT;
            }
            wave_roles.push_back(s.role);
        } else {
            items.emplace_back(ear(i));
        }
    }
    return items;
}
} // namespace

void truehd_consume(const ooa_api_v1& api, const TruehdRequest& request, TruehdSource source) {
    if (api.written_size < offsetof(ooa_api_v1, truehd_diagnostic) + sizeof(api.truehd_diagnostic))
        throw std::runtime_error("TrueHD requires libooa ABI 1.7");
    std::ifstream file(request.input, std::ios::binary);
    TruehdRange range;
    range.segment = request.segment;
    auto config = request.config;
    const auto clock = config.required_flags;
#ifdef OOA_CLI_MYSOFA
    std::shared_ptr<const ooa::ExternalBinauralFilters> sofa;
    if (!request.binaural_sofa.empty()) {
        if (api.abi_minor < 134 || !supports(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_EXTERNAL_FILTERS))
            throw std::runtime_error("TrueHD SOFA rendering requires libooa ABI 1.134 with headphone support");
        sofa = load_truehd_sofa(request.binaural_sofa);
        use_truehd_sofa(config, *sofa);
    }
#endif
    // The container must map edits on the selected output clock.
    const bool full_rate = config.binaural_sample_rate == 96000;
    range.binaural_96k = config.layout == OOA_BINAURAL && !full_rate;
    if (request.command == "inspect") range.frames = 0;
    if (source == TruehdSource::container) range.stream = request.stream;
    else if (request.stream.value_or(0)) throw std::runtime_error("raw TrueHD has only stream 0");
    TruehdInput input(file, request.input.c_str(), range);
    // inspect reports the coded track once and exports no samples.
    if (request.command == "inspect" || request.command == "tracks" || request.command == "programmes")
        input.skip_replays();
    // The first MP4 packet can be a replay checkpoint. Defer its copy
    // until the first header has established the clock for the poses.
    using Reader = std::unique_ptr<ooa_truehd_reader, decltype(api.truehd_destroy)>;
    Reader reader(nullptr, api.truehd_destroy);
    std::vector<Reader> saved;
    std::optional<unsigned> first_checkpoint;
    const auto save = [&](unsigned id) {
        if (!reader) {
            first_checkpoint = id;
            return;
        }
        while (saved.size() <= id) saved.emplace_back(nullptr, api.truehd_destroy);
        ooa_truehd_reader* copy{};
        require(api.truehd_clone(reader.get(), 0, &copy), "truehd_clone");
        saved[id].reset(copy);
    };
    // Slot 0 parks the reader that reached the furthest packet. It resumes once.
    const auto restore = [&](unsigned id) {
        ooa_truehd_reader* copy{};
        if (!id) copy = saved.at(0).release();
        else require(api.truehd_clone(saved.at(id).get(), 0, &copy), "truehd_clone");
        reader.reset(copy);
    };
    auto bytes = input.next(save, restore);
    ooa::TruehdProbe probe;
    const auto header = probe.push(bytes);
    if (header.status != ooa::TruehdStatus::unit_ready)
        throw std::runtime_error(header.error.empty() ? "incomplete TrueHD header" : std::string(header.error));
    const auto& map = probe.presentations();
    if (request.command == "tracks") {
        emit(std::cout, {{"type","track"},{"stream",0},{"media_type","audio"},{"codec","truehd"},
                         {"codec_supported",truehd_rate_supported(api, map.sample_rate)},{"sample_rate",map.sample_rate}});
        return;
    }
    if (request.command == "programmes") {
        for (unsigned i = 0; i < map.masks.size(); ++i)
            if (map.masks[i])
                emit(std::cout, {{"type","presentation"},{"presentation",i},{"substream_mask",map.masks[i]},
                                 {"sample_rate",map.sample_rate},{"signal_count",i == 3 ? json::value(map.fourth.size()) : nullptr}});
        return;
    }
    const bool inspect = request.command == "inspect";
    if (inspect) config.presentation = map.masks[3] ? OOA_TRUEHD_FOURTH : OOA_TRUEHD_EIGHT;
    const bool downsample = range.binaural_96k && map.sample_rate == 96000;
    if (config.layout == OOA_BINAURAL) {
        if (full_rate && map.sample_rate != 96000)
            throw boost::program_options::error("96 kHz SOFA responses require 96 kHz TrueHD input");
        if (clock && map.sample_rate != 96000)
            throw boost::program_options::error("--evolution-clock requires 96 kHz input for TrueHD binaural rendering");
        // An edit replay restores both the rate converter and the headphone filters.
        if (input.replays())
            config.required_flags |= request.head_poses.empty() ? OOA_TRUEHD_CLONEABLE : OOA_TRUEHD_CLONE_HEAD_POSES;
        if (!request.head_poses.empty() &&
            (api.abi_minor < 106 ||
             api.written_size < offsetof(ooa_api_v1, truehd_add_head_pose) + sizeof(api.truehd_add_head_pose) ||
             !api.truehd_add_head_pose || !supports(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_CLONE_HEAD_POSES)))
            throw std::runtime_error("TrueHD head poses require libooa ABI 1.106 with headphone support");
        if (downsample) {
            config.required_flags |= OOA_TRUEHD_BINAURAL_96K;
            if (!supports(api, OOA_CAP_TRUEHD_BINAURAL, config.required_flags))
                throw std::runtime_error("96 kHz TrueHD binaural rendering requires libooa ABI 1.114 with headphone support");
        } else if (!full_rate && map.sample_rate != 48000) {
            throw std::runtime_error("TrueHD binaural rendering requires 48 or 96 kHz input");
        }
    } else if (config.layout != OOA_TRUEHD_SIGNALS && (map.sample_rate != 48000 || clock)) {
        if (!truehd_speaker_rate_supported(api, map.sample_rate, clock))
            throw std::runtime_error("TrueHD speaker rendering unavailable at " +
                                     std::to_string(map.sample_rate) + " Hz" +
                                     (clock ? " with the requested Evolution clock" : ""));
        config.required_flags |= OOA_TRUEHD_RENDER_96K;
    } else if (map.sample_rate != 48000) {
        // Inspection may use the compatibility bed with an older library.
        // An explicit signal export must keep the requested presentation.
        if (config.presentation == OOA_TRUEHD_FOURTH && !truehd_fourth_rate_supported(api, map.sample_rate)) {
            if (!inspect)
                throw std::runtime_error("TrueHD fourth presentation decoding unavailable at " +
                                         std::to_string(map.sample_rate) + " Hz");
            config.presentation = OOA_TRUEHD_EIGHT;
        }
        config.required_flags = config.presentation == OOA_TRUEHD_FOURTH
                                    ? OOA_TRUEHD_FOURTH_96K : OOA_TRUEHD_NATIVE_RATES;
    }
    ooa_truehd_reader* handle{};
    require(api.truehd_create(&config, &handle), "truehd_create");
    reader.reset(handle);
    const auto pose_origin = static_cast<std::int64_t>(header.unit.output_sample / (downsample ? 2 : 1));
    std::uint64_t pose_rows{};
    if (!request.head_poses.empty()) {
        pose_rows = read_truehd_poses(request.head_poses.c_str(), [&](ooa_head_pose pose) {
            if (pose.sample > INT64_MAX - pose_origin) throw std::out_of_range("TrueHD head pose beyond the sample clock");
            pose.sample += pose_origin;
            require(api.truehd_add_head_pose(reader.get(), &pose), "truehd_add_head_pose");
        });
        if (!pose_rows) throw std::invalid_argument("empty head pose file");
    }
    if (first_checkpoint) save(*first_checkpoint);
    std::unique_ptr<Outputs> outputs;
    std::ofstream sidecar;
    std::ostream* report = &std::cout;
    const auto stage = [&](const fs::path& path) {
        if (fs::exists(path) && (fs::equivalent(path, request.input) ||
                               (!request.binaural_sofa.empty() && fs::equivalent(path, request.binaural_sofa)) ||
                               (!request.head_poses.empty() && fs::equivalent(path, request.head_poses)) ||
                               (!request.layout_file.empty() && fs::equivalent(path, request.layout_file))))
            throw std::runtime_error("output aliases input");
        return outputs->stage(path);
    };
    if (!request.output.empty()) {
        outputs = std::make_unique<Outputs>(request.output, request.overwrite);
        sidecar.exceptions(std::ios::badbit | std::ios::failbit);
        sidecar.open(stage(inspect ? request.output : request.output + ".jsonl"));
        report = &sidecar;
    }
    json::object origin{{"type", "input"}, {"codec", "truehd"}, {"sample_rate", map.sample_rate},
                        {"stream", input.stream_index().value_or(0)}, {"byte_coordinates", "elementary"},
                        {"presentation", config.presentation}, {"assume_au_offset", bool(config.assume_au_offset)}};
    if (input.companion_frames()) origin["interleaved_ac3"] = true;
    if (request.segment || (inspect && input.stream_index())) {
        const auto [num, den] = input.container().time_base();
        origin["time_base"] = json::array{num, den};
    }
    if (request.segment) {
        origin["segment"] = *request.segment;
        origin["segment_pts"] = input.container().segment_pts().value();
    }
    if (config.layout) {
        auto q = sized<ooa_capability_query>();
        q.feature = OOA_CAP_TRUEHD_RENDER;
        if (config.layout != OOA_BINAURAL) q.required_flags = config.required_flags;
        q.native_profile_known = config.native_profile_known;
        q.native_profile = config.native_profile;
        auto profile = sized<ooa_capability_info>();
        require(api.query_capability(&q, &profile), "truehd_render_profile");
        origin["native_profile"] = profile.native_render_profile;
        if (clock) origin["evolution_clock"] = clock == OOA_TRUEHD_EVOLUTION_PCM ? "pcm" : "metadata-48k";
    }
    if (config.layout == OOA_BINAURAL) {
        origin["virtual_layout"] = "7.1.4";
#ifdef OOA_CLI_MYSOFA
        if (sofa) {
            origin["binaural_filters"] = "sofa";
            origin["binaural_sofa_sha256"] = sofa->provenance().sha256;
            origin["binaural_filter_rate"] = sofa->set().sample_rate;
            origin["binaural_filter_length"] = sofa->set().length;
        } else
#endif
            origin["binaural_filters"] = config.binaural_filters ? config.binaural_filters : "oar-ambient";
        if (pose_rows) {
            origin["head_pose_rows"] = pose_rows;
            origin["head_pose_origin"] = pose_origin;
            origin["head_pose_rate"] = full_rate ? 96000 : 48000;
        }
    }
    emit(*report, std::move(origin));
    std::unique_ptr<WaveFile> wave;
    std::vector<Plane> planes;
    std::int64_t leading_silence{}, edit_silence{};
    const auto fill = [&](unsigned n) {
        if (wave) {
            // Until the first exported media sample, every written frame
            // came from an empty edit. Media itself may also be silent.
            if (wave->samples() == edit_silence) leading_silence += n;
            wave->silence(n);
            edit_silence += n;
        }
        return true;
    };
    uint64_t units = 0, source_frames = 0;
    uint32_t skip_delay = 0;
    // An empty chunk finishes the reader, unless a replay has already
    // produced every exported sample.
    bool finishing = bytes.empty(), done = false;
    const auto refill = [&] {
        bytes = input.next(save, restore);
        finishing = bytes.empty() && input.at_end();
        done = bytes.empty() && !finishing;
    };
    while (!done) {
        auto block = sized<ooa_truehd_block>();
        uint32_t used{};
        const auto status = finishing ? api.truehd_finish(reader.get(), &block)
            : api.truehd_push(reader.get(), bytes.data(), static_cast<uint32_t>(bytes.size()), &used, &block);
        if (status == OOA_END) {
            if (!input.more()) break;
            refill();
            continue;
        }
        if (status == OOA_NEED_INPUT) {
            refill();
            continue;
        }
        if (status != OOA_OK) {
            auto d = sized<ooa_diagnostic>();
            if (api.truehd_diagnostic(reader.get(), &d) == OOA_OK) emit(std::cerr, diagnostic(d));
            require(status, "TrueHD");
        }
        if (!units) {
            std::vector<uint32_t> roles;
            // Custom speaker identities and coordinates come from the ordered
            // target. The block reports only the shared OOA_CUSTOM role.
            auto order = block.layout == OOA_TRUEHD_CUSTOM ? speaker_list(config.speakers) : channels(block, roles);
            const auto mask = ordered_mask(roles);
            skip_delay = block.delay_samples;
            input.output_format(block.channels * 4, block.delay_samples);
            if (!inspect) wave = std::make_unique<WaveFile>(stage(request.output), block.sample_rate, block.channels, mask);
            emit(*report, {{"type","segment"},{"channels",block.channels},{"channel_order",std::move(order)},
                           {"wave_mask",block.channels > 2 || block.sample_rate > 48000 ? mask : 0},
                           {"rate",block.sample_rate},{"target",request.target},
                           {"delay_samples",block.delay_samples},
                           {"leading_silence",input.leading_silence()}});
        }
        if (!block.filter_tail) {
            ++units;
            if (downsample) source_frames += block.source_frames;
            if (inspect) {
                json::object row{{"type","frame"},{"source_byte_offset",block.source_byte_offset},
                                 {"output_sample",block.output_sample},{"frames",block.frames},
                                 {"channels",block.channels},{"presentation",block.presentation},
                                 {"substream_mask",block.substream_mask},{"oamd_bytes",block.oamd_bytes},
                                 {"sample_offset",block.offset_known ? json::value(block.sample_offset) : nullptr}};
                // A container packet can end inside an AU. Name the one
                // that holds its first byte, and that packet's timestamp.
                if (const auto first = input.source(block.source_byte_offset)) {
                    row["packet"] = first->packet;
                    row["packet_position"] = first->position;
                    row["packet_offset"] = first->offset;
                    row["packet_pts"] = first->pts ? json::value(*first->pts) : json::value(nullptr);
                }
                if (input.companion_frames()) row["file_position"] = input.companion_bytes() + block.source_byte_offset;
                emit(*report, std::move(row));
            }
        }
        // The filter tail supplies the last delayed media samples. Its
        // remaining decay is outside the selected track.
        const auto count = block.filter_tail ? block.delay_samples : block.frames;
        const auto skip = std::min(skip_delay, count);
        skip_delay -= skip;
        input.select(count - skip, [&](unsigned offset, unsigned n) {
            if (wave) {
                planes.resize(block.channels);
                for (uint32_t i = 0; i < block.channels; ++i) planes[i] = {block.planes[i], 1};
                wave->append(planes, offset + skip, n);
            }
            return true;
        }, fill);
        if (!finishing) {
            bytes = bytes.subspan(used);
            if (bytes.empty()) refill();
        }
    }
    if (wave) {
        input.finish_silence(fill);
        wave->close();
    }
    json::object end{{"type","end"},{"frames",units},{"exported_samples",inspect ? 0 : input.written()},
                     {"exported_leading_silence",leading_silence},{"exported_edit_silence",edit_silence}};
    if (input.companion_frames()) {
        end["companion_frames"] = input.companion_frames();
        end["companion_bytes"] = input.companion_bytes();
    }
    if (downsample) end["source_frames"] = source_frames;
    if (input.replays()) {
        // Both frames and source_frames count repeated decoding.
        end["replay_states"] = input.replay_points();
        end["replay_distance"] = input.replay_distance();
        end["replay_preroll"] = input.replay_preroll();
    }
    emit(*report, std::move(end));
    if (outputs) {
        sidecar.close();
        outputs->publish();
    }
}
} // namespace cli
