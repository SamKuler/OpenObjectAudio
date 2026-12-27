// SPDX-License-Identifier: Apache-2.0
// Times OamdRenderPlan::execute on a simulated audio callback. A worker thread
// decodes the JOC stream and prepares each period ahead of the
// callback; the callback waits for each period's start on the clock, executes
// its plans into preallocated planes and hands the period back. It prints
// one JSON line. The timing never fails the run; an allocation in a callback,
// an execute error or a prepare error does.
#include <ooa/oamd_renderer.hpp>
#include "fixtures/oamd_render_period.hpp"

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

#include <cstring>
#include <iostream>
#include <thread>

#include "fixtures/playout_measure.hpp"

namespace {
using namespace ooa;

OamdFrame decode(std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    OamdDecoder decoder;
    auto result = decoder.decode({bytes, 0, bytes.size() * 8});
    if (result.error != OamdError::none) throw std::runtime_error("OAMD decoding failed");
    return std::move(result.frame);
}

// The sixteen-slot 9.1.6 bed of Table 6, configuration 7, with two gain ramps
// per 1536-sample packet. The first target and ramp endpoints are constant.
OamdFrame packet(unsigned index) {
    auto native = decode("1e197fc436000221084210842108421084200100");
    for (auto& element : native.elements) {
        auto* objects = std::get_if<OamdObjects>(&element.data);
        if (!objects) continue;
        const auto model = objects->updates.front();
        objects->updates.clear();
        for (unsigned half : {0u, 1u}) {
            auto u = model;
            u.start_sample = half * 768;
            u.ramp_samples = 767;
            for (std::size_t slot = 0; slot < u.objects.size(); ++slot) {
                u.objects[slot].active = true;
                u.objects[slot].gain_db.value = -static_cast<double>((index * 2 + half + slot) % 7);
            }
            objects->updates.push_back(std::move(u));
        }
        return native;
    }
    throw std::runtime_error("no object element");
}

struct Options {
    unsigned period{256}, seconds{10}, queue{4};
    std::string layout{"9.1.6"};
};

std::optional<OamdLayout> preset(const std::string& name) {
    if (name == "2.0") return OamdLayout::stereo;
    if (name == "5.1") return OamdLayout::surround_5_1;
    if (name == "7.1.4") return OamdLayout::surround_7_1_4;
    if (name == "7.1.6") return OamdLayout::surround_7_1_6;
    if (name == "9.1.4") return OamdLayout::surround_9_1_4;
    if (name == "9.1.6") return OamdLayout::surround_9_1_6;
    return {};
}

std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (i + 1 == argc) return {};
        const std::string value = argv[++i];
        try {
            if (arg == "--period") o.period = number(value, 8192);
            else if (arg == "--seconds") o.seconds = number(value, 3600);
            else if (arg == "--queue") o.queue = number(value, 64);
            else if (arg == "--layout") o.layout = value;
            else return {};
        } catch (const std::exception&) {
            return {};
        }
    }
    if (o.queue < 2 || (o.layout != "polar-64" && !preset(o.layout))) return {};
    return o;
}

std::string priority() {
#if defined(_WIN32)
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) ? "time_critical"
                                                                                  : "normal (time_critical refused)";
#else
    sched_param param{};
    param.sched_priority = sched_get_priority_min(SCHED_FIFO) + 10;
    if (const int error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param))
        return "normal (SCHED_FIFO refused: " + std::string(std::strerror(error)) + ")";
    return "SCHED_FIFO";
#endif
}

const char* os() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "other";
#endif
}

std::string compiler() {
#if defined(__clang__)
    return "clang " __clang_version__;
#elif defined(_MSC_VER)
    return "msvc " + std::to_string(_MSC_VER);
#elif defined(__GNUC__)
    return "gcc " __VERSION__;
#else
    return "unknown";
#endif
}

int run(const Options& o) {
    constexpr std::uint32_t rate = 48000;
    OamdRenderConfig config{.sample_rate = rate, .epoch = 7, .cold_start = OamdColdStart::first_target};
    if (const auto layout = preset(o.layout)) {
        config.target = make_oamd_layout(*layout);
    } else {
        // Three horizontal rings plus the bed's dedicated LFE output.
        config.profile = OamdRenderProfile::ooa_polar_v1;
        for (unsigned i = 0; i < 63; ++i) {
            const PolarPosition position{360. * (i % 21) / 21 - 180, 45. * (i / 21) - 45, 1};
            config.target.push_back({SpeakerRole::custom, position, i + 1});
        }
        config.target.push_back({SpeakerRole::lfe});
    }
    const auto outputs = config.target.size();
    auto setup = OamdRenderer::create(std::move(config));
    if (!setup.renderer) throw std::runtime_error("renderer creation failed");
    auto& renderer = *setup.renderer;
    const std::size_t callbacks = std::size_t{o.seconds} * rate / o.period;

    std::vector<std::vector<float>> planes(outputs, std::vector<float>(o.period));
    std::vector<float*> pointers;
    for (auto& p : planes) pointers.push_back(p.data());
    std::vector<ooa::test::PreparedPeriod> slots(o.queue);
    Ring ready(o.queue), spare(o.queue);
    for (std::size_t i = 0; i < slots.size(); ++i) spare.push(i);
    std::vector<double> execute_us(callbacks), late_us(callbacks);
    std::vector<double> prepare_us;
    prepare_us.reserve(callbacks);
    std::atomic<bool> failed{};
    std::string failure;

    std::jthread worker([&](std::stop_token stop) {
        try {
            ooa::test::PeriodSource source;
            std::size_t prepared{};
            while (prepared < callbacks && !stop.stop_requested()) {
                std::size_t slot;
                if (!spare.pop(slot)) {
                    std::this_thread::yield();
                    continue;
                }
                auto& s = slots[slot];
                source.read(s, o.period, pointers, packet);
                const auto begin = Clock::now();
                const auto error = s.prepare(renderer);
                prepare_us.push_back(Micros(Clock::now() - begin).count());
                if (error != OamdRenderError::none)
                    throw std::runtime_error("prepare failed: " + std::to_string(static_cast<int>(error)));
                while (!ready.push(slot)) std::this_thread::yield();
                ++prepared;
            }
        } catch (const std::exception& e) {
            failure = e.what();
            failed = true;
        }
    });

    // Fill the queue before the clock starts, as a host primes its buffers.
    const auto primed = std::min<std::size_t>(o.queue, callbacks);
    while (!failed && ready.size() < primed)
        std::this_thread::yield();

    std::size_t misses{}, underruns{}, executed{}, callback_allocations{};
    OamdRenderError error{};
    std::string granted;
    std::thread audio([&] {
        granted = priority();
        const auto origin = Clock::now() + std::chrono::milliseconds(20);
        for (std::size_t k = 0; k < callbacks && !failed; ++k) {
            const auto due = origin + offset(k, o.period, rate);
            // Sleeping overshoots by scheduler ticks or timer slack; wait actively.
            while (Clock::now() < due) std::this_thread::yield();
            const auto woke = Clock::now();
            allocations = 0;
            counting = true;
            std::size_t slot;
            if (ready.pop(slot)) {
                const auto begin = Clock::now();
                const auto e = slots[slot].execute();
                execute_us[executed++] = Micros(Clock::now() - begin).count();
                if (e != OamdRenderError::none && error == OamdRenderError::none) error = e;
                spare.push(slot);
            } else {
                ++underruns;
            }
            counting = false;
            callback_allocations += allocations;
            const auto end = Clock::now();
            late_us[k] = Micros(woke - due).count();
            if (end > origin + offset(k + 1, o.period, rate)) ++misses;
        }
    });
    audio.join();
    worker.request_stop();
    worker.join();
    if (failed) throw std::runtime_error(failure);
    execute_us.resize(executed);

    const double budget = static_cast<double>(o.period) * 1e6 / rate;
    std::printf("{\"os\":\"%s\",\"compiler\":\"%s\",\"build\":\"%s\",\"layout\":\"%s\",\"inputs\":16,"
                "\"outputs\":%zu,\"period\":%u,\"rate\":%u,\"callbacks\":%zu,\"budget_us\":%.2f,"
                "\"execute_us\":%s,\"wake_late_us\":%s,\"prepare_us\":%s,\"deadline_misses\":%zu,"
                "\"underruns\":%zu,\"allocations_in_callback\":%zu,\"priority\":\"%s\"}\n",
                os(), compiler().c_str(),
#ifdef NDEBUG
                "release",
#else
                "debug",
#endif
                o.layout.c_str(), outputs, o.period, rate, callbacks, budget, summary(execute_us).c_str(),
                summary(late_us).c_str(), summary(prepare_us).c_str(), misses, underruns, callback_allocations,
                granted.c_str());
    if (callback_allocations || error != OamdRenderError::none) {
        std::fprintf(stderr, "callback allocations %zu, execute error %d\n", callback_allocations,
                     static_cast<int>(error));
        return 1;
    }
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    const auto options = parse(argc, argv);
    if (!options) {
        std::fprintf(stderr, "usage: %s [--period samples] [--seconds n] [--queue periods] "
                             "[--layout 2.0|5.1|7.1.4|7.1.6|9.1.4|9.1.6|polar-64]\n", argv[0]);
        return 2;
    }
    try {
        return run(*options);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
