// SPDX-License-Identifier: Apache-2.0
// Include once in each measurement executable. Replaces ordinary C++ allocation
// operators for the process, counting only on the thread inside the callback.
#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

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
using Clock = std::chrono::steady_clock;
using Micros = std::chrono::duration<double, std::micro>;

unsigned number(std::string_view s, unsigned limit) {
    unsigned n;
    const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (err != std::errc{} || end != s.data() + s.size() || !n || n > limit)
        throw std::runtime_error("Invalid count: " + std::string(s));
    return n;
}

Clock::duration offset(std::size_t tick, unsigned period, unsigned rate) {
    // Derive each boundary from the sample clock to avoid cumulative rounding.
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(double(tick) * period / rate));
}

// Single producer, single consumer ring of period slot indices.
struct Ring {
    std::vector<std::size_t> items;
    std::atomic<std::size_t> head{}, tail{};
    explicit Ring(std::size_t capacity) : items(capacity + 1) {}
    std::size_t size() const {
        return (tail.load(std::memory_order_acquire) + items.size() - head.load(std::memory_order_relaxed)) % items.size();
    }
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
} // namespace
