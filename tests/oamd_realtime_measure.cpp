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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <string>
#include <thread>

namespace {
thread_local bool counting{};
thread_local std::size_t allocations{};

void* allocate(std::size_t size) {
    if (counting) ++allocations;
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return allocate(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return ::operator new(size, tag); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
using namespace ooa;
using Clock = std::chrono::steady_clock;
using Micros = std::chrono::duration<double, std::micro>;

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
            if (arg == "--period") o.period = static_cast<unsigned>(std::stoul(value));
            else if (arg == "--seconds") o.seconds = static_cast<unsigned>(std::stoul(value));
            else if (arg == "--queue") o.queue = static_cast<unsigned>(std::stoul(value));
            else if (arg == "--layout") o.layout = value;
            else return {};
        } catch (const std::exception&) {
            return {};
        }
    }
    if (!o.period || o.period > 8192 || !o.seconds || o.seconds > 3600 || o.queue < 2 || o.queue > 64 ||
        (o.layout != "polar-64" && !preset(o.layout)))
        return {};
    return o;
}

// Single producer, single consumer ring of period slot indices.
struct Ring {
    std::vector<std::size_t> items;
    std::atomic<std::size_t> head{}, tail{};
    explicit Ring(std::size_t capacity) : items(capacity + 1) {}
    bool push(std::size_t v) {
        const auto t = tail.load(std::memory_order_relaxed), n = (t + 1) % items.size();
        if (n == head.load(std::memory_order_acquire)) return false;
        items[t] = v;
        tail.store(n, std::memory_order_release);
        return true;
    }
    bool pop(std::size_t& v) {
        const auto h = head.load(std::memory_order_relaxed);
        if (h == tail.load(std::memory_order_acquire)) return false;
        v = items[h];
        head.store((h + 1) % items.size(), std::memory_order_release);
        return true;
    }
};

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

double percentile(std::vector<double>& values, double p) {
    if (values.empty()) return 0;
    const auto index = static_cast<std::size_t>(p * static_cast<double>(values.size() - 1) + .5);
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(index), values.end());
    return values[index];
}

std::string summary(std::vector<double> values) {
    char text[160];
    const double max = values.empty() ? 0 : *std::ranges::max_element(values);
    std::snprintf(text, sizeof text, "{\"p50\":%.2f,\"p90\":%.2f,\"p99\":%.2f,\"p999\":%.2f,\"max\":%.2f}",
                  percentile(values, .5), percentile(values, .9), percentile(values, .99),
                  percentile(values, .999), max);
    return text;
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
    std::vector<double> prepare_us;
    prepare_us.reserve(callbacks);
    std::atomic<bool> stop{}, failed{};
    std::string failure;

    std::thread worker([&] {
        try {
            ooa::test::PeriodSource source;
            std::size_t prepared{};
            while (prepared < callbacks && !stop.load(std::memory_order_relaxed)) {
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
    while (!failed && (ready.tail.load() + ready.items.size() - ready.head.load()) % ready.items.size() < primed)
        std::this_thread::yield();

    std::vector<double> execute_us(callbacks), late_us(callbacks);
    std::size_t misses{}, underruns{}, executed{}, callback_allocations{};
    OamdRenderError error{};
    std::string granted;
    const auto period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(static_cast<double>(o.period) / rate));

    std::thread audio([&] {
        granted = priority();
        const auto origin = Clock::now() + std::chrono::milliseconds(20);
        for (std::size_t k = 0; k < callbacks && !failed; ++k) {
            const auto due = origin + period * static_cast<Clock::rep>(k);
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
            if (end > due + period) ++misses;
        }
    });
    audio.join();
    stop = true;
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
