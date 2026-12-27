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
} // namespace

#include "../../examples/playout_timing.hpp"
