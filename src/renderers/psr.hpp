// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_51.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace ooa::detail {

enum class PsrLayout { surround_7_1, surround_5_1_4, surround_7_1_4 };

namespace psr {

// OOA's four heights are at ±30 and ±135 degrees, elevation +30.
// The upper hulls have two quadrilaterals each, rear and polar.
inline constexpr double rear = h * std::numbers::sqrt3 / 2;
inline constexpr std::array heights{
    Vector{.75, std::numbers::sqrt3 / 4, .5}, Vector{.75, -std::numbers::sqrt3 / 4, .5},
    Vector{-rear, rear, .5}, Vector{-rear, -rear, .5},
};
inline constexpr auto upper54 = make_hull<7 + 2 * 4>(hemisphere(equator5, heights));
inline constexpr auto upper74 = make_hull<9 + 2 * 4>(hemisphere(equator7, heights));

// ETSI TS 103 584 §§6.3.3.2–4 on OOA geometry. Each empty hemisphere
// receives a ring at |el|=45°, one virtual speaker per equatorial ray.
// The sides are quadrilaterals, the polar face a pentagon or heptagon.
template<std::size_t N>
struct VirtualHull {
    using Gains = std::array<double, N>;
    using Folds = std::array<Gains, N>;

    static constexpr auto outer(Vector p) noexcept {
        return std::array{Vector{h * (p.x + p.y), h * (p.y - p.x), 0},
                          Vector{h * (p.x - p.y), h * (p.y + p.x), 0}};
    }

    // Both rings use a 256-byte stride for a shift-based lookup by hint.
    struct alignas(128) Arc {
        Vector left, right; // Rows of the inverse horizontal basis.
        unsigned i, j;
        // The scalar side solve loads both direct rows at fixed offsets
        // from the same arc as the horizontal projection.
        Gains direct_left{}, direct_right{};
    };
    // Keep each pair of doubles naturally aligned for the polar sum.
    // A load spanning a page can stall every ray in the same sector.
    struct alignas(16) Diagonal {
        Vector normal;
        Gains change;
    };

    std::array<Arc, N> arcs{};
    std::array<Vector, N> base{};
    static constexpr auto diagonal_count = N * (N - 3) / 2;
    using Diagonals = std::array<Diagonal, diagonal_count>;
    Diagonals diagonals{};

    // Some paired loads start at odd double offsets. Align the scalar
    // coefficients and each sector independently to keep them in-page.
    static constexpr auto alignment = std::bit_ceil(sizeof(arcs) + sizeof(base) + sizeof(Diagonals));

#ifdef OOA_PSR_PAIRED
    // Store the subset in traversal order so the polar loop can read
    // consecutive coefficients without an index lookup per diagonal.
    struct alignas(std::bit_ceil(sizeof(Diagonals))) Sector {
        Diagonals edges{};
        unsigned count{};
#ifdef OOA_PSR_QUAD
        // On the seven-speaker ring a single ray can project onto two
        // successive diagonals at once. The sector stride has room for
        // these normals alongside the original, ordered gain changes.
        std::array<Ray<Pair>, N == equator7.size() ? diagonal_count / 2 : 0> normals{};
#endif
    };
    std::array<std::array<bool, N>, N> active{};
    std::array<Sector, N> sectors{};

    // Count the equatorial spokes crossed from the centre to the
    // reflected azimuth in [0, pi]. Both layouts are symmetric, ordered
    // from rear right to rear left with the last arc crossing the rear.
    std::uint8_t sector_for(double x, double y) const noexcept {
        unsigned index = N / 2;
        for (unsigned i = N / 2 + 1; i < N; ++i) {
            const auto edge = arcs[i].right;
            index += x * edge.x + std::abs(y) * edge.y >= 0;
        }
        if (y < 0 && index != N - 1) index = N - 2 - index;
        return static_cast<std::uint8_t>(index);
    }

    constexpr bool contributes(const Arc& arc, unsigned k) const noexcept {
        return active[arc.i][k] || active[arc.j][k];
    }

    // A fixed arc exposes both direct slots and the active fold rows
    // to the inlined solver for adjacent bearings and moving centres.
    OOA_PSR_INLINE void visit_arc(unsigned index, auto visit) const noexcept {
        const auto dispatch = [&]<std::size_t... I>(std::index_sequence<I...>) {
            OOA_PSR_INLINE_CALL ((index == I ? visit(arcs[I]) : void()), ...);
        };
        OOA_PSR_INLINE_CALL dispatch(std::make_index_sequence<N>{});
    }
#endif

    consteval VirtualHull(std::array<Vector, N> equator, std::array<unsigned, N> order) {
        auto ring = equator;
        for (auto& p : ring) p = {h * p.x, h * p.y, h};
        unsigned d = 0;
        for (unsigned a = 0; a < N; ++a) {
            const auto i = order[a], next = order[(a + 1) % N];
            const auto x = equator[i], y = equator[next];
            const auto det = cross(x, y).z;
            arcs[a] = {{y.y / det, -y.x / det, 0}, {-x.y / det, x.x / det, 0}, i, next};
            arcs[a].direct_left[i] = arcs[a].direct_right[next] = 1.;

            // For each complete triangulation start in the triangle on
            // edge (0,N-1) and walk to the ray. Crossing a diagonal adds
            // the new triangle's inverse minus the previous inverse. Both
            // agree on the diagonal, so this difference acts only along
            // its normal n, positive on the arc from a to b.
            for (unsigned b = a + 2; b < N; ++b) {
                const bool root = a == 0 && b == N - 1;
                const auto j = order[b];
                const Vector n = cross(ring[j], ring[i]);
                Diagonal edge{n, {}};
                for (unsigned t = 1; t < N; ++t) {
                    const unsigned span = b - a;
                    if (t == span) continue;
                    const auto k = order[(a + t) % N];
                    // A triangle occurs once per independent triangulation
                    // of the three remaining polygons. A gap of m edges
                    // leaves C(m-1) possibilities. The common divisor
                    // (5 or 42 triangulations) cancels in normalization.
                    constexpr unsigned catalan[]{1, 1, 2, 5, 14};
                    const auto lo = std::min(t, span), hi = std::max(t, span);
                    const auto copies = catalan[lo - 1] * catalan[hi - lo - 1] * catalan[N - hi - 1];
                    const double scale = copies / dot(n, ring[k]);
                    const auto add = [&](unsigned v, Vector row) {
                        if (root) {
                            base[v].x += scale * row.x;
                            base[v].y += scale * row.y;
                            base[v].z += scale * row.z;
                        } else {
                            const double sign = t < span ? 1 : -1;
                            edge.change[v] += sign * scale * dot(row, n) / dot(n, n);
                        }
                    };
                    add(i, cross(ring[k], ring[j]));
                    add(j, cross(ring[i], ring[k]));
                    add(k, n);
                }
                if (root) continue;
#ifdef OOA_PSR_PAIRED
                // Above the rim, a ray in arc s is a positive combination
                // of its two ring vertices and the pole. The diagonal is
                // positive on the open arc (a,b) and at the pole if n.z > 0.
                // Keep possible contributions in their original order.
                for (unsigned s = 0; s < N; ++s) {
                    if (n.z > 0 || (a <= s && s < b)) {
                        auto& sector = sectors[s];
                        sector.edges[sector.count++] = edge;
                    }
                }
#endif
                diagonals[d++] = edge;
            }
        }
#ifdef OOA_PSR_QUAD
        for (auto& sector : sectors) {
            for (unsigned k = 0; k < sector.normals.size(); ++k) {
                const auto a = sector.edges[2 * k].normal;
                const auto b = sector.edges[2 * k + 1].normal;
                sector.normals[k] = {{a.x, b.x}, {a.y, b.y}, {a.z, b.z}};
            }
        }
#endif
#ifdef OOA_PSR_PAIRED
        // On the horizontal plane each outer ray contributes only to
        // the endpoints of its arc. Keep the actual amplitudes in folds.
        for (unsigned i = 0; i < N; ++i) {
            active[i][i] = true;
            for (const auto ray : outer(equator[i])) {
                for (const auto& arc : arcs) {
                    const double l = dot(arc.left, ray), r = dot(arc.right, ray);
                    if (l < -epsilon || r < -epsilon) continue;
                    if (l > epsilon) active[i][arc.i] = true;
                    if (r > epsilon) active[i][arc.j] = true;
                }
            }
        }
#endif
    }

    template<bool Strict = false, class T>
    OOA_PSR_INLINE auto side(const Folds& folds, const Arc& arc, T z, T l, T r) const noexcept {
        std::array<T, N> gains{};
        const auto i = arc.i, j = arc.j;
        // The horizontal contributions from both virtual speakers
        // total z at 45°. The two diagonal splits give the smallest
        // and largest possible left contribution. Average them before
        // adding folded and direct amplitudes.
        const T u = .5 * (positive(z - r) + minimum(l, z));
        const T v = z - u;
        // The vector caller and strict scalar path check all four margins.
        // The ordered search still clips each contribution at the boundary.
        const auto clip = [](T value, double cutoff) {
            if constexpr (std::is_same_v<T, double> && !Strict) return value > cutoff ? value : 0.;
            else return value;
        };
        const T left_direct = clip(l - u, epsilon);
        const T right_direct = clip(r - v, epsilon);
        const T first = clip(u, h * epsilon) / h;
        const T second = clip(v, h * epsilon) / h;
#ifdef OOA_PSR_PAIRED
        // Each lane carries a ray on the same arc.
        if constexpr (!std::is_same_v<T, double>) {
            for (unsigned k = 0; k < N; ++k) {
                if (active[i][k] && active[j][k]) gains[k] = first * folds[i][k] + second * folds[j][k];
                else if (active[i][k]) gains[k] = first * folds[i][k];
                else if (active[j][k]) gains[k] = second * folds[j][k];
            }
            gains[i] += left_direct;
            gains[j] += right_direct;
            return gains;
        }
#endif
        for (unsigned k = 0; k < N; ++k) {
            gains[k] = left_direct * arc.direct_left[k] + right_direct * arc.direct_right[k];
            gains[k] += first * folds[i][k] + second * folds[j][k];
        }
        return gains;
    }

    template<bool Point = false>
    OOA_PSR_INLINE Gains pan(Vector p, const Folds& folds, RayHint* hint = nullptr) const noexcept {
        // Pin which product is rounded first. Loop unrolling can otherwise
        // contract opposite products on a hint hit and an ordered search.
        const auto project = [&](Vector row) {
#ifdef FP_FAST_FMA
            return std::fma(row.x, p.x, row.y * p.y);
#else
            return row.x * p.x + row.y * p.y;
#endif
        };
        // A strict interior hit determines the horizontal arc. The ray can
        // still move from its side onto the polar face or back again.
        if (hint && hint->first < N) {
            const auto& arc = arcs[hint->first];
            const double a = project(arc.left), b = project(arc.right);
            if (a > interior && b > interior) {
                hint->second = hint->first;
#ifdef OOA_PSR_PAIRED
                // Both arc coordinates and the distance above the rim
                // are strictly positive. The same sector as for grouped
                // rays contains every diagonal with a positive projection.
                if (p.z - (a + b) > interior) return pole(p, folds, sectors[hint->first]);
                // Averaging both splits bounds u, v, a-u and b-v below
                // by half of min(a, b, z, a+b-z), clear of both cutoffs.
                if (p.z > interior && a + b - p.z > interior) return side<true>(folds, arc, p.z, a, b);
#endif
                if (p.z > a + b + epsilon) return pole(p, folds, diagonals);
                return side(folds, arc, p.z, a, b);
            }
        }
        for (std::uint8_t index = 0; index < N; ++index) {
            const auto& arc = arcs[index];
            const double a = project(arc.left), b = project(arc.right);
            if (a < -epsilon || b < -epsilon) continue;
            if (hint) *hint = {index, index};
            const double l = std::max(0., a), r = std::max(0., b);
            if (p.z <= l + r + epsilon) return side(folds, arc, p.z, l, r);
#ifdef OOA_PSR_PAIRED
            // An unspread point always starts with the ordered search.
            // The moving grid already has an indexed sector in its hot loop.
            if constexpr (Point)
                if (l > interior && r > interior && p.z - (l + r) > interior)
                    return pole(p, folds, sectors[index]);
#endif
        }
        return pole(p, folds, diagonals);
    }

    template<class T>
    OOA_PSR_INLINE auto pole(Ray<T> p, const Folds& folds, const auto& selection) const noexcept {
        std::array<T, N> gains{}, cap{};
#ifdef OOA_PSR_QUAD
        // The triangles rooted on the rear edge give each front or side
        // speaker the same base row as its mirror. Pair front with side
        // so both projections share a vector result. The rear rows differ.
        constexpr bool paired = std::is_same_v<T, double> && N == equator7.size();
        if constexpr (paired) {
            const auto left_pair = dot(p, pack(base[0], base[3]));
            const auto right_pair = dot(p, pack(base[1], base[4]));
            const auto rear_pair = dot(p, pack(base[5], base[6]));
            cap = {left_pair[0], right_pair[0], dot(base[2], p), left_pair[1], right_pair[1],
                   rear_pair[0], rear_pair[1]};
        } else
#endif
            for (unsigned i = 0; i < N; ++i) cap[i] = dot(base[i], p);
        const auto update = [&](const Diagonal& edge, T distance) {
            for (unsigned i = 0; i < N; ++i) cap[i] += distance * edge.change[i];
        };
        const auto apply = [&](const Diagonal& edge) { update(edge, positive(dot(edge.normal, p))); };
#ifdef OOA_PSR_PAIRED
        constexpr bool strict = std::is_same_v<std::remove_cvref_t<decltype(selection)>, Sector>;
#else
        constexpr bool strict = false;
#endif
#ifdef OOA_PSR_QUAD
        if constexpr (strict && paired) {
            // Keep the original addition order. An odd sector ends with
            // a zero-initialized second edge in its last pair.
            for (unsigned k = 0; k < selection.count; k += 2) {
                const auto distances = positive(dot(p, selection.normals[k / 2]));
                update(selection.edges[k], distances[0]);
                update(selection.edges[k + 1], distances[1]);
            }
        } else
#endif
        if constexpr (strict) {
            for (unsigned k = 0; k < selection.count; ++k) apply(selection.edges[k]);
        } else {
            for (const auto& edge : selection) apply(edge);
        }
        // Sector selection requires z-l-r > interior on the polar face.
        // A fan from each ring vertex gives that vertex a positive weight
        // in at least one triangulation. Even the smallest summed weight
        // exceeds 45*epsilon here. The complete search can touch the rim.
        for (unsigned i = 0; i < N; ++i) {
            T contribution = cap[i];
            if constexpr (!strict) contribution = contribution > epsilon ? contribution : 0.;
            for (unsigned k = 0; k < N; ++k) {
#ifdef OOA_PSR_PAIRED
                if (!active[i][k]) continue;
#endif
                gains[k] += contribution * folds[i][k];
            }
        }
        return gains;
    }
};

alignas(VirtualHull<5>::alignment) inline constexpr VirtualHull<5> virtual5(equator5, {4, 1, 2, 0, 3});
alignas(VirtualHull<7>::alignment) inline constexpr VirtualHull<7> virtual7(equator7, {6, 4, 1, 2, 0, 3, 5});

// §6.3.3.6. Project each virtual speaker to three equatorial rays at
// azimuth offsets -45, 0, +45. The centre hits the same-index speaker.
// Sum their powers, with each outer ray attenuated by 3 dB.
template<std::size_t N>
auto virtual_folds(const std::array<Vector, N>& equator, const VirtualHull<N>& hull) noexcept {
    constexpr double side_power = 0.5011872336272722;
    std::array<std::array<double, N>, N> folds{};
    for (unsigned i = 0; i < N; ++i) {
        const auto [left_ray, right_ray] = hull.outer(equator[i]);
        const auto a = hull.pan(left_ray, {});
        const auto b = hull.pan(right_ray, {});
        for (unsigned j = 0; j < N; ++j)
            folds[i][j] = std::sqrt((i == j) + side_power * (a[j] * a[j] + b[j] * b[j]));
    }
    return folds;
}

// Keep paired loads inside a single page regardless of the final image
// offset. The two arrays have odd row lengths and are read in the ray loop.
alignas(std::bit_ceil(sizeof(VirtualHull<5>::Folds))) inline const auto folds5 = virtual_folds(equator5, virtual5);
alignas(std::bit_ceil(sizeof(VirtualHull<7>::Folds))) inline const auto folds7 = virtual_folds(equator7, virtual7);

// Lower-hemisphere virtual speakers fold into the equator only. Let
// point and extent consumers work on exactly the contributing channels.
// Keep the per-ray dispatch inline in both rectangle and cap sweeps.
// GCC otherwise calls it for each rectangle sample on the dense path.
template<bool Point = false, class Visit>
#if defined(__OPTIMIZE__) && !defined(__OPTIMIZE_SIZE__) && __has_cpp_attribute(gnu::always_inline)
[[gnu::always_inline]]
#endif
inline auto pan(PsrLayout layout, Vector p, Visit visit, RayHint* hint = nullptr) noexcept {
    const bool upper = p.z > 0;
    p.z = std::abs(p.z);
    if (layout == PsrLayout::surround_5_1_4)
        return upper ? visit(upper54.pan(p, hint)) : visit(virtual5.pan<Point>(p, folds5, hint));
    if (layout == PsrLayout::surround_7_1_4 && upper) return visit(upper74.pan(p, hint));
    return visit(virtual7.pan<Point>(p, folds7, hint));
}

#ifdef OOA_PSR_PAIRED
// An unspread point has no moving grid history. Use the direction bin
// once, then normalize only the active slots in ascending speaker order.
// Keep the ordered fallback outside the virtual-ring dispatcher.
[[gnu::noinline]] inline auto upper_point(const auto& hull, Vector p) noexcept {
    std::array<double, 12> out;
    const auto emit = [&](const auto& face, const auto& values) {
        out = normalized<12>(values, [&](unsigned i) { return pcm_plane(face.speakers[i]); });
    };
    const auto single = [&](const auto& a, const auto& g) { emit(a, std::array{g[2], g[1], g[0]}); };
    const auto pair = [&](const auto& a, const auto& g, const auto& b, const auto& f) {
        auto values = a.expand(g);
        const auto other = b.expand(f);
        for (unsigned i = 0; i < values.size(); ++i) values[i] += other[i];
        emit(a, values);
    };
    if (hull.try_face(p, hull.seed(p), single, pair)) return out;
    return normalized<12>(hull.pan(p));
}
#endif

} // namespace psr

[[nodiscard]] inline auto psr_gains(PsrLayout layout, psr::Vector p) noexcept {
#ifdef OOA_PSR_PAIRED
    if (p.z > 0.) {
        if (layout == PsrLayout::surround_5_1_4) return psr::upper_point(psr::upper54, p);
        if (layout == PsrLayout::surround_7_1_4) return psr::upper_point(psr::upper74, p);
    }
#endif
    return psr::pan<true>(layout, p, [](const auto& gains) { return psr::normalized<12>(gains); });
}

[[nodiscard]] inline auto psr_gains(PsrLayout layout, double azimuth_deg, double elevation_deg) noexcept {
    return psr_gains(layout, psr::direction(azimuth_deg, elevation_deg));
}

} // namespace ooa::detail
