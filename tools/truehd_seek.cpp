// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_seek.hpp>
#include "../src/cli/native_options.hpp"
#include "../src/cli/truehd_raw.hpp"
#include "../src/cli/truehd_container.hpp"
#include "../src/cli/packet_seek_source.hpp"
#ifdef OOA_HAVE_LAYOUT_FILE
#include "../src/cli/polar_layout.hpp"
#include "../src/cli/speaker_json.hpp"
#endif

#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string_view>

namespace {
using Clock = std::chrono::steady_clock;
using u64 = std::uint64_t;
using Index = ooa::TruehdSeekIndex;

constexpr auto usage =
    "ooa truehd seek --presentation 0|1|2|3 --ranges FILE\n"
    "  Presentation 3 exports 48 or 96 kHz signals in declared slot order.\n"
#ifdef OOA_TRUEHD_RENDER_COMMAND
    "  --target LAYOUT renders to speakers at 48 or 96 kHz.\n"
    "  [--evolution-clock pcm|metadata-48k] Select the encoder's clock for outer offsets and durations.\n"
    "  At 96 kHz the default accepts zero outer offset and no duration.\n"
#ifdef OOA_HAVE_LAYOUT_FILE
    "  Use --layout-file FILE.json instead of --target for 1-64 outputs with ooa-polar-v1.\n"
    "  The JSON report lists these speakers in PCM order under channel_order.\n"
#endif
    "  [--profile NAME] [--assume-au-offset]\n"
#ifdef OOA_HAVE_SCENE_BINAURAL
    "  --target binaural [--binaural-96k] [--filters oar-ambient|oar-direct|oar-reverberant]\n"
    "  --binaural-96k accepts 48 or 96 kHz raw FBA. Headphone output is always 48 kHz.\n"
    "  --head-poses FILE: lines of 'frame w x y z', 48 kHz frames before container edits\n"
#endif
#endif
    "  [--interval FRAMES] [--max-checkpoints N]\n"
    "  [--stream N] [--segment N]  (zero-based stream, independent MKV clock segment)\n"
    "  input output.f32le\n"
    "Ranges and checkpoint intervals count output frames. Each line gives a zero-based start and a positive count.\n"
    "The new output file contains the requested slices in order, interleaved in C API order.\n";

template<class T>
T number(std::string_view text) {
    T n{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, n);
    if (parsed.ec != std::errc{} || parsed.ptr != end) throw std::invalid_argument("invalid number");
    return n;
}

struct Options {
    ooa_truehd_config config{};
    u64 interval{24000};
    std::size_t limit{128};
    std::optional<unsigned> stream, segment;
    std::uint32_t evolution_clock{};
    bool binaural_96k{};
    const char* ranges{};
    const char* poses{};
#ifdef OOA_HAVE_LAYOUT_FILE
    const char* layout_file{};
#endif
};

Options parse(int argc, char** argv) {
    Options opt;
    auto& config = opt.config;
    config.struct_size = sizeof(config);
    bool selected = false;
    for (int i = 1; i < argc - 2; ++i) {
        const std::string_view key(argv[i]);
        if (key == "--assume-au-offset") {
            config.assume_au_offset = 1;
            continue;
        }
        if (key == "--binaural-96k" && !opt.binaural_96k) {
            opt.binaural_96k = true;
            continue;
        }
        if (++i >= argc - 2) throw std::invalid_argument(usage);
        const std::string_view value(argv[i]);
        if (key == "--presentation" && !selected) {
            config.presentation = number<unsigned>(value);
            if (config.presentation > OOA_TRUEHD_FOURTH) throw std::invalid_argument(usage);
            selected = true;
        } else if (key == "--target" && !selected) {
            const auto it = cli::targets.find(argv[i]);
            if (it == cli::targets.end())
                throw std::invalid_argument("expected a TrueHD speaker layout or binaural");
            config.layout = it->second.first;
            config.presentation = OOA_TRUEHD_FOURTH;
            selected = true;
#ifdef OOA_HAVE_LAYOUT_FILE
        } else if (key == "--layout-file" && !selected) {
            opt.layout_file = argv[i];
            config.layout = OOA_TRUEHD_CUSTOM;
            config.presentation = OOA_TRUEHD_FOURTH;
            selected = true;
#endif
        } else if (key == "--evolution-clock" && !opt.evolution_clock) {
            if (value == "pcm") opt.evolution_clock = OOA_TRUEHD_EVOLUTION_PCM;
            else if (value == "metadata-48k") opt.evolution_clock = OOA_TRUEHD_EVOLUTION_48K;
            else throw std::invalid_argument("--evolution-clock expects pcm or metadata-48k");
        } else if (key == "--filters" && !config.binaural_filters) {
            config.binaural_filters = argv[i];
        } else if (key == "--profile" && !config.native_profile_known) {
            const auto it = cli::native_profiles.find(value == "native-room-s420-s448-v2" ? "s420-s448-v2" : argv[i]);
            if (it == cli::native_profiles.end()) throw std::invalid_argument("unknown render profile");
            config.native_profile = it->second;
            config.native_profile_known = 1;
        } else if (key == "--interval") opt.interval = number<u64>(value);
        else if (key == "--max-checkpoints") opt.limit = number<std::size_t>(value);
        else if (key == "--ranges" && !opt.ranges) opt.ranges = argv[i];
        else if (key == "--head-poses" && !opt.poses) {
            opt.poses = argv[i];
            config.required_flags |= OOA_TRUEHD_CLONE_HEAD_POSES;
        }
        else if (key == "--segment" && !opt.segment) opt.segment = number<unsigned>(value);
        else if (key == "--stream" && !opt.stream) opt.stream = number<unsigned>(value);
        else throw std::invalid_argument(usage);
    }
    if (!selected || !opt.ranges) throw std::invalid_argument(usage);
    if (opt.binaural_96k && config.layout != OOA_BINAURAL)
        throw std::invalid_argument("--binaural-96k requires --target binaural");
    if (opt.evolution_clock &&
        (config.layout == OOA_TRUEHD_SIGNALS || (config.layout == OOA_BINAURAL && !opt.binaural_96k)))
        throw std::invalid_argument("--evolution-clock requires a speaker target or --binaural-96k");
    if (opt.poses && config.layout != OOA_BINAURAL) throw std::invalid_argument("--head-poses requires --target binaural");
    if (config.binaural_filters && config.layout != OOA_BINAURAL)
        throw std::invalid_argument("--filters requires --target binaural");
#ifdef OOA_HAVE_LAYOUT_FILE
    if (opt.layout_file) {
        if (config.native_profile_known && config.native_profile != OOA_NATIVE_RENDER_OOA_POLAR_V1)
            throw std::invalid_argument("--layout-file requires the ooa-polar-v1 profile");
        config.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
        config.native_profile_known = 1;
    }
#endif
    return opt;
}

Index open_index(const Options& options) {
    ooa_api_v1 api{};
    if (const auto status = ooa_get_api(1, 7, sizeof(api), &api); status != OOA_OK)
        throw Index::Error(status);
    auto config = options.config;
    if (config.layout != OOA_BINAURAL || options.binaural_96k) {
        // Each output mode negotiates its own rates. A worker without
        // the requested extension can still process a 48 kHz input.
        ooa_capability_query query{};
        query.struct_size = sizeof(query);
        if (config.layout == OOA_TRUEHD_SIGNALS) {
            query.feature = OOA_CAP_TRUEHD_DECODE;
            query.required_flags = config.presentation == OOA_TRUEHD_FOURTH ? OOA_TRUEHD_FOURTH_96K
                                                                             : OOA_TRUEHD_NATIVE_RATES;
        } else if (options.binaural_96k) {
            query.feature = OOA_CAP_TRUEHD_BINAURAL;
            query.required_flags = OOA_TRUEHD_BINAURAL_96K | OOA_TRUEHD_CLONEABLE |
                                   config.required_flags | options.evolution_clock;
        } else {
            query.feature = OOA_CAP_TRUEHD_RENDER;
            query.required_flags = OOA_TRUEHD_RENDER_96K | options.evolution_clock;
            query.native_profile_known = config.native_profile_known;
            query.native_profile = config.native_profile;
        }
        ooa_capability_info info{};
        info.struct_size = sizeof(info);
        const auto status = api.query_capability(&query, &info);
        if (status != OOA_OK && status != OOA_UNSUPPORTED) throw Index::Error(status);
        if (status == OOA_OK && info.supported) config.required_flags = query.required_flags;
        else if (options.binaural_96k) throw std::runtime_error("loaded libooa cannot apply --binaural-96k");
        else if (options.evolution_clock) throw std::runtime_error("loaded libooa cannot apply --evolution-clock");
    }
    return Index(api, config, options.interval, options.limit);
}

class Track {
    std::ifstream input_;
    Index index_;
    // A silent run occupies output frames without a coded frame address.
    static constexpr u64 silence = UINT64_MAX;
    struct Run { u64 first, coded; };
    std::vector<Run> runs_;
    std::vector<std::uint8_t> bytes_;
    u64 frames_{}, prefix_{};
    unsigned au_frames_{}, delay_{};
    unsigned source_rate_{};
    u64 source_frames_{};
    std::int64_t source_first_sample_{};
    std::optional<std::int64_t> pts_;
    std::pair<int, int> time_base_{};
    std::optional<cli::PacketSeekSource> packets_;

    void add_silence(u64 frames) {
        if (!frames) return;
        runs_.push_back({frames_, silence});
        frames_ += frames;
    }

    void map_packets(TruehdContainer& demux) {
        packets_.emplace(input_);
        const auto starts = demux.replay_starts();
        for (;;) {
            const auto packet = demux.next([this](std::uint64_t offset, std::size_t size) {
                packets_->add(offset, size);
            });
            if (packet.empty()) break;
            auto coded = index_.decoded_frames();
            index_.append(packet, [this](const ooa_truehd_block& block) {
                delay_ = block.delay_samples;
                au_frames_ = std::max(au_frames_, block.frames);
            });
            // Container cuts change the audible clock only. The decoder
            // and any pending motion continue through the discarded AUs.
            take(demux, coded, index_.decoded_frames());
        }
        // MP4 edits that repeat media or go back to it map later output
        // frames to earlier coded frames. Reads restore the nearest index
        // checkpoint as for any other start.
        const auto end = static_cast<std::int64_t>(index_.decoded_frames());
        for (const auto start : starts) {
            // A replay wholly inside the final AU's encoder padding has
            // no coded output. The following empty edits still count.
            const auto first = std::min(start, end);
            demux.replay(first, end, 0);
            take(demux, static_cast<u64>(first), static_cast<u64>(end));
        }
        add_silence(demux.remaining_silence());
    }

    void take(TruehdContainer& demux, u64 coded, u64 end) {
        while (coded < end) {
            const auto n = std::min<u64>(UINT32_MAX, end - coded);
            const auto run = demux.take(static_cast<unsigned>(n));
            if (run.keep) {
                add_silence(run.silence_before);
                if (runs_.empty() || runs_.back().coded == silence ||
                    coded != runs_.back().coded + (frames_ - runs_.back().first))
                    runs_.push_back({frames_, coded});
                frames_ += run.frames;
            }
            coded += run.frames;
        }
    }

    void load(u64 offset, std::span<std::uint8_t> bytes) {
        if (packets_) return packets_->read_at(offset, bytes);
        if (!input_.seekg(static_cast<std::streamoff>(prefix_ + offset)).read(
                reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            throw std::runtime_error("FBA random read failed");
    }

    // The whole trajectory precedes the first AU, on the decoded frame clock.
    void queue_poses(const char* path) {
        std::ifstream lines(path);
        if (!lines) throw std::runtime_error("cannot open head poses");
        for (std::string line; std::getline(lines, line);) {
            std::istringstream row(line);
            ooa_head_pose pose{sizeof(pose)};
            std::string frame, extra;
            if (!(row >> frame)) continue;
            pose.sample = number<std::int64_t>(frame);
            if (!(row >> pose.w >> pose.x >> pose.y >> pose.z) || row >> extra)
                throw std::invalid_argument("expected frame w x y z");
            index_.add_head_pose(pose);
        }
        if (lines.bad()) throw std::runtime_error("head pose read failed");
    }

public:
    Track(const char* path, const Options& options)
        : input_(path, std::ios::binary), index_(open_index(options)) {
        if (!input_) throw std::runtime_error("cannot open input");
        if (options.poses) queue_poses(options.poses);
        if (options.stream || options.segment || TruehdContainer::recognizes(input_)) {
            if (options.binaural_96k) throw std::invalid_argument("--binaural-96k requires raw TrueHD input");
            TruehdContainer demux(path, options.stream, options.segment);
            map_packets(demux);
            pts_ = demux.segment_pts();
            time_base_ = demux.time_base();
        } else
        {
            cli::TruehdRawInput raw;
            while (input_) {
                index_.append(raw.next(input_), [this](const ooa_truehd_block& block) {
                    if (!source_frames_) {
                        source_first_sample_ = block.source_sample;
                        source_rate_ = block.source_sample_rate;
                        delay_ = block.delay_samples;
                    }
                    source_frames_ += block.source_frames;
                });
            }
            prefix_ = raw.timestamp().size();
            if (input_.bad() || !input_.eof()) throw std::runtime_error("FBA read failed");
            input_.clear();
            frames_ = index_.decoded_frames();
            runs_.push_back({0, 0});
        }
        index_.finish();
    }

    void report_segment(unsigned segment) const {
        std::cout << R"(,"segment":)" << segment << R"(,"segment_pts":)" << pts_.value()
                  << R"(,"time_base":[)" << time_base_.first << ',' << time_base_.second << ']';
    }

    void report_source() const {
        std::cout << R"(,"source_sample_rate":)" << source_rate_ << R"(,"source_frames":)" << source_frames_
                  << R"(,"source_first_sample":)" << source_first_sample_ << R"(,"delay_samples":)" << delay_;
    }

    u64 frames() const { return frames_; }
    const Index& index() const { return index_; }

    Index::Cost write(u64 start, u64 count, u64 epoch, std::FILE* out) {
        if (!count || start >= frames_ || count > frames_ - start)
            throw std::out_of_range("range_out_of_bounds");
        const auto stride = index_.channels() * 4;
        if (count > static_cast<u64>(INT64_MAX) / stride) throw std::overflow_error("PCM range exceeds byte clock");
        const auto locate = [&](u64 at) {
            return std::prev(std::upper_bound(runs_.begin(), runs_.end(), at,
                [](u64 frame, const Run& r) { return frame < r.first; }));
        };
        auto run = locate(start);
        const auto final = locate(start + count - 1);
        Index::Cost total{};
        while (run <= final) {
            if (run->coded == silence) {
                const auto n = run == final ? count : std::next(run)->first - start;
                bytes_.assign(static_cast<std::size_t>(std::min<u64>(n, 1u << 16)) * stride, 0);
                for (auto left = n * stride; left;) {
                    const auto size = static_cast<std::size_t>(std::min<u64>(left, bytes_.size()));
                    if (std::fwrite(bytes_.data(), 1, size, out) != size) throw std::runtime_error("PCM write failed");
                    left -= size;
                }
                start += n;
                count -= n;
                ++run;
                continue;
            }
            auto position = run->coded + (start - run->first);
            auto last = run;
            // The AU containing the last audible sample is already decoded.
            // Include the headphone lookahead before skipping a complete AU.
            while (last != final) {
                const auto next = std::next(last);
                const auto past = last->coded + (next->first - last->first);
                // A replayed MP4 edit goes back to earlier coded frames.
                if (next->coded == silence || next->coded < past ||
                    index_.checkpoint_frame(next->coded) >= past + delay_ + au_frames_) break;
                last = next;
            }
            const auto until = last == final ? start + count : std::next(last)->first;
            const auto end = last->coded + (until - last->first);
            const auto cost = index_.read(position, end - position, epoch,
                [this](u64 offset, auto bytes) { load(offset, bytes); },
                [&](const ooa_truehd_block& block, unsigned first, unsigned n) {
                    bytes_.resize(n * block.channels * 4);
                    auto dst = bytes_.begin();
                    const auto limit = position + n;
                    while (run <= last && run->coded < limit) {
                        const auto run_end = run == last ? end : run->coded + (std::next(run)->first - run->first);
                        for (auto i = std::max(position, run->coded); i < std::min(limit, run_end); ++i) {
                            const auto frame = first + (i - position);
                            for (unsigned ch = 0; ch < block.channels; ++ch) {
                                auto bits = std::bit_cast<std::uint32_t>(block.planes[ch][frame]);
                                for (unsigned shift = 0; shift < 32; shift += 8)
                                    *dst++ = static_cast<std::uint8_t>(bits >> shift);
                            }
                        }
                        if (run_end > limit) break;
                        ++run;
                    }
                    position = limit;
                    const auto size = static_cast<std::size_t>(dst - bytes_.begin());
                    if (std::fwrite(bytes_.data(), 1, size, out) != size) throw std::runtime_error("PCM write failed");
                });
            total.bytes_read += cost.bytes_read;
            total.preroll_frames += cost.preroll_frames;
            count -= until - start;
            start = until;
        }
        return total;
    }
};
} // namespace

int ooa_truehd_seek_main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    std::FILE* out{};
    try {
        auto options = parse(argc, argv);
#ifdef OOA_HAVE_LAYOUT_FILE
        std::vector<ooa_speaker> layout;
        if (options.layout_file) {
            layout = cli::read_polar_layout(options.layout_file);
            options.config.speakers = cli::polar_speakers(layout);
        }
#endif
        std::ifstream schedule(options.ranges);
        if (!schedule) throw std::runtime_error("cannot open range file");
        const auto begin = Clock::now();
        Track track(argv[argc - 2], options);
        const auto ready = Clock::now();
        out = std::fopen(argv[argc - 1], "wbx");
        if (!out) throw std::runtime_error("expected a new PCM file");
        u64 ranges = 0;
        Index::Cost total{};
        for (std::string line; std::getline(schedule, line);) {
            std::istringstream row(line);
            std::string start, count, extra;
            if (!(row >> start)) continue;
            if (!(row >> count) || row >> extra) throw std::invalid_argument("expected start and count");
            const auto cost = track.write(number<u64>(start), number<u64>(count), ++ranges, out);
            total.preroll_frames += cost.preroll_frames;
            total.bytes_read += cost.bytes_read;
        }
        if (schedule.bad() || !ranges) throw std::runtime_error("invalid range file");
        if (std::fclose(out)) {
            std::remove(argv[argc - 1]);
            return 1;
        }
        out = nullptr;
        using Millis = std::chrono::duration<double, std::milli>;
        std::cout << "{\"frames\":" << track.frames() << ",\"channels\":" << track.index().channels()
                  << ",\"sample_rate\":" << track.index().sample_rate();
        if (options.segment) track.report_segment(*options.segment);
        if (options.binaural_96k) track.report_source();
#ifdef OOA_HAVE_LAYOUT_FILE
        if (options.layout_file) {
            boost::json::array order;
            for (const auto& s : layout) order.push_back(cli::speaker(s));
            std::cout << R"(,"target":"custom","native_profile":)" << options.config.native_profile
                      << R"(,"channel_order":)" << order;
        }
#endif
        std::cout << ",\"ranges\":" << ranges << ",\"checkpoints\":" << track.index().checkpoints()
                  << ",\"preroll_frames\":" << total.preroll_frames << ",\"bytes_read\":" << total.bytes_read
                  << ",\"indexing_ms\":" << Millis(ready - begin).count()
                  << ",\"ranges_ms\":" << Millis(Clock::now() - ready).count() << "}\n";
        return 0;
    } catch (const std::exception& e) {
        if (out) {
            std::fclose(out);
            std::remove(argv[argc - 1]);
        }
        std::cerr << e.what() << '\n';
        return 1;
    }
}
