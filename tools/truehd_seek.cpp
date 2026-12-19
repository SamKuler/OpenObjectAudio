// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_seek.hpp>
#include "../src/cli/native_options.hpp"
#ifdef OOA_TRUEHD_CONTAINERS
#include "../src/cli/truehd_container.hpp"
#include "../src/cli/packet_seek_source.hpp"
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
    "ooa_truehd_seek (--presentation 0|1|2|3 | --target LAYOUT) --ranges FILE\n"
    "  [--profile NAME] [--interval FRAMES] [--max-checkpoints N] [--assume-au-offset]\n"
    "  --target binaural accepts --filters oar-ambient|oar-direct|oar-reverberant\n"
#ifdef OOA_TRUEHD_CONTAINERS
    "  [--stream N] [--segment N]  (zero-based stream, independent MKV clock segment)\n"
#endif
    "  input output.f32le\n"
    "Each line contains a zero-based start frame and a positive frame count.\n"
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
    const char* ranges{};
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
        if (++i >= argc - 2) throw std::invalid_argument(usage);
        const std::string_view value(argv[i]);
        if (key == "--presentation" && !selected) {
            config.presentation = number<unsigned>(value);
            if (config.presentation > OOA_TRUEHD_FOURTH) throw std::invalid_argument(usage);
            selected = true;
        } else if (key == "--target" && !selected) {
            const auto it = cli::targets.find(argv[i]);
            if (it == cli::targets.end() || it->second.first == OOA_5_1_2_TOP_FRONT)
                throw std::invalid_argument("expected a TrueHD speaker layout or binaural");
            config.layout = it->second.first;
            config.presentation = OOA_TRUEHD_FOURTH;
            selected = true;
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
#ifdef OOA_TRUEHD_CONTAINERS
        else if (key == "--segment" && !opt.segment) opt.segment = number<unsigned>(value);
        else if (key == "--stream" && !opt.stream) opt.stream = number<unsigned>(value);
#endif
        else throw std::invalid_argument(usage);
    }
    if (!selected || !opt.ranges) throw std::invalid_argument(usage);
    if (config.presentation < OOA_TRUEHD_FOURTH) config.required_flags = OOA_TRUEHD_NATIVE_RATES;
    return opt;
}

class Track {
    std::ifstream input_;
    Index index_;
    struct Run { u64 first, coded; };
    std::vector<Run> runs_;
    std::vector<std::uint8_t> bytes_;
    u64 frames_{}, silence_{};
    unsigned au_frames_{}, delay_{};
    std::optional<std::int64_t> pts_;
    std::pair<int, int> time_base_{};
#ifdef OOA_TRUEHD_CONTAINERS
    std::optional<cli::PacketSeekSource> packets_;

    void map_packets(TruehdContainer& demux) {
        packets_.emplace(input_, demux.matroska());
        // A leading empty edit plays as silence. Media frames follow it.
        silence_ = frames_ = static_cast<u64>(demux.leading_silence());
        const auto starts = demux.replay_starts();
        for (;;) {
            const auto packet = demux.next();
            if (packet.empty()) break;
            packets_->add(demux.packet_position(), packet);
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
        const auto end = index_.decoded_frames();
        for (const auto start : starts) {
            demux.replay(start, static_cast<std::int64_t>(end), 0);
            take(demux, static_cast<u64>(start), end);
        }
    }

    void take(TruehdContainer& demux, u64 coded, u64 end) {
        while (coded < end) {
            const auto n = std::min<u64>(UINT32_MAX, end - coded);
            const auto run = demux.take(static_cast<unsigned>(n));
            if (run.keep) {
                if (runs_.empty() || coded - frames_ != runs_.back().coded - runs_.back().first)
                    runs_.push_back({frames_, coded});
                frames_ += run.frames;
            }
            coded += run.frames;
        }
    }
#endif

    void load(u64 offset, std::span<std::uint8_t> bytes) {
#ifdef OOA_TRUEHD_CONTAINERS
        if (packets_) return packets_->read_at(offset, bytes);
#endif
        if (!input_.seekg(static_cast<std::streamoff>(offset)).read(
                reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            throw std::runtime_error("FBA random read failed");
    }

public:
    Track(const char* path, const Options& options)
        : input_(path, std::ios::binary), index_(options.config, options.interval, options.limit) {
        if (!input_) throw std::runtime_error("cannot open input");
#ifdef OOA_TRUEHD_CONTAINERS
        if (options.stream || options.segment || TruehdContainer::recognizes(input_)) {
            TruehdContainer demux(path, options.stream, options.segment);
            map_packets(demux);
            pts_ = demux.segment_pts();
            time_base_ = demux.time_base();
        } else
#endif
        {
            std::array<std::uint8_t, 16384> buffer;
            while (input_) {
                input_.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
                index_.append(std::span(buffer).first(static_cast<std::size_t>(input_.gcount())));
            }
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

    u64 frames() const { return frames_; }
    const Index& index() const { return index_; }

    Index::Cost write(u64 start, u64 count, u64 epoch, std::FILE* out) {
        if (!count || start >= frames_ || count > frames_ - start)
            throw std::out_of_range("range_out_of_bounds");
        if (start < silence_) {
            const auto n = std::min(count, silence_ - start);
            bytes_.assign(static_cast<std::size_t>(std::min<u64>(n, 1u << 16)) * index_.channels() * 4, 0);
            for (auto left = n * index_.channels() * 4; left;) {
                const auto size = static_cast<std::size_t>(std::min<u64>(left, bytes_.size()));
                if (std::fwrite(bytes_.data(), 1, size, out) != size) throw std::runtime_error("PCM write failed");
                left -= size;
            }
            start += n;
            count -= n;
            if (!count) return {};
        }
        const auto locate = [&](u64 at) {
            return std::prev(std::upper_bound(runs_.begin(), runs_.end(), at,
                [](u64 frame, const Run& r) { return frame < r.first; }));
        };
        auto run = locate(start);
        const auto final = locate(start + count - 1);
        Index::Cost total{};
        while (run <= final) {
            auto position = run->coded + (start - run->first);
            auto last = run;
            // The AU containing the last audible sample is already decoded.
            // Include the headphone lookahead before skipping a complete AU.
            while (last != final) {
                const auto next = std::next(last);
                const auto past = last->coded + (next->first - last->first);
                // A replayed MP4 edit goes back to earlier coded frames.
                if (next->coded < past || index_.checkpoint_frame(next->coded) >= past + delay_ + au_frames_) break;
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

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    std::FILE* out{};
    try {
        const auto options = parse(argc, argv);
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
