// SPDX-License-Identifier: Apache-2.0
#include "dts.hpp"
#include "native_options.hpp"
#include "packet_seek_source.hpp"
#include "dts_raw.hpp"
#include <ooa/dts_seek.hpp>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>

namespace cli {
namespace {

uint64_t number(std::string_view text) {
    uint64_t n{};
    const auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument("expected a nonnegative integer in --ranges");
    return n;
}

ooa::DtsUhdSeekIndex build_uhd(const ooa_api_v1 &api, std::ifstream &file, const DtsTrack *track,
                               const DtsOptions &options, ooa_render_config config) {
    std::optional<ooa::DtsUhdSeekIndex> index;
    const auto reader = dts_reader_config(api, options, track);
    const auto create = [&](uint32_t rate) {
        config.sample_rate = rate;
        index.emplace(config, reader, options.interval, options.max_checkpoints);
    };
    const auto validate = [&](const ooa_frame_info &frame, const ooa_dts_info &dts) {
        if (track) check_dts_sample(api, *track, frame, dts);
    };
    const auto discard = [](const auto&...) {};
    if (track) {
        const auto &entry = track->entries.front();
        create(entry.sample_rate);
        std::vector<uint8_t> buffer(entry.max_payload);
        for (size_t i = 0; i < track->samples.size(); ++i) {
            const auto packet = read_dts_sample(file, *track, i, buffer);
            index->append(track->samples[i].offset, packet, discard, validate);
        }
    } else {
        DtsRawInput raw(file);
        const auto scan = [&](auto probe, auto directory) {
            for (;;) {
                const auto packet = raw.next([&](auto &framer, auto bytes) {
                    return framer.read_uhd(bytes, probe, directory);
                });
                if (packet.unit.empty()) break;
                if (!index) create(directory.sample_rate);
                index->append(packet.byte_offset, packet.unit);
            }
        };
        if (options.ace) scan(ooa::DtsUhdProbe{}, ooa::DtsUhdFrame{});
        else scan(ooa::DtsUhdDirectoryProbe{}, ooa::DtsUhdDirectory{});
    }
    // A one-sample ACE track delivers its only AU at finish.
    if (index) index->finish(discard, validate);
    if (!index || !index->decoded_frames()) throw std::runtime_error("DTS-UHD input produced no frames");
    return std::move(*index);
}

std::string branch_line(uint64_t line) { return "--branch-path line " + std::to_string(line); }

uint64_t branch_endpoint(const DtsBranchTimeline &timeline, const std::string &token, uint64_t line,
                         json::object &row, const char *name, const char *frame) {
    if (token == "start" || token == "end") {
        row[name] = token;
        row[frame] = nullptr;
        return token == "end" ? timeline.length() : 0;
    }
    unsigned entry{};
    const auto stop = token.data() + token.size();
    const auto parsed = std::from_chars(token.data(), stop, entry);
    if (parsed.ec != std::errc{} || parsed.ptr != stop)
        throw std::invalid_argument(branch_line(line) + ": expected start, end or a BRANCHPT entry");
    try {
        const auto at = timeline.locate(entry);
        row[name] = entry;
        row[frame] = timeline.points[entry].frame;
        return at;
    } catch (const std::out_of_range &error) {
        throw std::out_of_range(branch_line(line) + ": " + error.what());
    }
}

// The index follows continuous decoder time. Ranges, including repeated
// requests, address the concatenated edits in the sequential WAVE export.
struct Edit {
    uint64_t output, length;
    std::optional<uint64_t> source;
};

template<class Index>
void export_ranges(const Index &index, std::ifstream &source, std::istream &schedule, PacketSeekSource *packets,
                   std::vector<Window> &windows, const DtsTrack *track, const DtsHdInput *hd,
                   const DtsOptions &options, const std::string &target, const std::string &filters,
                   const std::filesystem::path &wave, std::ostream &report,
                   std::optional<unsigned> mix_lookahead = {}, const ooa::mp4::PcmTimeline *movie = nullptr) {
    source.clear();
    std::optional<DtsBranchTimeline> branch;
    if (options.hd_file) {
        const auto timeline = options.timeline();
        if (!options.branch_path.empty()) branch.emplace(timeline);
        windows.push_back(timeline.indexed_window());
    } else if (!track && !hd) windows.push_back({0, static_cast<int64_t>(index.frames())});
    std::vector<Edit> edits;
    uint64_t length = 0;
    const auto media = [&](uint64_t at, Window w) {
        const auto frames = static_cast<uint64_t>(w.end - w.begin);
        edits.push_back({at, frames, w.begin});
        length = at + frames;
    };
    if (movie) {
        movie->visit(media, [&](uint64_t at, uint64_t frames) {
            edits.push_back({at, frames, {}});
            length = at + frames;
        });
    } else {
        for (const auto &window : windows) media(length, window);
    }

    std::vector<uint32_t> roles;
    json::array speakers;
    for (const auto &s : index.speakers()) {
        roles.push_back(s.role);
        speakers.push_back(speaker(s));
    }
    if (target == "binaural") speakers = {ear(0), ear(1)};
    const auto mask = ordered_mask(roles);
    WaveFile output(wave, index.sample_rate(), index.channels(), mask);
    auto header = dts_input(track, options, index.sample_rate(), hd);
    if (mix_lookahead) header["exss_mix_lookahead_samples"] = *mix_lookahead;
    header["decoded_samples"] = index.decoded_frames();
    header["edited_samples"] = length;
    emit(report, std::move(header));
    json::object segment{{"type", "segment"}, {"rate", index.sample_rate()}, {"channels", index.channels()},
                         {"wave_mask", index.channels() > 2 || index.sample_rate() > 48000 ? mask : 0},
                         {"target", target}, {"render_profile", "scene"}, {"speakers", std::move(speakers)},
                         {"delay_samples", index.delay_samples()}, {"delay_compensated", true}};
    if (target == "binaural") segment["binaural_filters"] = filters;
    if (options.adapt_bed) segment["adapt_bed"] = true;
    emit(report, std::move(segment));
    std::vector<Plane> planes(index.channels());
    const auto write = [&](const ooa_render_result &, std::span<const float> pcm, uint32_t first, uint32_t count) {
        for (uint32_t c = 0; c < planes.size(); ++c) planes[c] = {pcm.data() + c, index.channels()};
        output.append(planes, first, count);
    };
    const auto read = [&](uint64_t offset, std::span<uint8_t> bytes) {
        if (packets) return packets->read_at(offset, bytes);
        read_dts_at(source, offset, bytes);
    };

    uint64_t requests = 0, line_number = 0, previous_end = 0, jumps = 0;
    for (std::string line; std::getline(schedule, line);) {
        ++line_number;
        if (branch) {
            if (const auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        }
        std::istringstream row(line);
        std::string a, b, extra;
        if (!(row >> a)) continue;
        if (!(row >> b) || row >> extra) {
            if (branch) throw std::invalid_argument(branch_line(line_number) + ": expected FROM TO");
            throw std::invalid_argument("expected start and count in --ranges");
        }
        json::object result{{"type", "range"}};
        uint64_t begin, frames;
        if (branch) {
            begin = branch_endpoint(*branch, a, line_number, result, "from", "from_frame");
            const auto end = branch_endpoint(*branch, b, line_number, result, "to", "to_frame");
            if (end <= begin)
                throw std::out_of_range(branch_line(line_number) + ": branch segment is empty or reversed");
            frames = end - begin;
            const bool jump = requests && previous_end != begin;
            result["segment"] = requests;
            result["jump"] = jump;
            jumps += jump;
            previous_end = end;
        } else {
            begin = number(a);
            frames = number(b);
            if (!frames || begin >= length || frames > length - begin) throw std::out_of_range("range_out_of_bounds");
        }
        auto edit = std::prev(std::ranges::upper_bound(edits, begin, {}, &Edit::output));
        std::optional<uint64_t> first;
        uint64_t silence = 0;
        const auto destination = output.samples();
        ++requests;
        typename Index::Cost total{};
        for (auto pos = begin; pos < begin + frames; ++edit) {
            const auto offset = pos - edit->output;
            const auto n = std::min(edit->length - offset, begin + frames - pos);
            pos += n;
            if (!edit->source) {
                output.silence(static_cast<int64_t>(n));
                silence += n;
                continue;
            }
            const auto input = *edit->source + offset;
            if (!first) first = input;
            const auto cost = index.read(input, n, requests, read, write);
            total.preroll_frames += cost.preroll_frames;
            total.bytes_read += cost.bytes_read;
            if constexpr (requires { cost.decoder_preroll_frames; })
                total.decoder_preroll_frames += cost.decoder_preroll_frames;
        }
        result["start"] = begin;
        result["count"] = frames;
        result["output_sample"] = destination;
        result["checkpoint_frame"] = first ? json::value(index.checkpoint_frame(*first)) : json::value(nullptr);
        result["preroll_frames"] = total.preroll_frames;
        result["bytes_read"] = total.bytes_read;
        if (movie) result["silence_samples"] = silence;
        if (branch) result["source_sample"] = *first;
        if constexpr (requires { total.decoder_preroll_frames; })
            result["decoder_preroll_frames"] = total.decoder_preroll_frames;
        emit(report, std::move(result));
    }
    if (schedule.bad() || !requests)
        throw std::invalid_argument(branch ? "empty or unreadable branch path" : "empty or unreadable range file");
    output.close();
    json::object end{{"type", "end"}, {"ranges", requests}, {"checkpoints", index.checkpoints()},
                     {"exported_samples", output.samples()}};
    if (branch) end["branch_jumps"] = jumps;
    emit(report, std::move(end));
}
} // namespace

void render_dts_ranges(const ooa_api_v1 &api, DtsHdInput *hd, const std::filesystem::path &input,
                       const DtsTrack *track, uint32_t movie_clock, const DtsOptions &options,
                       const std::string &target, const std::string &filters,
                       const std::filesystem::path &wave, std::ostream &report) {
    std::ifstream schedule(options.branch_path.empty() ? options.ranges_file : options.branch_path);
    std::ifstream source(input, std::ios::binary);
    if (!source || !schedule) throw std::runtime_error("cannot open DTS input, range file or branch path");
    auto config = sized<ooa_render_config>();
    config.profile = OOA_SCENE_PROFILE;
    config.layout = targets.at(target).first;
    if (config.layout == OOA_BINAURAL) config.binaural_filters = filters.c_str();
    options.configure_renderer(config);
    std::vector<Window> windows;
    if (!options.hd) {
        std::optional<ooa::mp4::PcmTimeline> movie;
        if (track) movie.emplace(dts_timeline(*track, movie_clock));
        auto index = build_uhd(api, source, track, options, config);
        return export_ranges(index, source, schedule, nullptr, windows, track, nullptr, options, target, filters,
                             wave, report, {}, movie ? &*movie : nullptr);
    }
    const auto reader = dts_reader_config(api, options);
    std::optional<unsigned> mix_lookahead;
    if (!hd) {
        const auto index = options.index_raw_hd(api, source, input, reader, config, &mix_lookahead);
        return export_ranges(index, source, schedule, nullptr, windows, nullptr, nullptr, options, target,
                             filters, wave, report, mix_lookahead);
    }
    config.sample_rate = options.hd->kind == DtsHdKind::objects ? 48000 : hd->sample_rate();
    ooa::DtsHdSeekIndex index(api, config, reader, options.interval, options.max_checkpoints);
    std::optional<PacketSeekSource> packets;
    if (hd->container().matroska()) packets.emplace(source);
    const auto delivered = [&](const ooa_frame_info &frame, const ooa_dts_info &dts) {
        if (!mix_lookahead) mix_lookahead = dts_mix_lookahead(api, dts);
        hd->deliver(frame, dts_group_aus(api, dts));
        if (hd->container().has_dts_placements()) return;
        for (auto slice : hd->windows()) {
            // Container windows are absolute. The index starts at the
            // first delivered AU, even when edits cut into that AU.
            slice.begin -= reader.start_sample;
            slice.end -= reader.start_sample;
            if (!windows.empty() && windows.back().end == slice.begin) windows.back().end = slice.end;
            else windows.push_back(slice);
        }
    };
    const auto discard_pcm = [](const auto&...) {};
    auto leading = options.xll_start.units;
    for (;;) {
        const auto unit = hd->next();
        if (unit.empty()) break;
        if (packets && !hd->packet_offset())
            hd->container().map_packet([&](uint64_t at, size_t bytes) { packets->add(at, bytes); });
        if (leading) {
            index.preroll(hd->source_offset(), unit);
            --leading;
            continue;
        }
        hd->queue_current();
        index.append(hd->source_offset(), unit, discard_pcm, delivered);
    }
    index.finish(discard_pcm, delivered);
    if (!index.decoded_frames()) throw std::runtime_error("DTS-HD input produced no frames");
    const auto movie = hd->container().dts_placements(reader.start_sample,
                                                      static_cast<int64_t>(index.decoded_frames()));
    export_ranges(index, source, schedule, packets ? &*packets : nullptr, windows, nullptr, hd, options, target,
                  filters, wave, report, mix_lookahead, movie ? &*movie : nullptr);
}
} // namespace cli
