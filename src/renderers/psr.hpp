// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_51.hpp"

#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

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
#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
        // Project a single bearing onto both horizontal rows together.
        alignas(16) std::array<double, 2> x{}, y{};
        // Byte indices into the two direct amplitudes, in PCM plane order.
        std::array<std::array<std::uint8_t, sizeof(Pair)>, (N + 1) / 2> direct{};
#else
        Gains direct_left{}, direct_right{};
#endif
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
        // A single ray projects onto two consecutive diagonals at a time.
        // Pack their corrections alongside the normals, in the unused
        // tail of each sector. Grouped rays still use the ordered edges.
        struct EdgePair {
            Ray<Pair> normals;
            Pair front0, front1, sides0, sides1, back0, back1, centre;
        };
        static constexpr auto space = std::bit_ceil(sizeof(Diagonals)) - sizeof(Diagonals) - sizeof(unsigned);
        std::array<EdgePair, N == equator7.size() ? space / sizeof(EdgePair) : 0> pairs{};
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
            // A rearward normal on the x-axis tests the sign of x.
            // With magnitude at least one its product cannot round a
            // nonzero x to zero, even for subnormal coordinates.
            if (edge.y == 0. && edge.x <= -1.) index += x <= 0.;
            else index += x * edge.x + std::abs(y) * edge.y >= 0;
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
#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
            auto& arc = arcs[a];
            arc.x = {arc.left.x, arc.right.x};
            arc.y = {arc.left.y, arc.right.y};
            // An out-of-range table index supplies a zero byte.
            for (auto& row : arc.direct) row.fill(UINT8_MAX);
            for (unsigned slot = 0; slot < 2; ++slot) {
                const auto plane = pcm_plane(slot == 0 ? i : next);
                for (unsigned byte = 0; byte < sizeof(double); ++byte)
                    arc.direct[plane / 2][(plane % 2) * sizeof(double) + byte] =
                        static_cast<std::uint8_t>(slot * sizeof(double) + byte);
            }
#else
            arcs[a].direct_left[i] = arcs[a].direct_right[next] = 1.;
#endif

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
        if constexpr (N == equator7.size()) {
            const auto mirrored = [](Vector a, Vector b) {
                return a.y == 0. && b.y == 0. && a.x == b.x && a.z == b.z;
            };
            if (!mirrored(base[0], base[1]) || !mirrored(base[3], base[4]) || base[2].y != 0.)
                throw "unexpected PSR polar basis";
            for (auto& sector : sectors) {
                if (sector.count > 2 * sector.pairs.size()) throw "PSR polar sector exceeds projection storage";
                for (unsigned k = 0; k < sector.count; k += 2) {
                    // An odd sector ends with one zero-initialized spare edge.
                    const auto& a = sector.edges[k];
                    const auto& b = sector.edges[k + 1];
                    const auto& x = a.change;
                    const auto& y = b.change;
                    sector.pairs[k / 2] = {
                        {{a.normal.x, b.normal.x}, {a.normal.y, b.normal.y}, {a.normal.z, b.normal.z}},
                        {x[0], x[1]}, {y[0], y[1]}, {x[3], x[4]}, {y[3], y[4]},
                        {x[5], x[6]}, {y[5], y[6]}, {x[2], y[2]}};
                }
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
        } else
#endif
        {
#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
            // Route each complete double to its endpoint. Other lanes
            // receive zero, like the two unit columns in the scalar loop.
            const auto bytes = std::bit_cast<uint8x16_t>(Pair{left_direct, right_direct});
            std::array<Pair, (N + 1) / 2> direct;
            for (unsigned k = 0; k < direct.size(); ++k) {
                const auto indices = std::bit_cast<uint8x16_t>(arc.direct[k]);
                direct[k] = std::bit_cast<Pair>(vqtbl1q_u8(bytes, indices));
            }
#endif
            for (unsigned k = 0; k < N; ++k) {
#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
                gains[k] = direct[pcm_plane(k) / 2][pcm_plane(k) % 2];
#else
                gains[k] = left_direct * arc.direct_left[k] + right_direct * arc.direct_right[k];
#endif
                gains[k] += first * folds[i][k] + second * folds[j][k];
            }
            return gains;
        }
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
#if defined(OOA_PSR_QUAD) && defined(__ARM_NEON)
            const Pair xy = __builtin_elementwise_fma(std::bit_cast<Pair>(arc.x), Pair(p.x),
                                                      std::bit_cast<Pair>(arc.y) * p.y);
            const double a = xy[0], b = xy[1];
            if (least(xy) > interior) {
#else
            const double a = project(arc.left), b = project(arc.right);
            if (a > interior && b > interior) {
#endif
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

#ifdef OOA_PSR_QUAD
    template<class T>
    OOA_PSR_INLINE std::array<T, N> polar_basis(Ray<T> p) const noexcept
        requires (N == equator7.size());

    OOA_PSR_INLINE Gains single_pole(Vector p, const Folds& folds, const Sector& sector) const noexcept
        requires (N == equator7.size());
#endif

    template<class T>
    OOA_PSR_INLINE auto pole(Ray<T> p, const Folds& folds, const auto& selection) const noexcept {
#ifdef OOA_PSR_PAIRED
        constexpr bool strict = std::is_same_v<std::remove_cvref_t<decltype(selection)>, Sector>;
#else
        constexpr bool strict = false;
#endif
        std::array<T, N> gains{}, cap{};
#ifdef OOA_PSR_QUAD
        constexpr bool paired = std::is_same_v<T, double> && N == equator7.size();
        if constexpr (strict && paired) return single_pole(p, folds, selection);
        if constexpr (paired) {
            const auto left_pair = dot(p, pack(base[0], base[3]));
            const auto right_pair = dot(p, pack(base[1], base[4]));
            const auto rear_pair = dot(p, pack(base[5], base[6]));
            cap = {left_pair[0], right_pair[0], dot(base[2], p), left_pair[1], right_pair[1],
                   rear_pair[0], rear_pair[1]};
        } else if constexpr (strict && N == equator7.size()) {
            cap = polar_basis(p);
        } else
#endif
            for (unsigned i = 0; i < N; ++i) cap[i] = dot(base[i], p);
        const auto update = [&](const Diagonal& edge, T distance) {
            for (unsigned i = 0; i < N; ++i) cap[i] += distance * edge.change[i];
        };
        const auto apply = [&](const Diagonal& edge) { update(edge, positive(dot(edge.normal, p))); };
        if constexpr (strict) {
            for (unsigned k = 0; k < selection.count; ++k) {
#ifdef OOA_PSR_QUAD
                if constexpr (N == equator7.size() && !std::is_same_v<T, double>) {
                    // The three normal components and seven corrections fill
                    // five aligned pairs. Broadcast each coefficient to the
                    // rays directly from the lane that holds it.
                    const auto row = std::bit_cast<std::array<Pair, 5>>(selection.edges[k]);
                    const Vector normal{row[0][0], row[0][1], row[1][0]};
                    const T distance = positive(dot(normal, p));
                    for (unsigned i = 0; i < N; ++i)
                        cap[i] += distance * row[(i + 3) / 2][(i + 3) % 2];
                } else
#endif
                    apply(selection.edges[k]);
            }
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

#ifdef OOA_PSR_QUAD
// For one ray, keep the two speakers in each mirrored pair in vector
// lanes throughout the diagonal updates and the sparse fold. Store each
// speaker's own coefficients in ascending input order.
struct PolarProjection7 {
    std::array<Pair, 4> front_rows, side_rows;
    std::array<Pair, 3> back_rows;
    std::array<double, 3> centre_rows;
    Pair base_x, base_z;
    Ray<Pair> base_back;
    double centre_x, centre_z;

    PolarProjection7(const std::array<Vector, 7>& base, const VirtualHull<7>::Folds& f) noexcept
        : front_rows{Pair{f[0][0], f[0][1]}, Pair{f[1][0], f[1][1]}, Pair{f[2][0], f[2][1]}, Pair{f[3][0], f[4][1]}},
          side_rows{Pair{f[0][3], f[1][4]}, Pair{f[2][3], f[2][4]}, Pair{f[3][3], f[4][4]}, Pair{f[5][3], f[6][4]}},
          back_rows{Pair{f[3][5], f[4][6]}, Pair{f[5][5], f[5][6]}, Pair{f[6][5], f[6][6]}},
          centre_rows{f[0][2], f[1][2], f[2][2]},
          base_x{base[0].x, base[3].x}, base_z{base[0].z, base[3].z}, base_back(pack(base[5], base[6])),
          centre_x(base[2].x), centre_z(base[2].z) {}

    OOA_PSR_INLINE VirtualHull<7>::Gains solve(Vector p, const VirtualHull<7>::Sector& sector) const noexcept;
};

alignas(std::bit_ceil(sizeof(PolarProjection7))) inline const PolarProjection7 polar7{virtual7.base, folds7};

template<std::size_t N>
template<class T>
OOA_PSR_INLINE auto VirtualHull<N>::polar_basis(Ray<T> p) const noexcept
    -> std::array<T, N> requires (N == equator7.size()) {
    if (this != &virtual7) {
        std::array<T, N> cap;
        for (unsigned i = 0; i < N; ++i) cap[i] = dot(base[i], p);
        return cap;
    }
    // Reuse the single-ray basis with one ray in each lane. The front,
    // side and centre rows have zero y. Round x before adding z.
    const auto project = [&](double x, double z) {
        const T first = p.x * x;
        return first + p.z * z;
    };
    const T front = project(polar7.base_x[0], polar7.base_z[0]);
    const T sides = project(polar7.base_x[1], polar7.base_z[1]);
    const auto rear = [&](unsigned i) {
        const auto& row = polar7.base_back;
        return dot(Vector{row.x[i], row.y[i], row.z[i]}, p);
    };
    return {front, front, project(polar7.centre_x, polar7.centre_z), sides, sides, rear(0), rear(1)};
}

template<std::size_t N>
OOA_PSR_INLINE auto VirtualHull<N>::single_pole(Vector p, const Folds& folds, const Sector& sector) const noexcept
    -> Gains requires (N == equator7.size()) {
    if (this == &virtual7 && &folds == &folds7) return polar7.solve(p, sector);
    return PolarProjection7{base, folds}.solve(p, sector);
}

OOA_PSR_INLINE inline VirtualHull<7>::Gains PolarProjection7::solve(
    Vector p, const VirtualHull<7>::Sector& sector) const noexcept {
    // In the rear-rooted fan the front and side pairs have identical
    // rows within each pair. Their rows and the centre row have zero y.
    // Round x before adding z, just as the three-term dot product does.
    const Pair x = base_x * p.x;
    const Pair outer = x + base_z * p.z;
    Pair front(outer[0]), sides(outer[1]);
    const double cx = centre_x * p.x;
    double centre = cx + centre_z * p.z;
    Pair back = dot(p, base_back);
    // Apply both corrections to each speaker in diagonal order.
    for (unsigned k = 0; k < (sector.count + 1) / 2; ++k) {
        const auto& pair = sector.pairs[k];
        const auto d = positive(dot(p, pair.normals));
        front += pair.front0 * d[0];
        front += pair.front1 * d[1];
        centre += pair.centre[0] * d[0];
        centre += pair.centre[1] * d[1];
        sides += pair.sides0 * d[0];
        sides += pair.sides1 * d[1];
        back += pair.back0 * d[0];
        back += pair.back1 * d[1];
    }
    Pair f = front[0] * front_rows[0];
    f += front[1] * front_rows[1];
    f += centre * front_rows[2];
    f += sides * front_rows[3];
    double c = front[0] * centre_rows[0];
    c += front[1] * centre_rows[1];
    c += centre * centre_rows[2];
    Pair s = front * side_rows[0];
    s += centre * side_rows[1];
    s += sides * side_rows[2];
    s += back * side_rows[3];
    Pair b = sides * back_rows[0];
    b += back[0] * back_rows[1];
    b += back[1] * back_rows[2];
    return {f[0], f[1], c, s[0], s[1], b[0], b[1]};
}
#endif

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
