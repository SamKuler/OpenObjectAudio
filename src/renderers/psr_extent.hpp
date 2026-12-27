// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"
#include "psr.hpp"

#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

namespace ooa::detail {
namespace psr {

// OOA quadrature for the angular metadata in TS 103 491 §7.8.11.28.
// TS 103 584 §5.2.1 specifies the point panner on the unit sphere.
inline constexpr unsigned cell_degrees = 15;
inline constexpr unsigned ring_degrees = 60;

template<class T>
inline T broadcast(double value) noexcept {
    if constexpr (std::is_same_v<T, double>) return value;
    else if constexpr (lanes<T> == 2) return T{value, value};
    else return T{value, value, value, value};
}

template<class T, class Visit>
inline void spread_axis(T centre_deg, double width, bool reflect_full, Visit sample) noexcept {
    const double half = .5 * width;
    if (half == 0) {
        sample(centre_deg, 1., false);
        return;
    }
    // Grow the interval outwards. Each new edge cell starts with zero
    // weight, leaving all completed 15° cells in place.
    const auto span = [&](T centre, double radius, double weight, bool reflect) {
        for (double start = 0; start < radius; start += cell_degrees) {
            const double length = std::min<double>(cell_degrees, radius - start);
            const double offset = start + .5 * length;
            const double share = weight * length / (2 * radius);
            if (!reflect) sample(centre - offset, share, false);
            sample(centre + offset, share, reflect);
        }
    };
    // Fade to a fixed grid over the last pair of cells of a full turn.
    const double full = std::max(0., (width - 330) / 30);
    if (full < 1) span(centre_deg, half, 1 - full, false);
    if (full > 0) span(T{}, 180, full, reflect_full);
}

inline const auto bearings = [] {
    std::array<std::array<double, 2>, 12> points{};
    for (unsigned j = 0; j < points.size(); ++j) {
        const double theta = (j + .5) * std::numbers::pi / 6;
        points[j] = {std::cos(theta), std::sin(theta)};
    }
    return points;
}();

template<class T>
struct Trig { T sine, cosine; };

// Keep scalar and grouped rays on the same libm path. Inlining into
// a vector loop can split a paired sincos into separately rounded calls.
#ifdef OOA_PSR_PAIRED
[[gnu::noinline]]
#endif
inline Trig<double> trig(double degrees) noexcept {
    const double a = degrees * std::numbers::pi / 180;
    return {std::sin(a), std::cos(a)};
}

#ifdef OOA_PSR_PAIRED
template<class T>
inline Trig<T> trig(T degrees) noexcept {
    Trig<T> out{};
    for (unsigned i = 0; i < lanes<T>; ++i) {
        const auto point = trig(degrees[i]);
        out.sine[i] = point.sine;
        out.cosine[i] = point.cosine;
    }
    return out;
}
#endif

#ifdef OOA_PSR_PAIRED
inline RayHint seed_ray(std::optional<PsrLayout> layout, Vector p) noexcept {
    if (!layout) return hull51.seed(Vector{p.x, p.y, std::abs(p.z)});
    if (*layout == PsrLayout::surround_5_1_4) {
        if (p.z > 0.) return upper54.seed(p);
        return {virtual5.sector_for(p.x, p.y), 0};
    }
    if (*layout == PsrLayout::surround_7_1_4 && p.z > 0.) return upper74.seed(p);
    return {virtual7.sector_for(p.x, p.y), 0};
}

template<class T>
inline RayHint seed_ray(std::optional<PsrLayout> layout, Ray<T> p) noexcept {
    return seed_ray(layout, Vector{p.x[0], p.y[0], p.z[0]});
}
#endif

#ifdef OOA_PSR_QUAD
// Below the equator a height layout uses a virtual ring. At z=0 the
// front and rear bits test its two outer spokes on either side. Only
// the seven-speaker ring has an additional lateral spoke.
template<const auto& hull, unsigned Ring>
inline constexpr auto cap_hints = [] {
    std::array<RayHint, 2 * hull.seeds.size()> hints{};
    std::ranges::copy(hull.seeds, hints.begin());
    for (unsigned i = 0; i < hull.seeds.size(); ++i) {
        const auto test = [i](int bit) { return (i & (1u << bit)) != 0; };
        constexpr auto& g = hull.regions;
        unsigned arc = Ring / 2 + test(g.front_bit) + !test(g.back_bit);
        if constexpr (Ring == equator7.size()) arc += !test(g.side_bit);
        if (!test(g.left_bit) && arc != Ring - 1) arc = Ring - 2 - arc;
        hints[hull.seeds.size() + i] = {static_cast<std::uint8_t>(arc), 0};
    }
    return hints;
}();

// Only the initial guesses use single precision. The strict face and arc
// tests, ordered fallback and integration consume the original double rays.
template<const auto& hull, unsigned Ring = 0>
OOA_PSR_INLINE inline void seed_column(const auto* slots, unsigned count, RayHint* hints) noexcept {
    using Batch = float __attribute__((ext_vector_type(4)));
    // Folded 5.1 reflects both hemispheres onto a single hull.
    constexpr auto& table = []() -> const auto& {
        if constexpr (Ring == 0) return hull.seeds;
        else return cap_hints<hull, Ring>;
    }();
    for (unsigned i = 0; i < count; i += 4) {
        // Narrow adjacent x/y pairs together before separating their axes.
        const auto horizontal = [&](unsigned j) {
            const auto& a = slots[i + j].ray;
            const auto& b = slots[i + j + 1].ray;
            return __builtin_convertvector(Quad{a.x, a.y, b.x, b.y}, Batch);
        };
        const auto first = horizontal(0), last = horizontal(2);
        Ray<Batch> p;
        p.x = __builtin_shufflevector(first, last, 0, 2, 4, 6);
        p.y = __builtin_shufflevector(first, last, 1, 3, 5, 7);
        for (unsigned j = 0; j < 4; ++j) p.z[j] = static_cast<float>(slots[i + j].ray.z);
        const Ray<Batch> projected{p.x, p.y, Ring == 0 ? (p.z < 0 ? -p.z : p.z) : positive(p.z)};
#ifdef __ARM_NEON
        // Each comparison fills one lane. SLI keeps the low bits of the
        // first input and shifts the next group of signs in above them.
        const auto key = hull.regions.template project<Batch>(projected, vabsq_f32(p.y), [&](auto... signs) {
            const auto bits = std::array{signs...};
            const auto pair = [&](unsigned i) { return vsliq_n_s32(bits[i], bits[i + 1], 1); };
            const auto low = vsliq_n_s32(vsliq_n_s32(pair(0), pair(2), 2), pair(4), 4);
            const auto high = vsliq_n_s32(pair(6), vsliq_n_s32(bits[8], p.z <= 0, 1), 2);
            return vsliq_n_s32(low, high, 6) & static_cast<int>(table.size() - 1);
        });
#else
        constexpr int lower = Ring == 0 ? 0 : hull.seeds.size();
        const auto key = hull.regions.key(projected) | ((p.z <= 0) & lower);
#endif
        for (unsigned j = 0; j < 4; ++j) hints[i + j] = table[key[j]];
    }
}

[[gnu::noinline]] inline void seed_column74(const auto* slots, unsigned count, RayHint* hints) noexcept {
    seed_column<upper74, equator7.size()>(slots, count, hints);
}
#endif

// Crossing the equator only reverses the polar orientation.
struct GridStart {
    RayHint* hints{};
    bool seed_base{}, seed_polar{}, missing_base{}, missing_polar{};
#ifdef OOA_PSR_QUAD
    RayHint* south{};
    unsigned fixed_shift{};
#endif
};

// Each longitude and both polar orientations share the same local
// cap coordinates. Rotate these offsets into each tangent frame.
template<class T, bool Columns = true>
struct CapGrid {
    // Elevation stays fixed while the grid sweeps all longitudes.
    Trig<T> latitude;
    T turn_sign;
    bool pole{};
    struct Ring {
        double z, share;
        // Both orientations and all longitudes share these offsets. Keep each
        // coordinate contiguous for the two-bearing transform.
        struct Planar { std::array<double, bearings.size()> x, y; };
        using Interleaved = std::array<std::array<double, 2>, bearings.size()>;
        std::conditional_t<Columns, Planar, Interleaved> offsets;

        std::array<double, 2> offset(unsigned i) const noexcept {
            if constexpr (Columns) return {offsets.x[i], offsets.y[i]};
            else return offsets[i];
        }
    };
    std::array<Ring, 360 / ring_degrees> rings;
    unsigned count{};

    CapGrid(T elevation, double aperture) noexcept
        : latitude(trig(elevation)), turn_sign(elevation < T{} ? broadcast<T>(1.) : broadcast<T>(-1.)) {
        if constexpr (std::is_same_v<T, double>) pole = std::abs(elevation) == 90.;
        const double sine = std::sin(aperture * std::numbers::pi / 720);
        const double depth = 2 * sine * sine;
        // A partial final ring uses its own equal-area midpoint.
        for (double start = 0; start < aperture; start += ring_degrees) {
            auto& ring = rings[count++];
            const double length = std::min<double>(ring_degrees, aperture - start);
            ring.share = length / aperture;
            const double drop = depth * ((start + .5 * length) / aperture);
            ring.z = 1 - drop;
            // Preserve the transverse radius even when z rounds to unity.
            const double radius = std::sqrt(drop * (2 - drop));
            for (unsigned i = 0; i < bearings.size(); ++i) {
                if constexpr (Columns) {
                    ring.offsets.x[i] = radius * bearings[i][0];
                    ring.offsets.y[i] = radius * bearings[i][1];
                } else {
                    ring.offsets[i] = {radius * bearings[i][0], radius * bearings[i][1]};
                }
            }
        }
    }

    // The local grid turns with longitude at the poles. The second
    // grid rotates by -sign(el)*az towards a fixed orientation there.
    struct Basis {
        Ray<T> p, east, north, rotated, tangent;
    };

    Basis basis(T az) const noexcept {
        const auto [s, c] = trig(az);
        const auto [z, radius] = latitude;
        const Ray<T> p{radius * c, radius * s, z};
        const Ray<T> east{-s, c, T{}};
        const auto north = cross(p, east);
        const T turn = turn_sign * s;
        const Ray<T> rotated{c * east.x + turn * north.x, c * east.y + turn * north.y, turn * north.z};
        return {p, east, north, rotated, cross(p, rotated)};
    }

    static T coordinate(auto x, auto y, double z, T axis, T tangent, T normal) noexcept {
#ifdef FP_FAST_FMA
        if constexpr (std::is_same_v<T, double>)
            return std::fma(y, normal, std::fma(z, axis, x * tangent));
#ifdef OOA_PSR_PAIRED
        else
            return __builtin_elementwise_fma(T(y), normal, __builtin_elementwise_fma(T(z), axis, x * tangent));
#endif
#else
        return z * axis + x * tangent + y * normal;
#endif
    }

#ifdef OOA_PSR_QUAD
    template<class Slot>
    OOA_PSR_INLINE static void stage(const Ring& ring, Vector p, Vector u, Vector v, Slot* out) noexcept {
        constexpr unsigned n = bearings.size();
        const auto z = ring.z;
        // Two adjacent rays fill three vectors in XYZ order.
        // The middle vector spans the bearing boundary.
        static_assert(n % 2 == 0 && sizeof(Slot) * 2 == sizeof(Pair) * 3);
        for (unsigned j = 0; j < n; j += 2) {
            Pair x, y;
            std::memcpy(&x, ring.offsets.x.data() + j, sizeof(x));
            std::memcpy(&y, ring.offsets.y.data() + j, sizeof(y));
            const auto xy = CapGrid<Pair>::coordinate(x[0], y[0], z, Pair{p.x, p.y}, Pair{u.x, u.y}, Pair{v.x, v.y});
            const auto zx = CapGrid<Pair>::coordinate(x, y, z, Pair{p.z, p.x}, Pair{u.z, u.x}, Pair{v.z, v.x});
            const auto yz = CapGrid<Pair>::coordinate(x[1], y[1], z, Pair{p.y, p.z}, Pair{u.y, u.z}, Pair{v.y, v.z});
            const std::array packed{xy, zx, yz};
            std::memcpy(out + j, packed.data(), sizeof(packed));
        }
    }
#endif

    template<class Layout = std::nullopt_t>
    RayHint* samples(T az, double weight, GridStart initial, auto visit,
                     [[maybe_unused]] Layout layout = std::nullopt) const noexcept {
        const auto [axis, east, north, rotated, tangent] = basis(az);
#ifdef OOA_PSR_QUAD
        // The folded panner consumes each rotated ray directly, avoiding
        // a second pass over the ring when its face hints are warm.
        constexpr bool pair_xy = std::is_same_v<T, double> && !std::is_same_v<Layout, std::nullopt_t>;
#endif
        // Align the closure for arm64's paired load of the captured x and y.
        // A load straddling a page repeats in the scalar bearing loop.
        alignas(16) const auto grid = [=, this, weight = weight, p = axis](
            Ray<T> u, Ray<T> v, T fraction, RayHint* cursor, [[maybe_unused]] bool restart) {
            if constexpr (std::is_same_v<T, double>) {
                if (fraction == 0) return cursor;
            }
#ifdef OOA_PSR_PAIRED
            constexpr bool adjacent = requires { visit.column([](auto) {}); };
            constexpr unsigned rows = adjacent ? 360 / ring_degrees : 1;
            constexpr unsigned n = bearings.size();
            // A scalar ray occupies 24 bytes. Align each staged ring entry
            // so the XY load cannot straddle a page on alternate bearings.
            constexpr std::size_t alignment = !adjacent && std::is_same_v<T, double> ? 16 : alignof(Ray<T>);
            struct alignas(alignment) Slot { Ray<T> ray; };
            alignas(16) std::array<Slot, n * rows> rays;
#endif
            constexpr bool local_weight = requires { visit.local(); };
            decltype(auto) emit = [&]() -> decltype(auto) {
                if constexpr (local_weight) return visit.local();
                else return (visit);
            }();
            for (unsigned i = 0; i < count; ++i) {
                const auto& ring = rings[i];
                const T share = weight * fraction * ring.share / bearings.size();
                const double z = ring.z;
                // Keep the first rounded product fixed across both paths.
                const auto make_ray = [&](std::array<double, 2> offset) {
                    const auto [x, y] = offset;
#ifdef OOA_PSR_QUAD
                    if constexpr (pair_xy) {
                        // One centre leaves both lanes free for the horizontal coordinates.
                        const auto xy = CapGrid<Pair>::coordinate(x, y, z, Pair{p.x, p.y}, Pair{u.x, u.y}, Pair{v.x, v.y});
                        return Vector{xy[0], xy[1], coordinate(x, y, z, p.z, u.z, v.z)};
                    }
#endif
                    return Ray<T>{coordinate(x, y, z, p.x, u.x, v.x),
                                  coordinate(x, y, z, p.y, u.y, v.y),
                                  coordinate(x, y, z, p.z, u.z, v.z)};
                };
#ifdef OOA_PSR_PAIRED
                if constexpr (adjacent) {
                    if (cursor) {
#ifdef OOA_PSR_QUAD
                        stage(ring, p, u, v, rays.data() + i * n);
#else
                        for (unsigned j = 0; j < n; ++j) rays[i * n + j] = Slot{make_ray(ring.offset(j))};
#endif
                        continue;
                    }
                } else if (!std::is_same_v<T, double> || restart) {
                    if constexpr (Columns) {
                        for (unsigned j = 0; j < n; ++j) rays[j] = Slot{make_ray(ring.offset(j))};
                    } else {
                        std::transform(ring.offsets.begin(), ring.offsets.end(), rays.begin(),
                                       [&](auto offset) { return Slot{make_ray(offset)}; });
                    }
                    // Seed a whole ring after a jump, then validate in bearing order.
                    if (restart) {
#ifdef OOA_PSR_QUAD
                        using Height5 = std::integral_constant<PsrLayout, PsrLayout::surround_5_1_4>;
                        if constexpr (std::is_same_v<T, double> && std::is_same_v<Layout, std::nullopt_t>)
                            seed_column<hull51>(rays.data(), n, cursor);
                        else if constexpr (std::is_same_v<T, double> && std::is_same_v<Layout, Height5>)
                            seed_column<upper54, equator5.size()>(rays.data(), n, cursor);
                        else
#endif
                            std::transform(rays.begin(), rays.end(), cursor,
                                           [layout](const Slot& slot) { return seed_ray(layout, slot.ray); });
                    }
                    // Keep the running weight in a register for this ring
                    // only, freeing it during the next candidate search.
                    if constexpr (local_weight) emit.sum.total = visit.sum.total;
                    for (const auto& slot : rays) OOA_PSR_INLINE_CALL emit(slot.ray, share, cursor++);
                    if constexpr (local_weight) visit.sum.total = emit.sum.total;
                    continue;
                }
#endif
                if constexpr (Columns) {
                    for (unsigned j = 0; j < bearings.size(); ++j)
                        OOA_PSR_INLINE_CALL emit(make_ray(ring.offset(j)), share, cursor ? cursor++ : nullptr);
                } else {
                    for (const auto offset : ring.offsets)
                        OOA_PSR_INLINE_CALL emit(make_ray(offset), share, cursor ? cursor++ : nullptr);
                }
            }
            if constexpr (local_weight) {
                if (!restart) visit.sum.total = emit.sum.total;
            }
#ifdef OOA_PSR_PAIRED
            if constexpr (adjacent) {
                if (cursor) {
                    if (restart) {
#ifdef OOA_PSR_QUAD
                        if (layout == PsrLayout::surround_7_1_4) {
                            static_assert(n % 4 == 0);
                            seed_column74(rays.data(), count * n, cursor);
                        } else
#endif
                            std::transform(rays.begin(), rays.begin() + count * n, cursor,
                                           [layout](const Slot& slot) { return seed_ray(layout, slot.ray); });
                    }
                    // Only the final ring can be partial. Compare the rounded
                    // per-ray weights to retain pairing across equal seams.
                    const Pair shares = broadcast<Pair>(weight * fraction) *
                                        Pair{rings.front().share, rings[count - 1].share} / double(n);
                    const auto* const last = rays.data() + count * n;
                    const auto* ring = rays.data();
                    const auto* end = last - (shares[0] == shares[1] ? 0 : n);
                    visit.column([&](auto step) {
                        auto share = shares[0];
                        for (;;) {
                            for (; ring != end; ++ring, ++cursor) {
                                // Upper hull rays go straight to the single-ray solver.
                                if (layout == PsrLayout::surround_7_1_4 && ring->ray.z > 0.) {
                                    OOA_PSR_INLINE_CALL step(ring->ray, share, cursor);
                                } else if (ring + 1 != end && step.try_pair(ring[0].ray, ring[1].ray, share, cursor)) {
                                    ++ring;
                                    ++cursor;
                                } else {
                                    OOA_PSR_INLINE_CALL step(ring->ray, share, cursor);
                                }
                            }
                            if (end == last) break;
                            end = last;
                            share = shares[1];
                        }
                    });
                }
            }
#endif
            return cursor;
        };
        // At the pole only one orientation contributes. This also
        // fixes the size of the full-sphere grid independently of libm.
        if constexpr (std::is_same_v<T, double>) {
            if (pole) return grid(rotated, tangent, 1., initial.hints, initial.seed_polar);
        }
        const T polar = axis.z * axis.z;
        auto* hint = grid(east, north, 1 - polar, initial.hints, initial.seed_base);
#ifdef OOA_PSR_PAIRED
        // At the equator the polar orientation carries zero weight.
        // For a crossing, retain all lanes and their shared hint order.
        if constexpr (!std::is_same_v<T, double>)
            if (greatest(polar) == 0.) return hint;
#endif
#ifdef OOA_PSR_QUAD
        if (initial.south) hint = initial.south;
#endif
        return grid(rotated, tangent, polar, hint, initial.seed_polar);
    }
};

#ifdef OOA_PSR_QUAD
// In ascending speaker order the diagonals join slots 0 and 3, and
// slots 1 and 2. Overlapping triangles share one corner per diagonal.
// Store four rows in speaker order and the two extra rows by diagonal.
struct alignas(128) FaceProjection {
    Ray<std::array<double, 4>> axes{};
    Ray<std::array<double, 2>> overlap{};
    std::array<double, 4> shared{};
    std::uint8_t start{};
    RayHint hint{};

    static constexpr unsigned diagonal(unsigned i) noexcept { return i == 1 || i == 2; }

    constexpr void set(const Triangle& first, const Triangle& second) {
        const auto a = first.expand(first.inverse), b = second.expand(second.inverse);
        start = static_cast<std::uint8_t>(pcm_plane(first.speakers[0]));
        for (unsigned i = 0; i < 4; ++i) {
            const auto& row = i == first.missing ? b[i] : a[i];
            axes.x[i] = row.x;
            axes.y[i] = row.y;
            axes.z[i] = row.z;
            if (i == first.missing || i == second.missing) continue;
            const auto slot = diagonal(i);
            overlap.x[slot] = b[i].x;
            overlap.y[slot] = b[i].y;
            overlap.z[slot] = b[i].z;
            shared[i] = 1.;
        }
    }

    OOA_PSR_INLINE bool solve(Vector p, Quad& gains) const noexcept {
        const auto a = dot(p, std::bit_cast<Ray<Quad>>(axes));
        const auto b = dot(p, std::bit_cast<Ray<Pair>>(overlap));
        const auto edge = minimum(Pair{a[0], a[1]}, Pair{a[2], a[3]});
        if (least(minimum(edge, b)) > interior) {
            gains = a + std::bit_cast<Quad>(shared) * Quad{b[0], b[1], b[1], b[0]};
            return true;
        }
        return false;
    }
};

template<const auto& hull>
inline constexpr auto projections = [] {
    constexpr auto n = hull.triangles.size();
    // There are four overlaps per quadrilateral. The sum of the two
    // indices maps both orders to the same slot. Where sums collide,
    // include the upper bits common to both indices.
    struct Table {
        std::array<FaceProjection, 16> faces{};
        unsigned rear{};
        bool fold{};

        constexpr unsigned slot(RayHint hint) const noexcept {
            const unsigned a = hint.first, b = hint.second;
            return (a + b + (fold ? (a & b) >> 2 : 0)) % faces.size();
        }
    } out;
    std::array<RayHint, 8> overlaps{};
    unsigned count{}, slots{};
    for (unsigned i = 0; i < n; ++i) {
        const auto& a = hull.triangles[i];
        if (a.sole_triangle) continue;
        // The rear and overhead faces share the same rear height pair.
        const auto& s = a.speakers;
        const auto initial = pcm_plane(s[0]), last = pcm_plane(s[2]);
        if (pcm_plane(s[1]) != initial + 1 || pcm_plane(s[3]) != last + 1 || (out.rear && out.rear != last))
            throw "unexpected PSR quadrilateral channel order";
        out.rear = last;
        for (unsigned j = i + 1; j < n; ++j) {
            const auto& b = hull.triangles[j];
            // A strict overlap requires both diagonals on the same face.
            if (a.speakers != b.speakers ||
                FaceProjection::diagonal(a.missing) == FaceProjection::diagonal(b.missing)) continue;
            const RayHint hint{static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(j)};
            overlaps[count++] = hint;
            slots |= 1u << ((i + j) % out.faces.size());
        }
    }
    out.fold = static_cast<unsigned>(std::popcount(slots)) != count;
    for (unsigned i = 0; i < count; ++i) {
        const auto hint = overlaps[i];
        auto& face = out.faces[out.slot(hint)];
        if (face.hint.second) throw "overlapping PSR projection slots";
        face.hint = hint;
        face.set(hull.triangles[hint.first], hull.triangles[hint.second]);
    }
    return out;
}();

// Two rows fit a native vector when a single ray hits a triangle.
// Store them in output order, reversing the descending inverse rows.
template<const auto& hull>
inline constexpr auto triangle_projections = [] {
    struct alignas(128) Projection {
        Ray<std::array<double, 2>> low;
        Vector high;
        std::array<std::uint8_t, 3> planes;
    };
    std::array<Projection, hull.triangles.size()> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        const auto& face = hull.triangles[i];
        if (!face.sole_triangle) continue;
        const auto [c, b, a] = face.inverse;
        table[i] = {{{a.x, b.x}, {a.y, b.y}, {a.z, b.z}}, c, face.pcm_planes};
    }
    return table;
}();
#endif

// Select the projection directly from the hint before loading any rows.
template<const auto& hull>
inline constexpr unsigned single_face_mask = [] {
    static_assert(hull.triangles.size() <= std::numeric_limits<unsigned>::digits);
    unsigned mask = 0;
    for (unsigned i = 0; i < hull.triangles.size(); ++i)
        if (hull.triangles[i].sole_triangle) mask |= 1u << i;
    return mask;
}();

template<class T, class Planes = std::array<T, 12>>
struct PowerSum {
    Planes power{};
    T total{};

    struct AllSpeakers {
        constexpr bool operator()(unsigned) const noexcept { return true; }
    };

    // Integrate squared amplitudes directly. Unit-power normalization
    // becomes a single scale factor per ray.
    template<class Active = AllSpeakers>
    OOA_PSR_INLINE void integrate(auto gains, T weight, auto plane, Active active = {}) noexcept {
        T norm{};
        for (auto& g : gains) {
            g *= g;
            norm += g;
        }
        const T scale = weight / norm;
        for (unsigned i = 0; i < gains.size(); ++i)
            if (active(i)) power[plane(i)] += scale * gains[i];
        total += weight;
    }

    // Preserve the ascending channel order of the dense normalization.
    template<bool Fold51, std::size_t N>
    OOA_PSR_INLINE void integrate_face(const auto& hull, unsigned index, const std::array<T, N>& values,
                                       T weight) noexcept {
        if constexpr (Fold51) {
            // Both virtual rear speakers can contribute to one surround
            // channel. Fold amplitudes before squaring or normalizing.
            std::array<T, N + 1> local{};
            std::copy(values.begin(), values.end(), local.begin());
            // Each face has fixed slots. Dispatch once to keep the fold in
            // registers and omit zero inputs outside the face.
            const auto add = [&, this](const auto& slots) {
                std::array<T, 9> gains;
                std::array<double, 9> selected;
                for (unsigned i = 0; i < gains.size(); ++i) {
                    gains[i] = local[slots[i]];
                    selected[i] = slots[i] != N;
                }
                // Fold coefficients are nonnegative. The support of each
                // constant face is the fold of its vertex indicators.
                const auto support = fold51(selected);
                this->integrate(fold51(gains), weight, pcm_plane,
                                [&](unsigned i) { return support[i] != 0; });
            };
            const auto per_face = [&]<std::size_t... I>(std::index_sequence<I...>) {
                OOA_PSR_INLINE_CALL ((hull51.triangles[I].sole_triangle == (N == 3) && index == I
                                          ? add(slots51[I]) : void()), ...);
            };
            OOA_PSR_INLINE_CALL per_face(std::make_index_sequence<hull51.triangles.size()>{});
        } else if constexpr (N == 3) {
            integrate(values, weight, [&](unsigned i) { return hull.triangles[index].pcm_planes[i]; });
        } else {
            integrate(values, weight, [&](unsigned i) { return pcm_plane(hull.triangles[index].speakers[i]); });
        }
    }

    template<const auto& hull, bool Fold51 = false, bool Retry = true>
    OOA_PSR_INLINE bool add_face(Ray<T> p, T weight, RayHint* hint) noexcept {
        if (!hint || hint->first >= hull.triangles.size()) [[unlikely]] return false;
        const auto& a = hull.triangles[hint->first];
        if ((single_face_mask<hull> >> hint->first) & 1u) {
#ifdef OOA_PSR_QUAD
            if constexpr (std::is_same_v<T, double> && !Fold51) {
                const auto& face = triangle_projections<hull>[hint->first];
                const auto low = dot(p, std::bit_cast<Ray<Pair>>(face.low));
                const double high = dot(face.high, p);
                if (least(low) > interior && high > interior) [[likely]] {
                    integrate(std::array{low[0], low[1], high}, weight, [&](unsigned i) { return face.planes[i]; });
                    return true;
                }
            } else
#endif
            {
                const auto g = a.solve(p);
                if (inside(g)) [[likely]] {
                    integrate_face<Fold51>(hull, hint->first, std::array{g[2], g[1], g[0]}, weight);
                    return true;
                }
            }
        } else {
#ifdef OOA_PSR_QUAD
            if constexpr (std::is_same_v<T, double>) {
                constexpr auto& table = projections<hull>;
                const auto& face = table.faces[table.slot(*hint)];
                Quad gains;
                if (face.solve(p, gains)) [[likely]] {
                    // A stale hint can select this slot. Both triangles
                    // passed the strict test, so keep their actual indices.
                    *hint = face.hint;
                    if constexpr (Fold51) {
                        // Both quads use the rear height pair. The other
                        // two vertices are the surrounds or front heights.
                        std::array<double, 9> local{};
                        local[7] = gains[2];
                        local[8] = gains[3];
                        if (face.start == pcm_plane(3)) {
                            local[3] = gains[0];
                            local[4] = gains[1];
                            integrate(fold51(local), weight, pcm_plane, [](unsigned i) { return i >= 3; });
                        } else {
                            local[5] = gains[0];
                            local[6] = gains[1];
                            integrate(fold51(local), weight, pcm_plane, [](unsigned i) { return i != 2; });
                        }
                    } else {
                        const auto start = face.start;
                        constexpr auto rear_index = table.rear;
                        // Preserve the dense solver's ascending summation order.
                        const auto squared = gains * gains;
                        const double scale = weight / (squared[0] + squared[1] + squared[2] + squared[3]);
                        power[start] += scale * squared[0];
                        power[start + 1] += scale * squared[1];
                        power[rear_index] += scale * squared[2];
                        power[rear_index + 1] += scale * squared[3];
                        total += weight;
                    }
                    return true;
                }
            } else
#endif
            if (hint->second < hull.triangles.size() && hint->first != hint->second) {
                const auto& b = hull.triangles[hint->second];
                const auto g = a.solve(p), f = b.solve(p);
                // Test both splits together. All six gains must be strictly
                // interior before combining the amplitudes in speaker order.
                if (inside(std::array{minimum(g[0], f[0]), minimum(g[1], f[1]), minimum(g[2], f[2])})) {
                    auto gains = a.expand(g);
                    const auto other = b.expand(f);
                    for (unsigned i = 0; i < gains.size(); ++i) gains[i] += other[i];
                    integrate_face<Fold51>(hull, hint->first, gains, weight);
                    return true;
                }
            }
        }
#ifdef OOA_PSR_PAIRED
        if constexpr (Retry && (!Fold51 || !std::is_same_v<T, double>)) {
            // Crossing the equator can leave a virtual arc in an upper
            // ray's hint. Recheck the current direction's bin against
            // every lane. Scalar 5.1 uses one hull on both sides.
            auto next = hull.seed(p);
            if (add_face<hull, Fold51, false>(p, weight, &next)) {
                *hint = next;
                return true;
            }
        }
#endif
        // A miss can leave one ray on the previous face.
        // Let the scalar retry validate that face for the first ray.
        if constexpr (std::is_same_v<T, double>)
            hint->first = static_cast<std::uint8_t>(hull.triangles.size());
        return false;
    }

    OOA_PSR_INLINE void add(std::optional<PsrLayout> layout, Vector p, double weight,
                            RayHint* hint = nullptr) noexcept requires std::is_same_v<T, double> {
        const auto accumulate = [&](auto gains) { integrate(gains, weight, pcm_plane); };
        if (sparse_triangles && layout && p.z > 0) {
            if (*layout == PsrLayout::surround_7_1_4 && add_face<upper74>(p, weight, hint)) return;
            if (*layout == PsrLayout::surround_5_1_4 && add_face<upper54>(p, weight, hint)) return;
        }
#ifdef OOA_PSR_PAIRED
        // Both hemispheres of 5.1 use the same faces. Fold their
        // amplitudes before normalization, as in the grouped solve.
        if (!layout && add_face<hull51, true>({p.x, p.y, std::abs(p.z)}, weight, hint)) return;
#endif
        if (layout) pan(*layout, p, accumulate, hint);
        else accumulate(psr_51_raw(p, hint));
    }
};

using Accumulator = PowerSum<double>;

#ifdef OOA_PSR_QUAD
// Share the speaker planes and carry only the running weight through
// the column. Both traversal orders start from the preceding total.
using ColumnPower = PowerSum<double, std::array<double, 12>&>;

template<class Layout, class Sum = Accumulator&>
struct SingleRays {
    Sum sum;
    Layout layout;

    auto local() const noexcept {
        return SingleRays<Layout, ColumnPower>{{sum.power, sum.total}, layout};
    }

    OOA_PSR_INLINE void operator()(Vector p, double w, RayHint* cursor) noexcept {
        sum.add(layout, p, w, cursor);
    }
};

template<PsrLayout Layout, class Sum = Accumulator>
struct AdjacentRays {
    Sum& sum;

    OOA_PSR_INLINE void column(auto consume) const noexcept {
        ColumnPower local{sum.power, sum.total};
        OOA_PSR_INLINE_CALL consume(AdjacentRays<Layout, ColumnPower>{local});
        sum.total = local.total;
    }

    OOA_PSR_INLINE void operator()(Vector p, double w, RayHint* cursor) const noexcept {
        sum.add(Layout, p, w, cursor);
    }

    OOA_PSR_INLINE bool try_pair(Vector a, Vector b, double weight, RayHint* hints) const noexcept {
        if constexpr (Layout == PsrLayout::surround_7_1_4) {
            if (a.z >= 0. || b.z >= 0.) return false;
        }
        const auto index = hints[0].first;
        if (index >= virtual7.arcs.size() || index != hints[1].first) return false;
        const auto p = pack(a, b);
        const auto project = [p](Vector edge) {
            return __builtin_elementwise_fma(Pair(edge.x), p.x, edge.y * p.y);
        };
        const auto& arc = virtual7.arcs[index];
        const Pair l = project(arc.left), r = project(arc.right), z = magnitude(p.z);
        const auto edge = minimum(l, r);
        const auto gap = l + r - z;
        // The two rays must be strictly inside the same side or the
        // same polar sector. A mixed pair retries in bearing order.
        const bool side = least(minimum(edge, minimum(z, gap))) > interior;
        if (!side && least(minimum(edge, -gap)) <= interior) return false;
        hints[0].second = hints[1].second = index;
        const auto integrate = [&, this](auto squared, auto active) {
            Pair norm{};
            for (auto& gain : squared) {
                gain *= gain;
                norm += gain;
            }
            // Normalize separately and update each speaker in bearing order.
            const Pair scale = Pair(weight) / norm;
            for (unsigned k = 0; k < squared.size(); ++k) {
                if (!active(k)) continue;
                auto& value = sum.power[pcm_plane(k)];
                value += scale[0] * squared[k][0];
                value += scale[1] * squared[k][1];
            }
        };
        if (side) {
            virtual7.visit_arc(index, [&](const auto& side_arc) {
                integrate(virtual7.side(folds7, side_arc, z, l, r),
                          [&](unsigned k) { return virtual7.contributes(side_arc, k); });
            });
        } else {
            integrate(virtual7.pole(Ray<Pair>{p.x, p.y, z}, folds7, virtual7.sectors[index]),
                      PowerSum<double>::AllSpeakers{});
        }
        sum.total += weight;
        sum.total += weight;
        return true;
    }
};
#endif

#ifdef OOA_PSR_PAIRED
template<class T>
struct LaneAccumulator : PowerSum<T> {
    using PowerSum<T>::power;
    using PowerSum<T>::total;

    // Preserve the scalar search and hint order when the rays straddle an edge.
    [[gnu::noinline]] void separate(std::optional<PsrLayout> layout, Ray<T> p, T weight, RayHint* hint) noexcept {
        // Transpose once on each side of the scalar loop. Updating a
        // variable lane in place can spill every channel on each ray.
        std::array<Accumulator, lanes<T>> sums;
        for (unsigned i = 0; i < lanes<T>; ++i) sums[i] = lane(i);
        for (unsigned i = 0; i < lanes<T>; ++i)
            sums[i].add(layout, {p.x[i], p.y[i], p.z[i]}, weight[i], hint);
        for (unsigned i = 0; i < lanes<T>; ++i) {
            for (unsigned k = 0; k < power.size(); ++k) power[k][i] = sums[i].power[k];
            total[i] = sums[i].total;
        }
    }

    Accumulator lane(unsigned i) const noexcept {
        Accumulator result;
        for (unsigned k = 0; k < power.size(); ++k) result.power[k] = power[k][i];
        result.total = total[i];
        return result;
    }
};

template<class T = Pair>
struct Folded51Sum : LaneAccumulator<T> {
    static constexpr auto layout = std::nullopt;

    OOA_PSR_INLINE void add(Ray<T> p, T weight, RayHint* hint) noexcept {
        p.z = magnitude(p.z);
        if (!this->template add_face<hull51, true>(p, weight, hint)) this->separate(layout, p, weight, hint);
    }
};

template<PsrLayout Layout, class T = Pair>
struct LaneSum : LaneAccumulator<T> {
    using PowerSum<T>::integrate;
    // Keep the layout in the type through sweep_grid so each seed
    // lookup uses only this layout's hull and virtual ring.
    static constexpr auto layout = std::integral_constant<PsrLayout, Layout>{};

    template<std::size_t N>
    OOA_PSR_INLINE bool virtual_ring(const VirtualHull<N>& hull, const auto& folds, Ray<T> p, T weight,
                                     RayHint* hint) noexcept {
        const auto project = [&](Vector r) {
#ifdef FP_FAST_FMA
            return __builtin_elementwise_fma(T(r.x), p.x, r.y * p.y);
#else
            return r.x * p.x + r.y * p.y;
#endif
        };
        // A height layout uses the ring below the equator only. Keep
        // upper rays negative so a mixed group cannot pass the side test.
        if constexpr (Layout == PsrLayout::surround_7_1) p.z = magnitude(p.z);
        else p.z = -p.z;
        // The ring needs only the first arc index. Remember the previous
        // face in the second slot, outside any upper triangle index.
        constexpr auto polar = UINT8_MAX;
        bool side = hint->second != polar;
        T l, r;
        const auto hit = [&](unsigned index) {
            l = project(hull.arcs[index].left);
            r = project(hull.arcs[index].right);
            const T margin = minimum(l, r);
            const T gap = l + r - p.z;
            // Test all lanes of the predicted face in one reduction. On
            // a side, both virtual and direct terms are bounded below by
            // half of min(l, r, z, l+r-z). At z=0 both virtual terms vanish.
            if (side) {
                if (least(minimum(margin, minimum(gap, p.z))) > interior) return true;
                if (least(margin) <= interior) return false;
                side = greatest(magnitude(p.z)) == 0.;
                return side || greatest(gap) < -interior;
            }
            // A polar hit needs both arc coordinates and z-(l+r)
            // strictly positive. Negate the same rounded gap as above.
            if (least(minimum(margin, -gap)) > interior) return true;
            side = true;
            return least(margin) > interior &&
                   (least(minimum(gap, p.z)) > interior || greatest(magnitude(p.z)) == 0.);
        };
        if (hint->first >= N || !hit(hint->first)) {
            const auto index = hull.sector_for(p.x[0], p.y[0]);
            if (index == hint->first || !hit(index)) return false;
            hint->first = index;
        }
        hint->second = side ? hint->first : polar;
        // Only the side fold has arc-specific speaker slots. All polar
        // sectors use the same loop over their ordered coefficients.
        if (side) {
            hull.visit_arc(hint->first, [&, this](const auto& side_arc) {
                this->integrate(hull.side(folds, side_arc, p.z, l, r), weight, pcm_plane,
                                [&](unsigned k) { return hull.contributes(side_arc, k); });
            });
        } else {
            this->integrate(hull.pole(p, folds, hull.sectors[hint->first]), weight, pcm_plane);
        }
        return true;
    }

    OOA_PSR_INLINE void add(Ray<T> p, T weight, RayHint* hint) noexcept {
        // Route by the first ray. Every upper triangle has a height
        // speaker, so a strict interior hit implies positive z in every lane.
        constexpr bool seven = Layout == PsrLayout::surround_7_1_4;
        if constexpr (Layout == PsrLayout::surround_7_1) {
            // The equatorial layout uses the virtual ring in both hemispheres.
            if (virtual_ring(virtual7, folds7, p, weight, hint)) return;
        } else if (p.z[0] > 0.) {
            if constexpr (seven) {
                if (this->template add_face<upper74>(p, weight, hint)) return;
            } else if (this->template add_face<upper54>(p, weight, hint)) return;
        } else {
            if constexpr (seven) {
                if (virtual_ring(virtual7, folds7, p, weight, hint)) return;
            } else if (virtual_ring(virtual5, folds5, p, weight, hint)) return;
        }
        this->separate(layout, p, weight, hint);
    }
};
#endif

// Keep the unnormalized squares and their sum. Each visit still applies
// its own weight in the original order of the quadrature.
struct FixedRay {
    // The virtual ring has at most seven outputs. An upper face uses
    // at most two triangles, and the 5.1 fold has five output channels.
    std::array<double, equator7.size()> squared{};
    double norm{};
    std::array<std::uint8_t, equator7.size()> planes{};
    std::uint8_t count{};

    FixedRay() = default;
    FixedRay(std::optional<PsrLayout> target, Vector p) noexcept {
        const auto store = [&](auto gains) {
            for (unsigned k = 0; k < gains.size(); ++k) {
                if (gains[k] == 0) continue;
                squared[count] = gains[k] * gains[k];
                norm += squared[count];
                planes[count++] = static_cast<std::uint8_t>(pcm_plane(k));
            }
        };
        if (target) pan(*target, p, store);
        else store(psr_51_raw(p));
    }

    template<class T>
    void add(PowerSum<T>& sum, double weight) const noexcept {
        const double scale = weight / norm;
        for (unsigned k = 0; k < count; ++k)
            sum.power[planes[k]] += broadcast<T>(scale) * broadcast<T>(squared[k]);
        sum.total += broadcast<T>(weight);
    }
};

// Every cap wider than 300 degrees blends towards the same sphere.
struct Sphere {
    // Expand the fixed rays once in PCM order. Consecutive planes can
    // accumulate in vector registers without a scatter for every ray.
    struct alignas(16) Node {
        std::array<double, 12> squared{};
        double norm{};
    };
    std::array<Node, (360 / ring_degrees) * bearings.size()> nodes{};

    explicit Sphere(std::optional<PsrLayout> target) noexcept {
        unsigned i = 0;
        CapGrid(90., 360).samples(0., 1., {}, [&](Vector p, double, RayHint*) {
            const FixedRay ray(target, p);
            auto& node = nodes[i++];
            node.norm = ray.norm;
            for (unsigned k = 0; k < ray.count; ++k) node.squared[ray.planes[k]] = ray.squared[k];
        });
    }

    template<class T>
    void add(PowerSum<T>& sum, double full) const noexcept {
        const double weight = full * (ring_degrees / 360.) / bearings.size();
        auto local = sum;
        for (const auto& node : nodes) {
            const auto scale = broadcast<T>(weight / node.norm);
            for (unsigned k = 0; k < local.power.size(); ++k)
                local.power[k] += scale * broadcast<T>(node.squared[k]);
            local.total += broadcast<T>(weight);
        }
        sum = local;
    }
};

// All workers use the same 72 fixed rays per layout. Build them alongside
// the bearing and fold tables, keeping each sample's weight in Sphere::add.
struct FixedSpheres {
    Sphere surround51{std::nullopt}, surround71{PsrLayout::surround_7_1},
           surround54{PsrLayout::surround_5_1_4}, surround74{PsrLayout::surround_7_1_4};

    const Sphere& operator[](std::optional<PsrLayout> layout) const noexcept {
        if (!layout) return surround51;
        if (*layout == PsrLayout::surround_7_1) return surround71;
        if (*layout == PsrLayout::surround_5_1_4) return surround54;
        return surround74;
    }
};
inline const FixedSpheres fixed_spheres;

struct ExtentScratch {
    // Above 330° the fixed longitude contribution depends on latitude and
    // spread, but not on the moving centre's longitude. Keep the weighted
    // half-grid intact so the summation order is unchanged on a cache hit.
    struct Key {
        std::optional<PsrLayout> layout;
        double elevation, width, height;
        bool arc_cap;
        bool operator==(const Key&) const = default;
    };
    // The four lanes can follow distinct latitudes. Keep their exact
    // partial sums available to subsequent groups and scalar tails.
    struct HalfGrid {
        Key key;
        Accumulator sum;
    };
    std::array<HalfGrid, 4> halves{};
    unsigned next_half{};

    const Accumulator* find_half(const Key& key) const noexcept {
        for (const auto& half : halves)
            if (half.key == key) return &half.sum;
        return nullptr;
    }

    void remember_half(const Key& key, const Accumulator& sum) noexcept {
        halves[next_half] = {key, sum};
        next_half = (next_half + 1) % halves.size();
    }

    // One moving turn and half a reflected turn. At each longitude use
    // either two cap grids or two full latitude sweeps.
    static constexpr auto longitudes = (360 + 180) / cell_degrees;
    static constexpr auto cap = 2 * (360 / ring_degrees) * bearings.size();
    static constexpr auto rectangle = 2 * (360 / cell_degrees);

    // Keep the previous grids for up to four independent trajectories.
    // Each hit still validates the current ray.
    struct History {
        Vector centre{};
        std::uint64_t used{};
        std::array<RayHint, longitudes * std::max<std::size_t>(cap, rectangle)> hints{};
    };
    std::array<History, 4> histories{};
    std::uint64_t clock{};

#ifdef OOA_PSR_QUAD
    // The widest caps sweep a full moving turn and a fixed half turn.
    // Near the equator, keep the other polar orientation for each track.
    // These are guesses only. Every ray still passes the same strict
    // projection, correction and ordered fallback at its actual position.
    struct PolarHints {
        static constexpr unsigned size = cap / 2;
        static constexpr unsigned passes = 6;
        // The regular column holds the northern orientation after its
        // base grid. The southern one has a separate contiguous bank.
        std::array<RayHint, size * longitudes> south{};
        unsigned ready{}, limit{};
        double azimuth{}, elevation{}, width{}, aperture{};
        double last_azimuth{}, last_elevation{};

        // Spread the opposite orientation's initial selection over several
        // visits. Each visit prepares at most one sixth of the polar rays.
        void advance(RayHint* columns) noexcept {
            const CapGrid grid(elevation, aperture);
            const auto end = std::min(limit, ready + longitudes / passes);
            unsigned column = 0;
            spread_axis(azimuth, width, true, [&](double longitude, double, bool) {
                if (column++ != ready || ready == end) return;
                const auto [p, east, north, u, v] = grid.basis(longitude);
                struct Slot { Vector ray; };
                std::array<Slot, size> rays;
                for (unsigned row = 0; row < grid.count; ++row)
                    grid.stage(grid.rings[row], p, u, v, rays.data() + row * bearings.size());
                auto* polar = elevation < 0. ? south.data() + ready * size : columns + (2 * ready + 1) * size;
                seed_column74(rays.data(), size, polar);
                ++ready;
            });
            if (ready == limit) ready = longitudes;
        }

        static bool nearby(double a, double e, double other_a, double other_e) noexcept {
            return std::abs(std::remainder(a - other_a, 360.)) + std::abs(e - other_e) < .5;
        }

        [[gnu::noinline]] bool prepare(const Key& key, double az, bool missing, RayHint* columns) noexcept {
            const auto previous = std::exchange(last_azimuth, az);
            const auto before = std::exchange(last_elevation, key.elevation);
            if (width != key.width || aperture != key.height) {
                width = key.width;
                aperture = key.height;
                ready = 0;
                return false;
            }
            if ((before < 0) != (key.elevation < 0)) {
                // Keep the departing side for a quick reversal. A partial
                // or distant prediction costs more retries than reseeding.
                const bool use = ready == longitudes && nearby(az, key.elevation, azimuth, elevation);
                azimuth = previous;
                elevation = before;
                ready = longitudes;
                return use;
            }
            if (missing) return nearby(az, key.elevation, previous, before);
            if (std::abs(key.elevation) >= std::abs(before)) return false;
            if (!ready || ready == longitudes) {
                // Predict a centre half a step beyond zero. Recheck saved
                // hints there because longitude can drift between crossings.
                const double step = before - key.elevation;
                const auto lead = ready ? passes - 1 : passes / 2;
                if (std::abs(key.elevation) > 2 * passes * std::abs(step) ||
                    std::abs(key.elevation) < lead * std::abs(step)) return false;
                const auto ahead = key.elevation / step + .5;
                const auto next_az = az + ahead * std::remainder(az - previous, 360.);
                const auto next_el = -.5 * step;
                if (ready && nearby(next_az, next_el, azimuth, elevation)) return false;
                // The last half turn uses fixed longitudes. Only a
                // change in elevation moves its rays.
                limit = ready && std::abs(next_el - elevation) < .5 ? 360 / cell_degrees : longitudes;
                azimuth = next_az;
                elevation = next_el;
                ready = 0;
            }
            advance(columns);
            return false;
        }
    };
    std::array<PolarHints, 4> opposite{};

    // A wide arc samples a full moving turn, then the positive half of
    // a fixed turn. A change of longitude by one cell permutes the moving
    // columns. Only the two partial end cells depart from that spacing.
    static constexpr unsigned moving = 360 / cell_degrees;
    struct LastCap {
        double azimuth{}, elevation{}, width{}, aperture{};
        unsigned slot{};
    } last;

    // Zero means reseed. Return a positive shift even for coincident
    // centres, so the same index calculation handles either turn direction.
    static unsigned shift_for(double degrees, double margin) noexcept {
        const double delta = std::remainder(degrees, 360.);
        const int shift = static_cast<int>(std::round(delta / cell_degrees));
        // The polar frame also turns about the local normal.
        if (2 * std::abs(delta - shift * double(cell_degrees)) + margin > cell_degrees / 4.) return 0;
        return static_cast<unsigned>(int(moving) + shift);
    }

    // spread_axis alternates negative and positive longitudes at each
    // distance from the centre. Rotate in angular order and convert back.
    static unsigned rotate_column(unsigned column, unsigned shift) noexcept {
        const unsigned position = column % 2 ? column / 2 : moving - 1 - column / 2;
        const unsigned index = (position + shift) % moving;
        return index < moving / 2 ? 2 * index + 1 : 2 * (moving - 1 - index);
    }

    static void copy_column(GridStart dest, unsigned to, const RayHint* source, const RayHint* south,
                            unsigned from) noexcept {
        constexpr auto n = PolarHints::size;
        if (dest.seed_base) std::copy_n(source + from * cap, n, dest.hints + to * cap);
        if (dest.seed_polar) {
            if (south) std::copy_n(south + from * n, n, dest.south + to * n);
            else std::copy_n(source + from * cap + n, n, dest.hints + to * cap + n);
        }
    }

    // The moving turn has just completed in this same history slot.
    [[gnu::noinline]] static void seed_fixed(GridStart& start) noexcept {
        const auto* source = start.hints - moving * cap;
        const auto* south = start.south ? start.south - moving * PolarHints::size : nullptr;
        for (unsigned i = 0; i < moving / 2; ++i)
            copy_column(start, i, source, south, rotate_column(2 * i + 1, start.fixed_shift));
        start.seed_base = start.seed_polar = false;
        start.fixed_shift = 0;
    }

    [[gnu::noinline]] void restart(GridStart& start, const Key& key, double az, unsigned slot) const noexcept {
        start.seed_base |= std::exchange(start.missing_base, false);
        start.seed_polar |= std::exchange(start.missing_polar, false);
        if (key.elevation == 0.) start.seed_polar = false;
        const auto inset = (360. - key.width) / 4.;
        if (last.slot != slot && last.width == key.width && last.aperture == key.height) {
            const auto shift = shift_for(az - last.azimuth, std::abs(key.elevation - last.elevation) + 2 * inset);
            // The base orientation survives latitude zero. The polar one
            // requires a contributing grid on the same side of the equator.
            auto dest = start;
            dest.seed_polar &= last.elevation != 0. && (last.elevation < 0.) == (key.elevation < 0.);
            if (shift && (dest.seed_base || dest.seed_polar)) {
                const auto* source = histories[last.slot].hints.data();
                const auto* south = start.south ? opposite[last.slot].south.data() : nullptr;
                for (unsigned i = 0; i < longitudes; ++i)
                    copy_column(dest, i, source, south, i < moving ? rotate_column(i, shift) : i);
                start.seed_base = false;
                if (dest.seed_polar) start.seed_polar = false;
            }
        }
        if (start.seed_base || start.seed_polar) start.fixed_shift = shift_for(-az, inset);
    }
#endif

    GridStart resume(double az, double el, [[maybe_unused]] const Key* key = nullptr) noexcept {
        const auto current = direction(az, el);

        // After a seek two tracks can be nearer to one another than to
        // any previous centre. Outside one cell reuse the oldest grid,
        // keeping all of the new tracks live as they restart.
        const auto score = [&](const History& h) { return dot(current, h.centre); };
        auto best = std::ranges::max_element(histories, {}, score);
        const double nearest = score(*best);
        if (nearest < std::cos(cell_degrees * std::numbers::pi / 180))
            best = std::ranges::min_element(histories, {}, &History::used);
        // A quarter-cell turn can move many cap rays across face edges.
        // Refresh the candidates while retaining the track's history slot.
        const bool refresh = nearest < std::cos((cell_degrees / 4.) * std::numbers::pi / 180);
        const bool crossed = (best->centre.z < 0) != (current.z < 0);
        const double previous_polar = best->centre.z * best->centre.z;
        GridStart start{best->hints.data(), refresh, refresh || crossed, previous_polar == 1., previous_polar == 0.};
#ifdef OOA_PSR_QUAD
        auto& other = opposite[best - histories.begin()];
        if (refresh) other.width = 0.;
        // Both moving and fixed longitudes are present above 330 degrees.
        // Above 300 degrees each column has all six rings.
        if (key && key->arc_cap && key->layout == PsrLayout::surround_7_1_4 &&
            key->width > 330. && key->width < 360. && key->height > 300.) {
            if (el < 0.) start.south = other.south.data();
            // The zero-weight grid leaves its slots intact. Keep the last
            // contributing centre until the polar orientation returns.
            if (std::abs(el) >= 1.) other.width = 0.;
            else if (current.z * current.z != 0. && other.prepare(*key, az, start.missing_polar, start.hints)) {
                start.seed_polar = false;
                start.missing_polar = false;
            }
            const auto slot = static_cast<unsigned>(best - histories.begin());
            if (start.seed_base || start.seed_polar || start.missing_base || start.missing_polar)
                restart(start, *key, az, slot);
            last = {az, el, key->width, key->height, slot};
        } else {
            other.width = 0.;
            last.width = 0.;
        }
#endif
        best->used = ++clock;
        best->centre = current;
        return start;
    }
};

template<class Sum>
inline void finish(std::optional<PsrLayout> layout, Sum& sum, const Sum& half, double full,
                   ExtentScratch* scratch) noexcept {
    if (full > 0 && scratch) {
        fixed_spheres[layout].add(sum, full);
    } else if constexpr (std::is_same_v<Sum, Accumulator>) {
        if (full > 0)
            CapGrid(90., 360).samples(0., full, {}, [&](Vector p, double w, RayHint*) { sum.add(layout, p, w); });
    }
    for (unsigned i = 0; i < sum.power.size(); ++i) {
        const unsigned partner = i == 2 || i == 3 ? i : (i ^ 1); // Keep centre and LFE.
        sum.power[i] += half.power[i] + half.power[partner];
    }
    sum.total += 2 * half.total;
}

// A rectangle shares latitude rows across all longitudes. The moving
// and fixed grids each span at most one complete turn.
template<class T>
struct MeridianGrid {
    struct Latitude { Trig<T> angle; double weight; };
    std::array<Latitude, ExtentScratch::rectangle> rows;
    unsigned count{};

    MeridianGrid(T el, double height) noexcept {
        spread_axis(el, height, false, [&](T e, double weight, bool) {
            rows[count++] = {trig(e), weight};
        });
    }

    RayHint* samples(T az, double weight, RayHint* hint, unsigned limit, auto visit) const noexcept {
        // Extending the meridian through a pole rotates the azimuth by 180°.
        const auto [s, c] = trig(az);
        for (unsigned i = 0; i < limit; ++i) {
            const auto [z, radius] = rows[i].angle;
            OOA_PSR_INLINE_CALL visit(Ray<T>{radius * c, radius * s, z}, broadcast<T>(weight * rows[i].weight),
                                 hint ? hint++ : nullptr);
        }
        return hint;
    }
};

#ifdef OOA_PSR_PAIRED
// For each axis wider than 330°, spread_axis appends a fixed turn with
// equal cell lengths. Their intersections depend only on the layout.
// Store one half-turn of longitude because the other half is reflected.
inline constexpr unsigned fixed_rows = 360 / cell_degrees;
template<auto Layout>
inline const auto& fixed_meridians() {
    static const auto columns = [] {
        std::array<std::array<FixedRay, fixed_rows>, fixed_rows / 2> result{};
        unsigned column = 0;
        spread_axis(0., 360., true, [&](double a, double, bool) {
            const auto [s, c] = trig(a);
            unsigned row = 0;
            spread_axis(0., 360., false, [&](double e, double, bool) {
                const auto [z, radius] = trig(e);
                result[column][row++] = FixedRay(Layout, {radius * c, radius * s, z});
            });
            ++column;
        });
        return result;
    }();
    return columns;
}
#endif

// The fixed grid needs only one half turn. Reflection exchanges each
// left/right pair and preserves the cap bearings, including at the poles.
template<class T, class Sum>
inline void sweep_grid(auto layout, T az, T el, PointSpread spread, double aperture, double full,
                       GridStart start, bool reuse, Sum& sum, Sum& half, auto accumulate) noexcept {
    constexpr bool columns = requires { accumulate(sum).column([](auto) {}); };
    using Cap = CapGrid<T, columns>;
    const auto sweep = [&]<class Grid>(const Grid& grid) {
        // A zero-weight orientation had no candidates on the previous sweep.
        [[maybe_unused]] unsigned skipped = 0;
        if constexpr (std::is_same_v<Grid, Cap>) {
            start.seed_base = start.seed_base || start.missing_base;
            start.seed_polar = start.seed_polar || start.missing_polar;
            if constexpr (std::is_same_v<T, double>)
                if (grid.latitude.sine * grid.latitude.sine == 1.) skipped = grid.count * bearings.size();
        }
        [[maybe_unused]] unsigned column = 0;
        spread_axis(az, spread.first, true, [&](T longitude, double weight, bool reflect) {
            if (reflect && reuse) return;
            const auto visit = accumulate(reflect ? half : sum);
            if constexpr (std::is_same_v<Grid, Cap>) {
                // Reserve both orientations per longitude. samples() consumes
                // only active rays, beginning at the first active orientation.
#ifdef OOA_PSR_QUAD
                if constexpr (columns) {
                    if (reflect && start.fixed_shift) ExtentScratch::seed_fixed(start);
                }
#endif
                auto origin = start;
                if (start.hints) {
                    origin.hints += skipped;
                    start.hints += 2 * grid.count * bearings.size();
#ifdef OOA_PSR_QUAD
                    if (start.south) start.south += grid.count * bearings.size();
#endif
                }
                grid.samples(longitude, (1 - full) * weight, origin, visit, layout);
            } else {
#ifdef OOA_PSR_PAIRED
                if constexpr (!std::is_same_v<T, double>) {
                    const bool fixed = reflect && spread.second > 330;
                    const auto limit = fixed ? grid.count - fixed_rows : grid.count;
                    start.hints = grid.samples(longitude, weight, start.hints, limit, visit);
                    if (!fixed) return;
                    const double share = weight * grid.rows[limit].weight;
                    for (const auto& ray : fixed_meridians<Sum::layout>()[column++]) ray.add(half, share);
                    start.hints += fixed_rows;
                } else
#endif
                    start.hints = grid.samples(longitude, weight, start.hints, grid.count, visit);
            }
        });
    };
    if (aperture > 0) sweep(Cap(el, aperture));
    else sweep(MeridianGrid(el, spread.second));
}

#ifdef OOA_PSR_PAIRED
template<class Sum, class T>
inline auto lane_power(T az, T el, bool arc_cap, PointSpread spread, ExtentScratch& scratch) noexcept {
    Sum sum, half;
    const double aperture = arc_cap ? spread.second : 0.;
    const double full = std::max(0., (aperture - 300) / 60);
    const auto key = [&](unsigned i) {
        return ExtentScratch::Key{Sum::layout, el[i], spread.first, spread.second, arc_cap};
    };
    // The sweep visits all lanes together. A single miss requires a
    // complete half-turn, so defer loading saved powers until all hit.
    std::array<const Accumulator*, lanes<T>> saved{};
    bool reuse = spread.first > 330;
    for (unsigned i = 0; reuse && i < lanes<T>; ++i) {
        saved[i] = scratch.find_half(key(i));
        reuse = saved[i] != nullptr;
    }
    auto hints = scratch.resume(az[0], el[0]);
    sweep_grid(Sum::layout, az, el, spread, aperture, full, hints, reuse, sum, half,
               [](auto& dest) {
                   return [&dest](Ray<T> p, T w, RayHint* cursor) { dest.add(p, w, cursor); };
               });
    if (reuse) {
        for (unsigned i = 0; i < lanes<T>; ++i) {
            for (unsigned k = 0; k < half.power.size(); ++k) half.power[k][i] = saved[i]->power[k];
            half.total[i] = saved[i]->total;
        }
    } else if (spread.first > 330) {
        for (unsigned i = 0; i < lanes<T>; ++i)
            if (!scratch.find_half(key(i))) scratch.remember_half(key(i), half.lane(i));
    }
    finish(Sum::layout, sum, half, full, &scratch);
    std::array<Accumulator, lanes<T>> out;
    for (unsigned i = 0; i < out.size(); ++i) out[i] = sum.lane(i);
    return out;
}
#endif

inline auto angular_power(std::optional<PsrLayout> layout, double az, double el, bool arc_cap,
                          PointSpread spread, ExtentScratch* scratch) noexcept {
    Accumulator sum, half;
    const auto aperture = arc_cap ? spread.second : 0.;
    // A latitude arc collapses at either pole. A complete sphere has no
    // preferred axis, so blend in one north-pole grid over the last ring.
    const double full = std::max(0., (aperture - 300) / 60);
    const bool collapsed = aperture > 0 && std::abs(el) == 90;
    if (collapsed) {
        az = 0;
        spread.first = 0;
    }
    if (full < 1) {
        const ExtentScratch::Key key{layout, el, spread.first, spread.second, arc_cap};
        const auto* saved = scratch && spread.first > 330 ? scratch->find_half(key) : nullptr;
        // A collapsed pole has one fixed longitude. Keep the moving grid intact.
        auto hint = scratch && !collapsed ? scratch->resume(az, el, &key) : GridStart{};
        // A specialized sweep only selects the hemisphere inside the ray loop.
        // Keep dense dispatch on targets where contraction changes rounding.
        const auto sweep = [&](auto target) {
            sweep_grid(target, az, el, spread, aperture, full, hint, saved != nullptr, sum, half,
                       [=](auto& dest) {
#ifdef OOA_PSR_QUAD
                           using Tag = decltype(target);
                           if constexpr (std::is_same_v<Tag, std::integral_constant<PsrLayout, PsrLayout::surround_7_1_4>> ||
                                         std::is_same_v<Tag, std::integral_constant<PsrLayout, PsrLayout::surround_7_1>>)
                               return AdjacentRays<Tag::value>{dest};
                           else
                               return SingleRays<Tag>{dest, target};
#else
                           return [&dest, target](Vector p, double w, RayHint* cursor) { dest.add(target, p, w, cursor); };
#endif
                       });
        };
        using enum PsrLayout;
        if (!layout) sweep(std::nullopt);
        else if constexpr (!sparse_triangles) sweep(*layout);
        else if (*layout == surround_5_1_4) sweep(std::integral_constant<PsrLayout, surround_5_1_4>{});
        else if (*layout == surround_7_1_4) sweep(std::integral_constant<PsrLayout, surround_7_1_4>{});
        else sweep(std::integral_constant<PsrLayout, surround_7_1>{});
        if (saved) half = *saved;
        else if (scratch && half.total > 0) scratch->remember_half(key, half);
    }
    finish(layout, sum, half, full, scratch);
    return sum;
}

} // namespace psr

struct PsrExtentPower {
    std::array<double, 12> power{}; // PCM plane order, including a silent LFE.
    double scale_radius{};         // Divide source amplitude by this distance.

    void integrate(const psr::Accumulator& sum, double directional) noexcept {
        const double scale = directional / sum.total;
        for (unsigned i = 0; i < power.size(); ++i) power[i] = sum.power[i] * scale;
    }
};

// OOA near-field model: interpolate in power between equal full-band
// contributions at the listener and the directional distribution at r=1.
// Both radial endpoints use the same angular distribution. Factor out
// the nearer attenuation to preserve a finite gain/radius for large radii.
inline PsrExtentPower radial_power(std::optional<PsrLayout> layout, PointRadius radial, auto pan) noexcept {
    PsrExtentPower out;
    out.scale_radius = std::max(1., std::min(radial.radius, radial.radius_aux));
    double directional = 0, uniform = 0;
    const auto endpoint = [&](double r, double weight) {
        const double gain = out.scale_radius / std::max(1., r);
        const double fraction = std::min(1., r);
        directional += weight * gain * gain * fraction;
        uniform += weight * gain * gain * (1 - fraction);
    };
    const bool interval = radial.radius != radial.radius_aux;
    endpoint(radial.radius, interval ? .5 : 1.);
    if (interval) endpoint(radial.radius_aux, .5);

    if (directional > 0) pan(out, directional);
    if (uniform > 0) {
        using enum PsrLayout;
        const unsigned channels = !layout ? 6 : *layout == surround_7_1 ? 8 : *layout == surround_5_1_4 ? 10 : 12;
        for (unsigned i = 0; i < channels; ++i)
            if (i != 3) out.power[i] += uniform / (channels - 1);
    }
    return out;
}

[[nodiscard]] inline PsrExtentPower psr_extent_power(std::optional<PsrLayout> layout, double az, double el,
                                                     bool arc_cap, PointSpread spread, PointRadius radial,
                                                     psr::ExtentScratch* scratch = nullptr) noexcept {
    return radial_power(layout, radial, [&](auto& out, double directional) {
        if (spread.first == 0 && spread.second == 0) {
            const auto point = [&](const auto& gains) {
                for (unsigned i = 0; i < gains.size(); ++i) out.power[i] = gains[i] * gains[i] * directional;
            };
            if (layout) point(psr_gains(*layout, az, el));
            else point(psr_51_gains(az, el));
        } else {
            const auto sum = psr::angular_power(layout, az, el, arc_cap, spread, scratch);
            out.integrate(sum, directional);
        }
    });
}

#ifdef OOA_PSR_PAIRED
template<class T>
inline auto psr_extent_lanes(std::optional<PsrLayout> layout, T az, T el, bool arc_cap, PointSpread spread,
                            PointRadius radial, psr::ExtentScratch& scratch) noexcept {
    using enum PsrLayout;
    const auto sums = [&] {
        if (!layout) return psr::lane_power<psr::Folded51Sum<T>>(az, el, arc_cap, spread, scratch);
        if (*layout == surround_7_1)
            return psr::lane_power<psr::LaneSum<surround_7_1, T>>(az, el, arc_cap, spread, scratch);
        if (*layout == surround_7_1_4)
            return psr::lane_power<psr::LaneSum<surround_7_1_4, T>>(az, el, arc_cap, spread, scratch);
        return psr::lane_power<psr::LaneSum<surround_5_1_4, T>>(az, el, arc_cap, spread, scratch);
    }();
    const auto lane = [&](unsigned i) {
        return radial_power(layout, radial, [&](auto& out, double directional) { out.integrate(sums[i], directional); });
    };
    std::array<PsrExtentPower, psr::lanes<T>> out;
    for (unsigned i = 0; i < out.size(); ++i) out[i] = lane(i);
    return out;
}
#endif

} // namespace ooa::detail
