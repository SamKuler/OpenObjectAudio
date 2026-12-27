// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>
#include "truehd_file.hpp"
#ifdef OOA_CLI_MYSOFA
#include "../src/cli/truehd_sofa.hpp"
#endif
#ifdef OOA_HAVE_LAYOUT_FILE
#include "../src/cli/polar_layout.hpp"
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
#include "../src/cli/truehd_poses.hpp"
#include "../src/renderers/scene_binaural.hpp"
#include "../src/renderers/truehd_bed.hpp"
#endif
#ifdef OOA_ISF_HEADER
#include OOA_ISF_HEADER
#endif

#include <algorithm>
#include <bit>
#include <cstdio>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>

namespace {
using namespace ooa;

constexpr std::pair<std::string_view, OamdLayout> layouts[]{
    {"2.0", OamdLayout::stereo}, {"5.1", OamdLayout::surround_5_1},
    {"5.1.2", OamdLayout::surround_5_1_2_top_side}, {"5.1.2-top-front", OamdLayout::surround_5_1_2_top_front},
    {"5.1.4", OamdLayout::surround_5_1_4}, {"5.1.6", OamdLayout::surround_5_1_6},
    {"7.1", OamdLayout::surround_7_1}, {"7.1.2", OamdLayout::surround_7_1_2_top_side},
    {"7.1.4", OamdLayout::surround_7_1_4}, {"7.1.6", OamdLayout::surround_7_1_6},
    {"9.1", OamdLayout::surround_9_1}, {"9.1.2", OamdLayout::surround_9_1_2_top_side},
    {"9.1.4", OamdLayout::surround_9_1_4}, {"9.1.6", OamdLayout::surround_9_1_6}};

void usage(std::ostream& out) {
    out << "ooa truehd render --target LAYOUT [--profile NAME] [--start-sample N] [--frames N] input output.f32le\n"
           "Render aligned fourth-presentation FBA to interleaved float32 (48/96 kHz speakers).\n"
           "At 96 kHz use --evolution-clock pcm|metadata-48k for a known outer offset and duration clock.\n"
           "Use --assume-au-offset only for encoders omitting a zero outer offset.\n"
           "MKV/MP4: --stream N selects a zero-based stream. MKV: --segment N selects a clock segment.\n"
#ifdef OOA_HAVE_LAYOUT_FILE
           "Use --layout-file FILE.json instead of --target for 1-64 speakers with ooa-polar-v1.\n"
#endif
           "Layouts:";
    for (auto [name, id] : layouts) out << ' ' << name;
    out << "\n"
#ifdef OOA_HAVE_SCENE_BINAURAL
           "Headphones: --target binaural [--binaural-96k] [--filters oar-ambient|oar-direct|oar-reverberant] via 7.1.4.\n"
           "--binaural-96k accepts 48 or 96 kHz FBA and delivers 48 kHz headphone output.\n"
#ifdef OOA_CLI_MYSOFA
           "Use --binaural-sofa FILE in place of --filters for 48 or 96 kHz SOFA responses.\n"
           "96 kHz responses require 96 kHz FBA and exclude --binaural-96k.\n"
#endif
           "--head-poses FILE: lines of 'frame w x y z', output frames before container edits.\n"
#endif
           "Profiles: native-room-s420-s448-v2 (default), ooa-room-v1, ooa-isf-reference-v1, ooa-isf-916-approx-v1, ooa-isf-overlap-v1, ooa-polar-v1.\n"
           "Ranges count from frame zero. The full stream is decoded and checked. Output must be a new file.\n";
}

constexpr std::pair<std::string_view, OamdRenderProfile> profiles[]{
    {"native-room-s420-s448-v2", OamdRenderProfile::native_room_s420_s448_v2},
    {"ooa-room-v1", OamdRenderProfile::ooa_room_v1},
    {"ooa-isf-reference-v1", OamdRenderProfile::ooa_isf_reference_v1},
    {"ooa-isf-916-approx-v1", OamdRenderProfile::ooa_isf_916_approx_v1},
    {"ooa-isf-overlap-v1", OamdRenderProfile::ooa_isf_overlap_v1},
    {"ooa-polar-v1", OamdRenderProfile::ooa_polar_v1}};

struct Options {
    std::string_view target, profile;
    TruehdRange range;
    bool assume_au_offset{};
    TruehdEvolutionClock clock{TruehdEvolutionClock::unambiguous};
    OamdRenderConfig config;
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::optional<std::string_view> filters;
    std::shared_ptr<const ExternalBinauralFilters> sofa;
    const char* poses{};
#endif
};

bool parse(int argc, char** argv, Options& options) {
    if (argc < 5) return false;
#ifdef OOA_CLI_MYSOFA
    const char* sofa_path = nullptr;
#endif
#ifdef OOA_HAVE_LAYOUT_FILE
    const char* layout_file = nullptr;
#endif
    for (int i = 1; i < argc - 2; ++i) {
        const std::string_view key(argv[i]);
        if (key == "--assume-au-offset") {
            options.assume_au_offset = true;
            continue;
        }
#ifdef OOA_HAVE_SCENE_BINAURAL
        if (key == "--binaural-96k" && !options.range.binaural_96k) {
            options.range.binaural_96k = true;
            continue;
        }
#endif
        if (++i >= argc - 2) return false;
        const std::string_view value(argv[i]);
        if (value.empty()) return false;
        if (key == "--target" && options.target.empty()) options.target = value;
        else if (key == "--profile" && options.profile.empty()) options.profile = value;
        else if (key == "--evolution-clock" && options.clock == TruehdEvolutionClock::unambiguous) {
            if (value == "pcm") options.clock = TruehdEvolutionClock::pcm;
            else if (value == "metadata-48k") options.clock = TruehdEvolutionClock::metadata_48k;
            else return false;
        }
#ifdef OOA_HAVE_LAYOUT_FILE
        else if (key == "--layout-file" && !layout_file) layout_file = argv[i];
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
        else if (key == "--filters") options.filters = value;
#ifdef OOA_CLI_MYSOFA
        else if (key == "--binaural-sofa" && !sofa_path) sofa_path = argv[i];
#endif
        else if (key == "--head-poses" && !options.poses) options.poses = argv[i];
#endif
        else if (!options.range.parse(key, value)) return false;
    }
#ifdef OOA_HAVE_LAYOUT_FILE
    if (layout_file) {
        if (!options.target.empty() || (!options.profile.empty() && options.profile != "ooa-polar-v1"))
            return false;
        options.target = "custom";
        options.profile = "ooa-polar-v1";
        for (const auto& item : cli::read_polar_layout(layout_file)) {
            Speaker speaker{static_cast<SpeakerRole>(item.role), {}, item.custom_id};
            if (item.position_known)
                speaker.position = PolarPosition{item.azimuth, item.elevation, item.distance};
            options.config.target.push_back(speaker);
        }
    }
#endif
    if (options.profile.empty()) options.profile = profiles[0].first;
    for (auto [name, id] : layouts)
        if (name == options.target) options.config.target = make_oamd_layout(id);
#ifdef OOA_HAVE_SCENE_BINAURAL
#ifdef OOA_CLI_MYSOFA
    if (sofa_path) {
        if (options.target != "binaural" || options.filters) return false;
        options.sofa = cli::load_truehd_sofa(sofa_path);
        options.filters = options.sofa->set().name;
    }
#endif
    if (options.target == "binaural") {
        const bool native96 = options.sofa && options.sofa->set().sample_rate == 96000;
        if (native96 && options.range.binaural_96k) return false;
        if (!native96 && !options.range.binaural_96k && options.clock != TruehdEvolutionClock::unambiguous)
            return false;
        options.config.target = make_oamd_layout(OamdLayout::surround_7_1_4);
        if (!options.filters) options.filters = default_binaural_filter_set;
    } else if (options.filters || options.range.binaural_96k || options.poses) return false;
#endif
    if (options.config.target.empty()) return false;
    options.config.sample_rate = 48000;
#ifdef OOA_ISF_HEADER
    options.config.isf_matrices = etsi_ts103190::isf_matrices;
#endif
    for (auto [name, id] : profiles)
        if (name == options.profile) {
            options.config.profile = id;
            return true;
        }
    return false;
}

enum class Output { speakers, binaural, binaural_native };

// The renderer and its headphone filters, copied together for MP4 edits
// that replay earlier media.
template<Output mode>
struct Worker {
    std::unique_ptr<TruehdRenderer> renderer;
    std::uint64_t source_origin{};
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::unique_ptr<SceneBinauralRenderer> ears;
    ooa::detail::TruehdBinauralBed bed;
#endif
    auto push(std::span<const std::uint8_t> bytes) {
        // The default headphone mode requires a 48 kHz source.
        auto block = [&] {
            if constexpr (mode == Output::binaural) return renderer->push(bytes);
            else return renderer->push_native(bytes);
        }();
        if constexpr (mode != Output::speakers) {
            // Put the already rendered bed on the trajectory's zero-based
            // clock before decimation, including an odd first restart.
            if (block.status == TruehdStatus::unit_ready) {
                if (!block.byte_offset) source_origin = block.output_sample;
                block.output_sample -= source_origin;
            }
        }
        return block;
    }
    TruehdRenderResult finish() { return renderer->finish(); }
};

template<Output mode>
std::unique_ptr<Worker<mode>> copy_worker(const Worker<mode>& from) {
    auto to = std::make_unique<Worker<mode>>();
    to->renderer = from.renderer->clone(0);
    to->source_origin = from.source_origin;
#ifdef OOA_HAVE_SCENE_BINAURAL
    if constexpr (mode != Output::speakers) {
        to->bed = from.bed;
        to->ears = from.ears->clone(0);
        if (!to->ears) throw std::runtime_error("binaural state cannot be copied for an MP4 edit replay");
    }
#endif
    return to;
}

template<Output mode>
bool render(TruehdInput& input, std::FILE* output, std::unique_ptr<TruehdRenderer> renderer, const Options& options) {
    std::vector<std::uint8_t> packed;
    unsigned delay_remaining = 0, sample_rate = 0;
    auto channels = static_cast<unsigned>(options.config.target.size());
    auto worker = std::make_unique<Worker<mode>>();
    worker->renderer = std::move(renderer);
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::int64_t last_pose{};
    if constexpr (mode != Output::speakers) {
        SceneBinauralConfig config;
        config.rendered_bed = true;
        config.filters = *options.filters;
        if (options.sofa) {
            config.sample_rate = options.sofa->set().sample_rate;
            config.external_filters.push_back(options.sofa);
        }
        // Replayed edits restore saved filter states.
        config.retain_bed_history = input.replays();
        config.retain_head_poses = input.replays() && options.poses;
        auto setup = SceneBinauralRenderer::create(config);
        if (!setup.renderer) {
            std::cerr << (setup.error == RenderError::unknown_binaural_filters ?
                          "unknown_binaural_filters" : "binaural_setup_failed") << '\n';
            return false;
        }
        worker->ears = std::move(setup.renderer);
        if (options.poses) {
            const auto count = cli::read_truehd_poses(options.poses, [&](const auto& p) {
                if (worker->ears->add_head_pose(p.sample, {p.w, p.x, p.y, p.z}) != RenderError::none)
                    throw std::invalid_argument("invalid TrueHD head pose");
                last_pose = p.sample;
            });
            if (!count) throw std::invalid_argument("empty head pose file");
        }
        channels = 2;
    } else
#endif
        input.output_format(channels * 4);
    const auto fill = [&](unsigned count) {
        packed.assign(static_cast<std::size_t>(count) * channels * 4, 0);
        if (std::fwrite(packed.data(), 1, packed.size(), output) != packed.size()) {
            std::cerr << "PCM write error\n";
            return false;
        }
        return true;
    };
    // Resolve the user range on the delay-compensated output clock. Even a
    // slice starting mid-stream needs the preceding samples in the filters.
    const auto write = [&](const auto& planes, unsigned frames) {
        const auto delay = std::min(frames, delay_remaining);
        delay_remaining -= delay;
        return input.select(frames - delay, [&](unsigned first, unsigned count) {
            packed.resize(static_cast<std::size_t>(count) * channels * 4);
            auto out = packed.begin();
            for (auto i = delay + first; i < delay + first + count; ++i) {
                for (unsigned ch = 0; ch < channels; ++ch) {
                    const auto bits = std::bit_cast<std::uint32_t>(planes[ch][i]);
                    for (unsigned k = 0; k < 32; k += 8)
                        *out++ = static_cast<std::uint8_t>(bits >> k);
                }
            }
            if (std::fwrite(packed.data(), 1, packed.size(), output) != packed.size()) {
                std::cerr << "PCM write error\n";
                return false;
            }
            return true;
        }, fill);
    };
    const auto consume = [&](const auto& block) {
#ifdef OOA_HAVE_SCENE_BINAURAL
        if constexpr (mode != Output::speakers) {
            if constexpr (mode == Output::binaural_native) {
                if (!options.range.binaural_96k && block.sample_rate != worker->ears->filters().sample_rate)
                    throw std::runtime_error("binaural_sample_rate_mismatch");
            }
            // The C reader and seek index express poses on the restart
            // clock. The last keyframe must fit that clock too.
            if (!sample_rate && options.poses) {
                auto origin = static_cast<std::int64_t>(worker->source_origin);
                if constexpr (mode == Output::binaural_native) {
                    if (options.range.binaural_96k && block.sample_rate == 96000) origin /= 2;
                }
                if (last_pose > INT64_MAX - origin) throw std::out_of_range("TrueHD head pose beyond the sample clock");
            }
            const auto result = worker->bed.process(*worker->ears, block, options.config.target);
            if (!result.audio) {
                std::cerr << "Binaural rendering failed at byte "
                          << input.timestamp().size() + input.companion_bytes() + block.byte_offset << '\n';
                return false;
            }
            if (!sample_rate) {
                sample_rate = result.audio->info.sample_rate;
                delay_remaining = worker->bed.delay_samples(*worker->ears);
                input.output_format(channels * 4, delay_remaining);
            }
            return write(result.audio->planes, result.audio->info.sample_count);
        } else
#endif
        {
            sample_rate = block.sample_rate;
            return write(block.planes, block.frames);
        }
    };
    // Headphone filters trail their input. Each pass of an MP4 edit replay
    // ends with that tail.
    const auto drain = [&]([[maybe_unused]] Worker<mode>& done) {
#ifdef OOA_HAVE_SCENE_BINAURAL
        if constexpr (mode != Output::speakers) {
            const auto tail = done.bed.flush(*done.ears, 0, options.config.target);
            const auto delay = done.bed.delay_samples(*done.ears);
            if (!tail.audio || tail.audio->info.sample_count < delay) {
                std::cerr << "Binaural flush failed\n";
                return false;
            }
            return write(tail.audio->planes, delay);
        }
#endif
        return true;
    };
    if (!truehd_blocks(input, worker, copy_worker<mode>, consume, drain)) return false;
    if (!input.finish_silence(fill)) return false;
    const auto written = input.written();
    std::cout << sample_rate << " Hz, " << options.target;
    if (options.target == "custom") std::cout << " (" << channels << " channels)";
    std::cout << ", " << written << " frames, " << options.profile;
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (options.filters) std::cout << ", " << *options.filters;
#endif
    std::cout << '\n';
    report_replays(input);
    return true;
}
} // namespace

int ooa_truehd_render_main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        usage(std::cout);
        return 0;
    }
    Options options;
    if (!parse(argc, argv, options)) {
        usage(std::cerr);
        return 2;
    }
    auto setup = ooa::TruehdRenderer::create_native(options.config, options.assume_au_offset, options.clock);
    if (!setup.renderer) {
        std::cerr << truehd_render_error(setup.error) << '\n';
        return 1;
    }
    return truehd_file(argv[argc - 2], argv[argc - 1], options.range, [&](TruehdInput& input, std::FILE* output) {
#ifdef OOA_HAVE_SCENE_BINAURAL
        if (options.range.binaural_96k || options.sofa)
            return render<Output::binaural_native>(input, output, std::move(setup.renderer), options);
        if (options.filters) return render<Output::binaural>(input, output, std::move(setup.renderer), options);
#endif
        return render<Output::speakers>(input, output, std::move(setup.renderer), options);
    });
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
