// SPDX-License-Identifier: Apache-2.0
// The worker decodes and renders whole AUs. The simulated device only reads
// precomputed periods. Timing is diagnostic, never a CI pass criterion.
#include <ooa/ooa.h>
#include "pcm_periods.hpp"
#include "playout_timing.hpp"

#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
#include "fixtures/playout_measure.hpp"
#endif

#include <array>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

namespace {
constexpr unsigned rate = 48000;

struct Target {
    std::string_view name;
    unsigned layout, channels;
};
constexpr Target targets[]{{"5.1", OOA_5_1, 6}, {"7.1", OOA_7_1, 8},
                           {"5.1.4", OOA_5_1_4, 10}, {"7.1.4", OOA_7_1_4, 12}};

void check(ooa_status status, const char* op) {
    if (status != OOA_OK)
        throw std::runtime_error(std::string(op) + ": status " + std::to_string(status));
}

// CPU time of the submitting thread excludes sleep, scheduling delays
// and parallel work performed by other threads.
double thread_us() {
#ifdef CLOCK_THREAD_CPUTIME_ID
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return static_cast<double>(ts.tv_sec) * 1e6 + static_cast<double>(ts.tv_nsec) * .001;
#endif
    return -1;
}

// Read whatever a pipe has supplied. A buffered 4 KiB read could block on
// the next packet even when the current packet already completes an AU.
// The host must also be able to cancel while the writer is idle.
std::uint32_t read_stdin(std::span<std::uint8_t> bytes, std::stop_token stop) {
#ifdef _WIN32
    const auto handle = GetStdHandle(STD_INPUT_HANDLE);
    const auto type = GetFileType(handle);
    while (!stop.stop_requested()) {
        if (type == FILE_TYPE_PIPE) {
            DWORD available{};
            if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr)) {
                if (GetLastError() == ERROR_BROKEN_PIPE) return 0;
                throw std::runtime_error("Cannot inspect input pipe");
            }
            if (!available) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
        } else if (type != FILE_TYPE_DISK) {
            throw std::runtime_error("Expected a pipe or redirected file");
        }
        DWORD n{};
        if (ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr)) return n;
        if (GetLastError() == ERROR_BROKEN_PIPE) return 0;
        throw std::runtime_error("Stream read failed");
    }
#else
    pollfd source{STDIN_FILENO, POLLIN, 0};
    while (!stop.stop_requested()) {
        const auto ready = poll(&source, 1, 20);
        if (!ready || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0) throw std::runtime_error("Cannot poll input");
        const auto n = read(STDIN_FILENO, bytes.data(), bytes.size());
        if (n >= 0) return static_cast<std::uint32_t>(n);
        if (errno != EINTR && errno != EAGAIN) throw std::runtime_error("Stream read failed");
    }
#endif
    return 0;
}

struct Worker {
    Target target;
    Timings decode_us{}, render_us{}, work_us{}, cpu_us{};
    std::uint64_t slow{};
    double longest{}, longest_cpu{-1};

    void run(const char* path, std::stop_token stop, auto emit) {
        ooa_api_v1 api{};
        check(ooa_get_api(1, 55, sizeof(api), &api), "ABI");
        ooa_dts_config config{};
        config.struct_size = sizeof(config);
        config.input_mode = OOA_BYTE_STREAM;
        config.presentation = OOA_DTS_UHD_OBJECTS;
        ooa_dts_reader* reader{};
        check(api.dts_create(&config, &reader), "DTS reader");
        std::unique_ptr<ooa_dts_reader, decltype(api.dts_destroy)> dts(reader, api.dts_destroy);

        ooa_render_config render{};
        render.struct_size = sizeof(render);
        render.profile = OOA_SCENE_PROFILE;
        render.sample_rate = rate;
        render.layout = target.layout;
        render.required_flags = target.layout == OOA_5_1 ? OOA_RENDER_PSR_5_1 : OOA_RENDER_PSR_AUTO;
        ooa_renderer* instance{};
        check(api.renderer_create(&render, &instance), "PSR renderer");
        std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)> renderer(instance, api.renderer_destroy);

        std::ifstream input;
        if (std::string_view(path) != "-") {
            input.open(path, std::ios::binary);
            if (!input) throw std::runtime_error("Cannot open stream");
        }
        std::array<std::uint8_t, 4096> bytes;
        std::uint32_t pos{}, size{};
        std::int64_t next{};
        std::vector<float> pcm;
        std::array<float*, 12> planes{};
        std::array<std::uint32_t, 12> strides;
        strides.fill(target.channels);
        auto cpu = thread_us();
        auto begin = Clock::now();
        for (;;) {
            if (stop.stop_requested()) return;
            if (pos == size) {
                if (input.is_open()) {
                    input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
                    if (input.bad()) throw std::runtime_error("Stream read failed");
                    size = static_cast<std::uint32_t>(input.gcount());
                } else {
                    size = read_stdin(bytes, stop);
                    if (stop.stop_requested()) return;
                }
                pos = 0;
            }
            ooa_frame* frame{};
            std::uint32_t used{};
            const auto status = size ? api.dts_push(reader, bytes.data() + pos, size - pos, &used, &frame)
                                     : api.dts_finish(reader, &frame);
            pos += used;
            if (status == OOA_END) break;
            if (status == OOA_NEED_INPUT && used) continue;
            check(status, "DTS input");
            std::unique_ptr<ooa_frame, decltype(api.frame_release)> owned(frame, api.frame_release);
            ooa_frame_info f{};
            f.struct_size = sizeof(f);
            check(api.frame_info(frame, &f), "Frame");
            if (!f.scene_bound || f.sample_rate != rate || f.start_sample != next || !f.sample_count)
                throw std::runtime_error("Expected a contiguous 48 kHz object stream");
            const auto decoded = Clock::now();
            pcm.resize(static_cast<std::size_t>(target.channels) * f.sample_count);
            for (unsigned c = 0; c < target.channels; ++c) planes[c] = pcm.data() + c;
            const ooa_audio_buffer buf{sizeof(buf), target.channels, f.sample_count, planes.data(), strides.data()};
            ooa_render_result out{};
            out.struct_size = sizeof(out);
            check(api.renderer_process(instance, frame, &buf, &out), "PSR");
            const auto rendered = Clock::now();
            const auto end_cpu = thread_us();
            const auto work = Micros(rendered - begin).count();
            const auto used_cpu = cpu >= 0 && end_cpu >= cpu ? end_cpu - cpu : -1.;
            if (used_cpu >= 0) cpu_us.add(used_cpu);
            if (work > 1e6 * f.sample_count / rate) ++slow;
            if (work > longest) {
                longest = work;
                longest_cpu = used_cpu;
            }
            work_us.add(work);
            if (out.output_frames != f.sample_count || out.committed_frames != f.sample_count ||
                out.start_sample != next || out.delay_samples || out.filter_tail)
                throw std::runtime_error("Unexpected PSR output clock");
            next += f.sample_count;
            decode_us.add(Micros(decoded - begin).count());
            render_us.add(Micros(rendered - decoded).count());
            owned.reset();
            emit(std::span<const float>(pcm));
            cpu = thread_us();
            begin = Clock::now();
        }
        if (!next) throw std::runtime_error("Empty DTS-UHD stream");
        ooa_render_result tail{};
        tail.struct_size = sizeof(tail);
        if (api.renderer_drain(instance, &tail) != OOA_END) throw std::runtime_error("Unexpected PSR tail");
    }
};

void measure(const char* path, Target target, unsigned expected_frames, unsigned period, unsigned depth,
             bool paced, const char* reference) {
    const std::size_t width = period * target.channels;
    // At 48 kHz one DTS-UHD AU spans at most eight 512-sample intervals.
    playout::PcmPeriods queue(width, depth, 8 * 512 * target.channels);
    std::vector<float> buffer(width), expected(reference ? width : 0);
    Timings copy_us, wake_us;
    double worst_wake{};
    std::ifstream file;
    if (reference) {
        file.open(reference, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot open reference PCM");
    }

    std::exception_ptr error;
    Worker worker{target};
    const auto start = Clock::now();
    std::jthread producer([&](std::stop_token stop) {
        try {
            std::uint64_t written{};
            worker.run(path, stop, [&](std::span<const float> pcm) {
                written += pcm.size() / target.channels;
                if (expected_frames && written > expected_frames) throw std::runtime_error("Unexpected extra frames");
                queue.publish(pcm);
                if (written == expected_frames) return;
                while (const auto wait = queue.periods_until_refill()) {
                    if (stop.stop_requested()) return;
                    // The first period can be consumed immediately. Recheck
                    // halfway through longer waits in case the sink catches up.
                    if (!paced) std::this_thread::yield();
                    else if (wait > 1) std::this_thread::sleep_for(offset(wait / 2, period, rate));
                    else std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            });
            if (stop.stop_requested()) return;
            if (expected_frames && written != expected_frames)
                throw std::runtime_error("Stream ended before the expected frame count");
            queue.publish({}, true);
        } catch (...) {
            error = std::current_exception();
            queue.abort();
        }
    });

    const auto ready_at_start = queue.wait_for(depth);
    const auto primed = std::min<std::size_t>(ready_at_start, depth);
    const auto origin = Clock::now();
    const auto due = [&](std::uint64_t tick) { return origin + offset(tick, period, rate); };
    std::uint64_t delivered{}, frames{}, underruns{}, buffering{}, late_supply{}, missed{};
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
    std::size_t callback_allocations{};
#else
    constexpr auto callback_allocations = "null";
#endif
    double energy{};
    for (std::uint64_t tick = 0;; ++tick) {
        if (paced) std::this_thread::sleep_until(due(tick));
        else if (!queue.wait_for(1)) break;
        const auto woke = Clock::now();
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
        counting = true;
#endif
        Clock::time_point supplied;
        const auto audio = queue.pull(buffer, supplied);
        const auto end = Clock::now();
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
        counting = false;
        callback_allocations += allocations;
        allocations = 0;
#endif
        if (!audio && audio.last) break;
        if (paced) {
            const auto late = Micros(woke - due(tick)).count();
            if (audio) wake_us.add(late);
            worst_wake = std::max(worst_wake, late);
            if (end > due(tick + 1)) ++missed;
        }
        if (!audio) {
            if (audio.buffering) ++buffering;
            else ++underruns;
            continue;
        }
        if (paced && supplied > due(tick)) ++late_supply;
        copy_us.add(Micros(end - woke).count());
        if (reference) {
            const auto bytes = audio.samples * sizeof(float);
            if (!file.read(reinterpret_cast<char*>(expected.data()), static_cast<std::streamsize>(bytes)) ||
                std::memcmp(buffer.data(), expected.data(), bytes))
                throw std::runtime_error("Queued PCM differs from reference");
        }
        for (std::size_t i = 0; i < audio.samples; ++i) energy += double(buffer[i]) * buffer[i];
        ++delivered;
        frames += audio.samples / target.channels;
        if (audio.last) break;
    }
    producer.join();
    const auto elapsed = Clock::now() - start;
    if (error) std::rethrow_exception(error);
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
    if (callback_allocations) throw std::runtime_error("Allocation in callback");
#endif
    if (reference && (file.peek() != std::ifstream::traits_type::eof() || file.bad()))
        throw std::runtime_error("Expected exactly one stream of interleaved native float32 PCM");
    std::cout.precision(17);
    std::cout << "{\"layout\":\"" << target.name << "\",\"frames\":" << frames
              << ",\"access_units\":" << worker.decode_us.size() << ",\"period_frames\":" << period
              << ",\"periods\":" << delivered << ",\"primed\":" << primed
              << ",\"ready_at_start\":" << ready_at_start
              << ",\"paced\":" << std::boolalpha << paced << ",\"energy\":" << energy
              << ",\"startup_us\":" << Micros(origin - start).count()
              << ",\"elapsed_us\":" << Micros(elapsed).count()
              << ",\"percentile_window\":" << Timings::capacity
              << ",\"over_au_duration\":" << worker.slow
              << ",\"work_us\":" << std::move(worker.work_us).report()
              << ",\"thread_cpu_us\":" << (worker.cpu_us.size() == worker.decode_us.size()
                                                ? std::move(worker.cpu_us).report() : "null")
              << ",\"slowest_au_cpu_us\":" << (worker.longest_cpu >= 0 ? std::to_string(worker.longest_cpu) : "null")
              << ",\"decode_us\":" << std::move(worker.decode_us).report()
              << ",\"render_us\":" << std::move(worker.render_us).report()
              << ",\"copy_us\":" << std::move(copy_us).report()
              << ",\"delivered_wake_us\":" << (paced ? std::move(wake_us).report() : "null")
              << ",\"max_wake_us\":" << worst_wake
              << ",\"after_tick\":" << late_supply << ",\"underruns\":" << underruns
              << ",\"buffering_periods\":" << buffering
              << ",\"missed_periods\":" << missed << ",\"allocations_in_callback\":" << callback_allocations << "}\n";
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 6 && argc != 7 && (argc != 8 || std::string_view(argv[6]) != "--compare"))
        throw std::runtime_error("usage: ooa_dts_psr_playout INPUT LAYOUT FRAMES|auto PERIOD DEPTH [--paced | --compare FILE]");
    const bool paced = argc == 7;
    if (paced && std::string_view(argv[6]) != "--paced") throw std::runtime_error("Expected --paced");
    const auto it = std::ranges::find(targets, argv[2], &Target::name);
    if (it == std::end(targets)) throw std::runtime_error("Expected 5.1, 7.1, 5.1.4 or 7.1.4");
    const auto frames = std::string_view(argv[3]) == "auto" ? 0u : number(argv[3], UINT32_MAX);
    measure(argv[1], *it, frames, number(argv[4], 8192), number(argv[5], 128),
            paced, argc == 8 ? argv[7] : nullptr);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
