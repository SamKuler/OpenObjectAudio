// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_extent.hpp"

#include <cstdint>
#include <memory>
#include <span>

#ifdef OOA_PSR_MOTION_GRID
#include <bit>
#include <cmath>
#include <vector>
#endif

#ifdef OOA_PSR_DISPATCH
#include <atomic>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#else
#include "psr_workers.hpp"
#endif
#endif

namespace ooa::detail::psr {

// Direction power depends only on the projected position and geometry.
// Exclusion, per-object gain and smoothing follow in the caller's order.
class Motion {
    struct Key {
        double azimuth, elevation, width, height, radius, radius_aux;
        bool arc;
        bool operator==(const Key&) const = default;

        // For full cap rings the polar grid turns in opposite directions
        // across the equator. Keep each vector group on one side.
        bool crosses(const Key& other) const noexcept {
            return arc && height >= ring_degrees && (elevation < 0) != (other.elevation < 0);
        }

        bool nearby(const Key& other) const noexcept {
            if (crosses(other)) return false;
            auto turn = std::abs(other.azimuth - azimuth);
            if (turn > 180.) turn = std::abs(std::remainder(turn, 360.));
            return turn + std::abs(elevation - other.elevation) <= cell_degrees / 8.;
        }

        bool wide() const noexcept {
            const double rows = arc ? height * bearings.size() / ring_degrees : height / cell_degrees;
            return width * rows >= 512 * cell_degrees;
        }
    };

    static Key project_key(double a, double e, bool arc, const PointSpread& spread,
                           const PointRadius& radial) noexcept {
        // At full aperture the grid is independent of that axis. At the
        // listener, or for a full sphere, it is independent of both.
        const bool uniform = radial.radius == 0 && radial.radius_aux == 0;
        const bool sphere = arc && spread.second == 360;

        return Key{uniform || sphere || spread.first == 360 ? 0 : a,
                   uniform || spread.second == 360 ? 0 : e,
                   uniform || sphere ? 0 : spread.first, uniform ? 0 : spread.second,
                   radial.radius, radial.radius_aux, arc};
    }

    struct Entry {
        Key key;
        PsrExtentPower power;
    };

    struct Cache {
        ExtentScratch scratch;
        std::array<Entry, 8> entries{};
        unsigned used{}, next{};

        const PsrExtentPower* find(const Key& key) const noexcept {
            for (const auto& entry : std::span(entries).first(used))
                if (entry.key == key) return &entry.power;
            return nullptr;
        }

        const PsrExtentPower& remember(const Key& key, const PsrExtentPower& power) noexcept {
            auto& slot = entries[next];
            slot = {key, power};
            next = (next + 1) % entries.size();
            if (used < entries.size()) ++used;
            return slot.power;
        }

        const PsrExtentPower& compute(std::optional<PsrLayout> layout, const Key& key,
                                      [[maybe_unused]] const auto& lookahead) noexcept {
            const PointSpread spread{0, 0, key.width, key.height};
            const PointRadius radial{0, 0, key.radius, key.radius_aux};
#ifdef OOA_PSR_PAIRED
            if (key.height > 0 && key.height < 360 && std::abs(key.elevation) < 90) {
                // Take consecutive neighbours on a continuous path, or
                // skip a single interleaved sample to form a pair.
                const auto eligible = [&](const Key& other) {
                    if (std::abs(other.elevation) == 90 || other == key) return false;
                    return key.nearby(other) && !find(other);
                };
                const auto solve = [&]<class T>(T, const auto&... neighbours) -> const PsrExtentPower& {
                    T az{key.azimuth, neighbours.azimuth...};
                    T el{key.elevation, neighbours.elevation...};
                    // At a three-centre tail duplicate the first ray in the
                    // unused lane. Only real neighbours enter the cache.
                    if constexpr (1 + sizeof...(neighbours) < lanes<T>) {
                        az[3] = az[0];
                        el[3] = el[0];
                    }
                    const auto group = psr_extent_lanes(layout, az, el, key.arc, spread, radial, scratch);
                    unsigned i = 1;
                    (remember(neighbours, group[i++]), ...);
                    return remember(key, group[0]);
                };
                for (unsigned i = 1; i <= 2; ++i) {
                    const auto other = lookahead(i);
                    if (!other) break;
                    if (!eligible(*other)) continue;
#ifdef OOA_PSR_QUAD
                    if (i == 1) {
                        const auto third = lookahead(2);
                        if (third && eligible(*third) && *third != *other) {
                            const auto fourth = lookahead(3);
                            if (!fourth || key.crosses(*fourth)) return solve(Quad{}, *other, *third);
                            if (eligible(*fourth) && *fourth != *third && *fourth != *other)
                                return solve(Quad{}, *other, *third, *fourth);
                        }
                    }
#endif
                    return solve(Pair{}, *other);
                }
            }
#endif
            return remember(key, psr_extent_power(layout, key.azimuth, key.elevation, key.arc,
                                                  spread, radial, &scratch));
        }
    };

    const std::optional<PsrLayout> layout;
    Cache recent;
#ifdef OOA_PSR_DISPATCH
public:
    // A window holds a time slice of one or more paths side by side.
    // Match exact keys even after a seek, retry or a change of object order.
    struct Window {
        static constexpr unsigned capacity = 256;
        Entry* entries;
        std::int64_t begin{};
        unsigned frames{}, count{};

        // Direct access is limited to the current, fully prefetched tracks.
        const PsrExtentPower& at(unsigned track, std::int64_t sample) const noexcept {
            return entries[track * frames + (sample - begin)].power;
        }

        const PsrExtentPower* find(const Key& key, std::int64_t sample) const noexcept {
            const auto index = static_cast<std::uint64_t>(sample) - static_cast<std::uint64_t>(begin);
            if (index >= frames) return nullptr;
            for (auto i = index; i < count; i += frames)
                if (entries[i].key == key) return &entries[i].power;
            return nullptr;
        }
    };

private:
    struct Batch {
        // Amortize one worker hand-off over at least four sample pairs.
        static constexpr unsigned slice_size = 8;
        static constexpr unsigned capacity = 2 * Window::capacity;
        std::array<Entry, capacity> entries{};
        std::array<Window, 2> paths{{{entries.data()}, {entries.data() + Window::capacity}}};
        unsigned next{};
        static constexpr std::size_t single_path_workers = 6;
#if defined(__APPLE__) && defined(OOA_PSR_QUAD) && !defined(OOA_PSR_MOTION_GRID)
        static constexpr std::size_t multi_path_workers = 8;
        // Allow three slices per track when most centres need separate solves.
        static constexpr std::size_t max_workers = 12;
#else
        static constexpr std::size_t multi_path_workers = single_path_workers;
        static constexpr std::size_t max_workers = multi_path_workers;
#endif
        std::array<Cache, max_workers> workers;
#ifndef __APPLE__
        // At most one helper per remaining cache, and none beyond the
        // reported hardware threads. Each sample's power depends only on
        // its key, so the number of slices does not change the output.
        Workers pool{std::min(unsigned(max_workers) - 1,
                              std::max(1u, std::thread::hardware_concurrency()) - 1)};
#endif

        std::size_t lanes() const noexcept {
#ifdef __APPLE__
            return workers.size();
#else
            return pool.parallelism();
#endif
        }

        // Run slices 0..count-1 synchronously, at most one per cache.
        template<class Run>
        void spread(std::size_t count, Run& run) noexcept {
#ifdef __APPLE__
            dispatch_apply_f(count, DISPATCH_APPLY_AUTO, &run, [](void* context, std::size_t i) {
                (*static_cast<Run*>(context))(i);
            });
#else
            pool.apply(count, run);
#endif
        }

#ifdef OOA_PSR_QUAD
        // For interleaved motion, partition two adjacent quads by direction
        // when both clusters fit. Entries stay at their original sample.
        static void regroup(std::span<Entry*, 8> pair) noexcept {
            std::array<Entry*, 8> grouped;
            grouped[0] = pair.front();
            unsigned a = 1, b = 4;
            for (auto* entry : pair.subspan<1>()) {
                if (pair.front()->key.nearby(entry->key)) {
                    if (a == 4) return;
                    grouped[a++] = entry;
                    if (a == 4 && b == 4) return;
                } else {
                    if (b == 8 || (b > 4 && !grouped[4]->key.nearby(entry->key))) return;
                    grouped[b++] = entry;
                }
            }
            std::copy(grouped.begin(), grouped.end(), pair.begin());
        }
#endif

        void integrate(std::optional<PsrLayout> layout, std::int64_t begin, unsigned frames, unsigned tracks) noexcept {
            auto& path = paths[next];
            path.begin = begin;
            path.frames = frames;
            path.count = tracks * frames;
            // Consecutive equal keys share one solve. Keep each path's first
            // sample of every run so the output can still be read by time.
            constexpr unsigned group_size = 4; // One quad or two pairs.
            std::array<Entry*, capacity> order;
            unsigned active = 0;
            for (unsigned base = 0; base < path.count; base += frames) {
                auto* entries = path.entries + base;
                for (unsigned j = 0; j < frames; ++j)
                    if (!j || entries[j].key != entries[j - 1].key) order[active++] = entries + j;
            }

            // Short stepped paths can revisit the same direction on several
            // tracks. Resolve hits while all caches are idle. Limit the scan
            // to one slice per worker and skip it for continuous motion.
            constexpr auto scan_limit = multi_path_workers * slice_size;
            struct Copy { Entry* to; const Entry* from; };
            std::array<Copy, scan_limit> copies;
            unsigned repeated = 0, pending = active;
            if (active < path.count && active <= scan_limit) {
                pending = 0;
                for (auto* head : std::span(order).first(active)) {
                    const auto queued = std::span(order).first(pending);
                    const auto match = std::ranges::find(queued, head->key, &Entry::key);
                    if (match != queued.end()) {
                        copies[repeated++] = {head, *match};
                        continue;
                    }
                    const PsrExtentPower* hit = nullptr;
                    for (const auto& cache : workers)
                        if ((hit = cache.find(head->key))) break;
                    if (hit) head->power = *hit;
                    else order[pending++] = head;
                }
            }

            // Compaction preserves sample order. Keep partial quads within
            // their own path, including when an entire track was cached.
            std::array<std::uint16_t, capacity + 1> cuts;
            unsigned groups = 0;
            for (unsigned first = 0, base = 0; base < path.count; base += frames) {
                auto end = first;
                while (end < pending && order[end] < path.entries + base + frames) ++end;
#ifdef OOA_PSR_QUAD
                auto track = std::span(order).subspan(first, end - first);
                for (; track.size() >= 8; track = track.subspan(8)) regroup(track.first<8>());
#endif
                for (auto j = first; j < end;) {
                    cuts[groups++] = j;
                    // compute() can pair a centre only with one of the next
                    // two. Release isolated work for another slice to claim.
                    if constexpr (max_workers > multi_path_workers) {
                        const auto& key = order[j]->key;
                        if (tracks > 1 && j + 2 < end && !key.nearby(order[j + 1]->key) &&
                            !key.nearby(order[j + 2]->key)) {
                            ++j;
                            continue;
                        }
                    }
                    j += group_size;
                }
                first = end;
            }
            cuts[groups] = pending;
            // Grow only when the average group is shorter than one pair.
            const auto limit = tracks == 1 ? single_path_workers :
                               groups * 2 > pending ? max_workers : multi_path_workers;
            const auto work = std::min(groups, active / slice_size);
            const auto slices = std::min({limit, lanes(), std::size_t(std::max(1u, work))});
            const auto boundary = [&](std::size_t i) { return groups * i / slices; };
            const auto solve = [&](Cache& cache, std::size_t group) {
                const auto end = cuts[group + 1];
                for (auto j = cuts[group]; j < end; ++j) {
                    auto& entry = *order[j];
                    const auto* hit = cache.find(entry.key);
                    entry.power = hit ? *hit : cache.compute(layout, entry.key, [&](unsigned distance) -> const Key* {
                        return j + distance < end ? &order[j + distance]->key : nullptr;
                    });
                }
            };
            std::array<std::atomic<unsigned>, max_workers> cursors{};
            auto run = [&](std::size_t worker) noexcept {
                auto& cache = workers[worker];

                // Start on the same slice across windows to reuse ray hints.
                // Early finishers can take unclaimed groups from slower slices.
                // The counters assign disjoint ranges. spread joins all writes.
                for (std::size_t n = 0; n < slices; ++n) {
                    const auto i = (worker + n) % slices;
                    const auto first = boundary(i), end = boundary(i + 1);
                    auto& cursor = cursors[i];
                    while (cursor.load(std::memory_order_relaxed) < end - first) {
                        const auto j = first + cursor.fetch_add(1, std::memory_order_relaxed);
                        if (j >= end) break;
                        solve(cache, j);
                    }
                }
            };
            if (slices > 1) spread(slices, run);
            else if (groups) run(0);
            for (auto [to, from] : std::span(copies).first(repeated)) to->power = from->power;
            // Fill held samples in time order only after all run heads are ready.
            if (active < path.count) {
                for (unsigned base = 0; base < path.count; base += frames) {
                    auto* entries = path.entries + base;
                    for (unsigned j = 1; j < frames; ++j)
                        if (entries[j].key == entries[j - 1].key) entries[j].power = entries[j - 1].power;
                }
            }
            next = (next + 1) % paths.size();
        }
    };
    std::unique_ptr<Batch> batch;

    unsigned collect(unsigned track, unsigned tracks, unsigned limit, const Key& key, const auto& ahead) {
        const auto second = ahead(1);
        // A held prefix on one track can precede motion on any of them.
        if (!second || (tracks == 1 && *second == key)) return 0;
        if (!batch) batch = std::make_unique<Batch>();
        // A long group occupies both halves of the store starting at
        // window zero. Invalidate both views before writing across that
        // boundary or switching back to separate windows, even on failure.
        if (!track && (tracks * limit > Window::capacity || batch->paths[0].count > Window::capacity)) {
            batch->next = 0;
            batch->paths[1].count = 0;
        }
        auto& path = batch->paths[batch->next];
        path.count = 0;
        auto* entries = path.entries + track * limit;
        entries[0].key = key;
        entries[1].key = *second;
        unsigned count = 2;
        while (count < limit) {
            const auto next = ahead(count);
            if (!next) break;
            entries[count++].key = *next;
        }
        return count;
    }

    const PsrExtentPower* sweep(const Key& key, std::int64_t sample, std::int64_t remaining, const auto& ahead) {
        if (batch)
            for (const auto& path : batch->paths)
                if (const auto* hit = path.find(key, sample)) return hit;
        if (remaining < 2 * Batch::slice_size) return nullptr;
        const auto count = collect(0, 1, Window::capacity, key, ahead);
        if (count < 2 * Batch::slice_size) return nullptr;
        auto& path = batch->paths[batch->next];
        batch->integrate(layout, sample, count, 1);
        return &path.entries[0].power;
    }
#endif

#ifdef OOA_PSR_MOTION_GRID
    // OOA-defined approximation, off by default. Integrate only at the
    // corners of a fixed azimuth/elevation grid and interpolate the power
    // bilinearly in between. Corners depend only on position and geometry,
    // so the output stays independent of block boundaries and seeks, but
    // it differs from per-sample integration. On a miss, collect the
    // corners of up to 256 samples ahead and integrate them together.
    static constexpr double grid = OOA_PSR_MOTION_GRID;
    static_assert(grid > 0 && grid <= cell_degrees, "OOA_PSR_MOTION_GRID must be in (0, 15] degrees");

    struct Corner {
        Key key;
        double weight;
    };
    struct Corners {
        std::array<Corner, 4> at;
        unsigned count{};
    };

    static Corners corners(double az, double el, bool fixed_az, bool fixed_el, const auto& key_for) noexcept {
        struct Axis {
            std::array<double, 2> at, weight;
            unsigned count;
        };
        const auto axis = [](double value, bool fixed, double limit) {
            if (fixed) return Axis{{value, value}, {1, 0}, 1};
            // Mirror cells about zero. Clip the outer cells at both poles
            // and at the rear seam even when the step does not divide 90°.
            const double magnitude = std::abs(value);
            const double low = magnitude - std::fmod(magnitude, grid);
            const double high = std::min(limit, low + grid);
            const double t = high > low ? (magnitude - low) / (high - low) : 0;
            return Axis{{std::copysign(low, value), std::copysign(high, value)}, {1 - t, t}, t > 0 ? 2u : 1u};
        };
        const auto a = axis(az, fixed_az, 180), e = axis(el, fixed_el, 90);
        Corners out;
        for (unsigned i = 0; i < e.count; ++i)
            for (unsigned j = 0; j < a.count; ++j)
                out.at[out.count++] = {key_for(a.at[j], e.at[i]), e.weight[i] * a.weight[j]};
        return out;
    }

    // Open addressing on the key bits. Cleared, not evicted, as described below.
    struct Table {
        static constexpr std::size_t capacity = 2048;
        struct Slot {
            Key key;
            PsrExtentPower power;
            bool used;
        };
        std::vector<Slot> slots = std::vector<Slot>(capacity);
        std::size_t used{};

        static std::size_t hash(const Key& key) noexcept {
            std::uint64_t h = key.arc;
            for (const double v : {key.azimuth, key.elevation, key.width, key.height, key.radius, key.radius_aux})
                h = (h ^ std::bit_cast<std::uint64_t>(v + 0.)) * 0x9e3779b97f4a7c15u;
            return static_cast<std::size_t>(h ^ (h >> 29));
        }
        Slot& probe(const Key& key) noexcept {
            for (auto i = hash(key);; ++i) {
                auto& slot = slots[i % capacity];
                if (!slot.used || slot.key == key) return slot;
            }
        }
        const PsrExtentPower* find(const Key& key) noexcept {
            auto& slot = probe(key);
            return slot.used ? &slot.power : nullptr;
        }
    };
    std::unique_ptr<Table> table;
    std::vector<Table::Slot*> missing;
    PsrExtentPower mixed;

    const PsrExtentPower& interpolate(const Corners& now, std::int64_t sample, std::int64_t end,
                                      const auto& corners_at) {
        if (!table) table = std::make_unique<Table>();
        const auto known = [&](const Corners& c) {
            for (unsigned i = 0; i < c.count; ++i)
                if (!table->find(c.at[i].key)) return false;
            return true;
        };
        if (!known(now)) {
#ifdef OOA_PSR_DISPATCH
            // Allocate before reserving slots, so a failure leaves no empty entries.
            if (!batch) batch = std::make_unique<Batch>();
#endif
            missing.reserve(Table::capacity / 4 + 4);
            // One look-ahead adds fewer than a quarter of the slots plus one
            // sample's corners. Clearing above a quarter keeps the load at
            // most one half, so every probe terminates quickly.
            if (table->used + 4 > Table::capacity / 4) {
                for (auto& slot : table->slots) slot.used = false;
                table->used = 0;
            }
            missing.clear();
            const auto add = [&](const Corners& c) {
                for (unsigned i = 0; i < c.count; ++i) {
                    auto& slot = table->probe(c.at[i].key);
                    if (slot.used) continue;
                    slot = {c.at[i].key, {}, true};
                    ++table->used;
                    missing.push_back(&slot);
                }
            };
            add(now);
            for (std::int64_t d = 1; d < 256 && d < end - sample && missing.size() < Table::capacity / 4; ++d) {
                const auto next = corners_at(sample + d);
                if (!next) break; // Report an invalid direction only when it is due.
                add(*next);
            }
            const auto solve = [&](Cache& cache, Table::Slot& slot) {
                const auto& key = slot.key;
                slot.power = psr_extent_power(layout, key.azimuth, key.elevation, key.arc,
                                              PointSpread{0, 0, key.width, key.height},
                                              PointRadius{0, 0, key.radius, key.radius_aux}, &cache.scratch);
            };
#ifdef OOA_PSR_DISPATCH
            const std::size_t slices = std::min({batch->workers.size(), batch->lanes(), missing.size()});
            auto run = [&](std::size_t i) noexcept {
                for (auto j = missing.size() * i / slices; j < missing.size() * (i + 1) / slices; ++j)
                    solve(batch->workers[i], *missing[j]);
            };
            batch->spread(slices, run);
#else
            for (auto* slot : missing) solve(recent, *slot);
#endif
        }
        mixed = {};
        for (unsigned i = 0; i < now.count; ++i) {
            const auto& power = *table->find(now.at[i].key);
            mixed.scale_radius = power.scale_radius;
            for (unsigned k = 0; k < mixed.power.size(); ++k) mixed.power[k] += now.at[i].weight * power.power[k];
        }
        return mixed;
    }
#endif

public:
    explicit Motion(std::optional<PsrLayout> target) : layout(target) {}

#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
    // Split time evenly across windows. Keeping all distinct paths together
    // means later objects can reuse an earlier path even in a long frame.
    // The next prefetch or get may reuse this storage.
    const Window* prefetch(unsigned tracks, std::int64_t begin, unsigned remaining, bool arc, PointSpread spread,
                           PointRadius radial, const auto& angles_at) {
        if (remaining < 2 * Batch::slice_size || !project_key(0, 0, arc, spread, radial).wide()) return nullptr;
        const unsigned capacity = Batch::capacity / tracks;
        const auto windows = 1 + (remaining - 1) / capacity;
        const auto frames = 1 + (remaining - 1) / windows;
        for (unsigned t = 0; t < tracks; ++t) {
            const auto key_at = [&](unsigned offset) -> std::optional<Key> {
                const auto angles = angles_at(t, begin + offset);
                if (!angles) return {};
                return project_key(angles->first, angles->second, arc, spread, radial);
            };
            const auto first = key_at(0);
            if (!first || collect(t, tracks, frames, *first, key_at) != frames) return nullptr;
        }
        const auto& path = batch->paths[batch->next];
        batch->integrate(layout, begin, frames, tracks);
        return &path;
    }
#endif

    const PsrExtentPower& get(double az, double el, bool arc, PointSpread spread,
                              PointRadius radial, std::int64_t sample, std::int64_t end, const auto& angles_at) {
        const auto key_for = [&](double a, double e) { return project_key(a, e, arc, spread, radial); };
        const Key key = key_for(az, el);
        if (const auto* hit = recent.find(key)) return *hit;
        const auto ahead = [&](unsigned distance) -> std::optional<Key> {
            if (distance >= end - sample) return {};
            const auto angles = angles_at(sample + distance);
            if (!angles) return {}; // Report an invalid direction only when it is due.
            return key_for(angles->first, angles->second);
        };
#if defined(OOA_PSR_DISPATCH) || defined(OOA_PSR_MOTION_GRID)
        // Reserve batching and grid interpolation for wide spreads.
        // An uncontrolled point may be followed by a non-physical update.
        if (key.wide()) {
#ifdef OOA_PSR_MOTION_GRID
            const auto project = [&](double a, double e) {
                return corners(a, e, key.width == 360, key.height == 360, key_for);
            };
            return interpolate(project(az, el), sample, end, [&](std::int64_t at) -> std::optional<Corners> {
                const auto angles = angles_at(at);
                if (!angles) return {};
                return project(angles->first, angles->second);
            });
#else
            if (const auto* hit = sweep(key, sample, end - sample, ahead)) return *hit;
#endif
        }
#endif
        return recent.compute(layout, key, ahead);
    }
};

} // namespace ooa::detail::psr
