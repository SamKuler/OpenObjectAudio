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
#include <string_view>
#include <thread>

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
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) return ts.tv_sec * 1e6 + ts.tv_nsec * .001;
#endif
    return -1;
}

struct Worker {
    Target target;
    std::vector<double> decode_us, render_us, work_us, cpu_us;
    std::size_t slow{};
    double longest{}, longest_cpu{-1};

    void run(const char* path, auto emit) {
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

        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open stream");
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
            if (pos == size) {
                input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
                if (input.bad()) throw std::runtime_error("Stream read failed");
                size = static_cast<std::uint32_t>(input.gcount());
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
            if (used_cpu >= 0) cpu_us.push_back(used_cpu);
            if (work > 1e6 * f.sample_count / rate) ++slow;
            if (work > longest) {
                longest = work;
                longest_cpu = used_cpu;
            }
            work_us.push_back(work);
            if (out.output_frames != f.sample_count || out.committed_frames != f.sample_count ||
                out.start_sample != next || out.delay_samples || out.filter_tail)
                throw std::runtime_error("Unexpected PSR output clock");
            next += f.sample_count;
            decode_us.push_back(Micros(decoded - begin).count());
            render_us.push_back(Micros(rendered - decoded).count());
            owned.reset();
            emit(std::span<const float>(pcm));
            cpu = thread_us();
            begin = Clock::now();
        }
        ooa_render_result tail{};
        tail.struct_size = sizeof(tail);
        if (api.renderer_drain(instance, &tail) != OOA_END) throw std::runtime_error("Unexpected PSR tail");
    }
};

void measure(const char* path, Target target, unsigned frames, unsigned period, unsigned depth,
             bool paced, const char* reference) {
    const std::size_t periods = (frames - 1) / period + 1;
    const std::size_t width = period * target.channels;
    const std::size_t samples = static_cast<std::size_t>(frames) * target.channels;
    // At 48 kHz one DTS-UHD AU spans at most eight 512-sample intervals.
    playout::PcmPeriods queue(width, depth, 8 * 512 * target.channels);
    std::vector<float> buffer(width);
    std::vector<double> copy_us(periods), wake_us(periods);
    double worst_wake{};
    std::vector<float> expected;
    if (reference) {
        std::ifstream file(reference, std::ios::binary);
        expected.resize(samples);
        if (!file.read(reinterpret_cast<char*>(expected.data()), samples * sizeof(float)) ||
            file.peek() != std::ifstream::traits_type::eof())
            throw std::runtime_error("Expected interleaved native float32 PCM for the entire clip");
    }
    bool mismatch{};
    std::exception_ptr error;
    std::atomic<bool> failed{};
    Worker worker{target, {}, {}, {}, {}};
    const auto start = Clock::now();
    std::thread producer([&] {
        try {
            std::size_t written{};
            worker.run(path, [&](std::span<const float> pcm) {
                if (pcm.size() > samples - written) throw std::runtime_error("Unexpected extra frames");
                written += pcm.size();
                queue.publish(pcm, written == samples);
                if (written == samples) return;
                while (const auto wait = queue.periods_until_refill()) {
                    // The first period can be consumed immediately. Recheck
                    // halfway through longer waits in case the sink catches up.
                    if (!paced) std::this_thread::yield();
                    else if (wait > 1) std::this_thread::sleep_for(offset(wait / 2, period, rate));
                    else std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            });
            if (written != samples) throw std::runtime_error("Stream ended before the expected frame count");
        } catch (...) {
            error = std::current_exception();
            failed.store(true);
        }
    });

    const auto primed = std::min<std::size_t>(periods, depth);
    while (queue.available() < primed && !failed.load()) std::this_thread::yield();
    const auto ready_at_start = queue.available();
    const auto origin = Clock::now();
    const auto due = [&](std::size_t tick) { return origin + offset(tick, period, rate); };
    std::size_t delivered{}, underruns{}, late_supply{}, missed{};
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
    std::size_t callback_allocations{};
#else
    constexpr auto callback_allocations = "null";
#endif
    double energy{};
    while (delivered < periods && !failed.load()) {
        const auto tick = delivered + underruns;
        if (paced) std::this_thread::sleep_until(due(tick));
        else if (!queue.available()) {
            std::this_thread::yield();
            continue;
        }
        const auto n = std::min(width, samples - delivered * width);
        const auto woke = Clock::now();
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
        counting = true;
#endif
        Clock::time_point supplied;
        const bool audio = queue.pull(std::span(buffer).first(n), supplied);
        const auto end = Clock::now();
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
        counting = false;
        callback_allocations += allocations;
        allocations = 0;
#endif
        if (paced) {
            wake_us[delivered] = Micros(woke - due(tick)).count();
            worst_wake = std::max(worst_wake, wake_us[delivered]);
            if (end > due(tick + 1)) ++missed;
        }
        if (!audio) {
            ++underruns;
            continue;
        }
        if (paced && supplied > due(tick)) ++late_supply;
        copy_us[delivered] = Micros(end - woke).count();
        if (reference && std::memcmp(buffer.data(), expected.data() + delivered * width, n * sizeof(float)))
            mismatch = true;
        for (std::size_t i = 0; i < n; ++i) energy += double(buffer[i]) * buffer[i];
        ++delivered;
    }
    producer.join();
    const auto elapsed = Clock::now() - start;
    if (error) std::rethrow_exception(error);
#ifdef OOA_PLAYOUT_CHECK_ALLOCATIONS
    if (callback_allocations) throw std::runtime_error("Allocation in callback");
#endif
    if (mismatch) throw std::runtime_error("Queued PCM differs from reference");
    std::cout.precision(17);
    std::cout << "{\"layout\":\"" << target.name << "\",\"frames\":" << frames
              << ",\"access_units\":" << worker.decode_us.size() << ",\"period_frames\":" << period
              << ",\"periods\":" << delivered << ",\"primed\":" << primed
              << ",\"ready_at_start\":" << ready_at_start
              << ",\"paced\":" << std::boolalpha << paced << ",\"energy\":" << energy
              << ",\"startup_us\":" << Micros(origin - start).count()
              << ",\"elapsed_us\":" << Micros(elapsed).count()
              << ",\"over_au_duration\":" << worker.slow
              << ",\"work_us\":" << summary(std::move(worker.work_us))
              << ",\"thread_cpu_us\":" << (worker.cpu_us.size() == worker.decode_us.size()
                                                ? summary(std::move(worker.cpu_us)) : "null")
              << ",\"slowest_au_cpu_us\":" << (worker.longest_cpu >= 0 ? std::to_string(worker.longest_cpu) : "null")
              << ",\"decode_us\":" << summary(std::move(worker.decode_us))
              << ",\"render_us\":" << summary(std::move(worker.render_us))
              << ",\"copy_us\":" << summary(std::move(copy_us))
              << ",\"delivered_wake_us\":" << (paced ? summary(std::move(wake_us)) : "null")
              << ",\"max_wake_us\":" << worst_wake
              << ",\"after_tick\":" << late_supply << ",\"underruns\":" << underruns
              << ",\"missed_periods\":" << missed << ",\"allocations_in_callback\":" << callback_allocations << "}\n";
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 6 && argc != 7 && (argc != 8 || std::string_view(argv[6]) != "--compare"))
        throw std::runtime_error("usage: ooa_dts_psr_playout INPUT LAYOUT FRAMES PERIOD DEPTH [--paced | --compare FILE]");
    const bool paced = argc == 7;
    if (paced && std::string_view(argv[6]) != "--paced") throw std::runtime_error("Expected --paced");
    const auto it = std::ranges::find(targets, argv[2], &Target::name);
    if (it == std::end(targets)) throw std::runtime_error("Expected 5.1, 7.1, 5.1.4 or 7.1.4");
    measure(argv[1], *it, number(argv[3], rate * 600), number(argv[4], 8192), number(argv[5], 128),
            paced, argc == 8 ? argv[7] : nullptr);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
