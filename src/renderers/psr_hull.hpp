// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <type_traits>

namespace ooa::detail::psr {

// Clang can keep the intermediate gains in the ray consumer and contract
// both dense and indexed accumulation alike. GCC on arm64 contracts only
// the dense loop at -O3, so keep that loop for every ray there.
//
// With SSE2 double precision and no FMA, neither compiler can contract
// either loop, and both accumulate the same gains in the same order. GCC
// then gets the same forced inlining and indexed accumulation as Clang.
// GCC has no statement-level form, so OOA_PSR_INLINE_CALL is empty there.
// MSVC is opt-in until its output is compared with the dense loop.
#if defined(__OPTIMIZE__) && !defined(__OPTIMIZE_SIZE__) && defined(__GNUC__) && \
    defined(__x86_64__) && defined(__SSE2_MATH__) && !defined(__FMA__) && !defined(__FMA4__) && \
    !defined(__FP_FAST_FMA) && !defined(FP_FAST_FMA)
#define OOA_PSR_PAIRED
#endif

#if defined(__OPTIMIZE__) && !defined(__OPTIMIZE_SIZE__) && __has_cpp_attribute(clang::always_inline)
#define OOA_PSR_INLINE [[clang::always_inline]]
#define OOA_PSR_INLINE_CALL [[clang::always_inline]]
inline constexpr bool sparse_triangles = true;
#if defined(__aarch64__) && defined(FP_FAST_FMA) && __has_builtin(__builtin_elementwise_fma) && \
    __has_builtin(__builtin_reduce_min) && __has_builtin(__builtin_reduce_max) && \
    ((__has_builtin(__builtin_elementwise_minnum) && __has_builtin(__builtin_elementwise_maxnum)) || \
     (__has_builtin(__builtin_elementwise_min) && __has_builtin(__builtin_elementwise_max)))
#define OOA_PSR_PAIRED
#endif
#elif defined(OOA_PSR_PAIRED) && __has_cpp_attribute(gnu::always_inline)
#define OOA_PSR_INLINE [[gnu::always_inline]]
#define OOA_PSR_INLINE_CALL
inline constexpr bool sparse_triangles = true;
#elif defined(OOA_PSR_MSVC_FORCEINLINE) && defined(_MSC_VER) && !defined(__clang__) && \
    (defined(_M_X64) || defined(_M_IX86)) && !defined(__AVX2__) && __has_cpp_attribute(msvc::forceinline)
#define OOA_PSR_INLINE [[msvc::forceinline]]
#if __has_cpp_attribute(msvc::forceinline_calls)
#define OOA_PSR_INLINE_CALL [[msvc::forceinline_calls]]
#else
#define OOA_PSR_INLINE_CALL
#endif
inline constexpr bool sparse_triangles = true;
#else
#define OOA_PSR_INLINE
#define OOA_PSR_INLINE_CALL
inline constexpr bool sparse_triangles = false;
#endif

// Axes are front, left, up. Reflect the lower hemisphere into the upper
// one before solving. The equator follows OOA channel order, omitting LFE.
template<class T>
struct Ray {
    T x, y, z;
};

using Vector = Ray<double>;

template<class T>
inline constexpr unsigned lanes = sizeof(T) / sizeof(double);

inline double positive(double value) noexcept { return std::max(0., value); }
inline double minimum(double a, double b) noexcept { return std::min(a, b); }

// Nearby centres can share a face lookup when all rays stay in
// its strict interior. Each lane keeps its own power sum.
#ifdef OOA_PSR_PAIRED
#ifdef FP_FAST_FMA
using Pair = double __attribute__((ext_vector_type(2)));
// arm64 Clang lowers four doubles to two native vectors. The lanes
// share one face lookup and keep independent full-precision sums.
#define OOA_PSR_QUAD
using Quad = double __attribute__((ext_vector_type(4)));
template<class T>
inline double least(T v) noexcept { return __builtin_reduce_min(v); }
template<class T>
inline double greatest(T v) noexcept { return __builtin_reduce_max(v); }
#if __has_builtin(__builtin_elementwise_minnum) && __has_builtin(__builtin_elementwise_maxnum)
template<class T>
inline T positive(T value) noexcept { return __builtin_elementwise_maxnum(T{}, value); }
template<class T>
inline T minimum(T a, T b) noexcept { return __builtin_elementwise_minnum(a, b); }
#else
template<class T>
inline T positive(T value) noexcept { return __builtin_elementwise_max(T{}, value); }
template<class T>
inline T minimum(T a, T b) noexcept { return __builtin_elementwise_min(a, b); }
#endif
#else
// GCC and Clang share these two-double operators on SSE2. As in the
// scalar solver, no multiplication is contracted into its following add.
using Pair = double __attribute__((vector_size(16)));
inline Pair positive(Pair v) noexcept { return v > 0. ? v : Pair{}; }
inline Pair minimum(Pair a, Pair b) noexcept { return a < b ? a : b; }
inline double least(Pair v) noexcept { return std::min(v[0], v[1]); }
inline double greatest(Pair v) noexcept { return std::max(v[0], v[1]); }
#endif
template<class T>
inline T magnitude(T v) noexcept {
    for (unsigned i = 0; i < lanes<T>; ++i) v[i] = std::abs(v[i]);
    return v;
}

template<class T = Pair, class... Points>
inline Ray<T> pack(Points... p) noexcept {
    return {T{p.x...}, T{p.y...}, T{p.z...}};
}
#endif

inline constexpr double h = std::numbers::sqrt2 / 2;
inline constexpr Vector left{std::numbers::sqrt3 / 2, .5, 0}, right{left.x, -.5, 0}, centre{1, 0, 0};
inline constexpr Vector surround{-.3420201433256687, .9396926207859084, 0}; // +110 degrees
inline constexpr std::array equator5{left, right, centre, surround, Vector{surround.x, -surround.y, 0}};
inline constexpr std::array equator7{left, right, centre, Vector{0, 1, 0}, Vector{0, -1, 0},
                                    Vector{-h, h, 0}, Vector{-h, -h, 0}};

inline Vector direction(double azimuth_deg, double elevation_deg) noexcept {
    const double a = azimuth_deg * std::numbers::pi / 180, e = elevation_deg * std::numbers::pi / 180;
    return {std::cos(e) * std::cos(a), std::cos(e) * std::sin(a), std::sin(e)};
}

template<class T>
constexpr Ray<T> cross(Ray<T> a, Ray<T> b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

template<class T>
constexpr T dot(Vector a, Ray<T> b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

template<std::size_t N, std::size_t M>
constexpr auto hemisphere(const std::array<Vector, N>& equator, const std::array<Vector, M>& upper) noexcept {
    std::array<Vector, N + M> points{};
    for (unsigned i = 0; i < N; ++i) points[i] = equator[i];
    for (unsigned i = 0; i < M; ++i) points[N + i] = upper[i];
    return points;
}

// The panners only carry full-band gains. Insert the LFE slot at the
// PCM boundary, after any per-ray power calculations.
constexpr unsigned pcm_plane(unsigned i) noexcept {
    return i < 3 ? i : i + 1;
}

// Keep the inverse and channel indices together in one aligned block.
// A power-of-two stride lets the ray loop index this table with a shift.
struct alignas(128) Triangle {
    std::array<unsigned, 3> vertices;
    std::array<std::uint8_t, 3> pcm_planes{}; // Ascending output planes of a sole triangle.
    bool sole_triangle; // Exactly three speakers on this supporting plane.
    std::array<Vector, 3> inverse;
    // Full-band indices in ascending speaker order. Each diagonal split
    // of a quadrilateral omits one slot.
    std::array<std::uint8_t, 4> speakers{};
    std::uint8_t missing{};

    template<class T>
    OOA_PSR_INLINE constexpr auto expand(std::array<T, 3> gains) const noexcept {
        // Triangle rows descend by speaker, while face slots ascend.
        // Each interior slot selects between two neighbouring rows.
        return std::array{missing == 0 ? T{} : gains[2],
                          missing == 1 ? T{} : (missing == 0 ? gains[2] : gains[1]),
                          missing == 2 ? T{} : (missing == 3 ? gains[0] : gains[1]),
                          missing == 3 ? T{} : gains[0]};
    }

    OOA_PSR_INLINE constexpr auto solve(auto p) const noexcept {
        return std::array{dot(inverse[0], p), dot(inverse[1], p), dot(inverse[2], p)};
    }
};

inline constexpr double epsilon = 1e-12;

// A moving grid ray often stays in the same triangle, pair of diagonal
// splits or virtual arc. Indices only suggest where to try the new ray.
struct RayHint {
    std::uint8_t first{}, second{};
};

// Stay clear of all neighbours' tolerance bands. For these hulls the
// gap 1 - n.s of a speaker off a supporting plane is between 1/8 and 4.
// Three gains at -epsilon can cover at most 12*epsilon of gap. Opposite
// sides of a quad diagonal have inverse gain ratios below 2.
inline constexpr double interior = 128 * epsilon;

inline bool inside(const std::array<double, 3>& g) noexcept {
    return g[0] > interior && g[1] > interior && g[2] > interior;
}

#ifdef OOA_PSR_PAIRED
template<class T>
inline bool inside(const std::array<T, 3>& g) noexcept {
    return least(minimum(minimum(g[0], g[1]), g[2])) > interior;
}
#endif

template<std::size_t Vertices, std::size_t Faces>
struct Hull {
    std::array<Triangle, Faces> triangles{};
#ifdef OOA_PSR_PAIRED
    // At z=1 the heights project to (fx, ±fy) and (rx, ±ry). Edges
    // to equatorial speakers extend along their horizontal directions.
    // Test these boundaries in homogeneous coordinates to avoid a divide.
    struct Regions {
        double fx, fy, rx, ry;
        double front_slope, side_slope, back_slope, rim_slope, diagonal_slope;

        // These four boundary bits also select the equatorial arc at z=0.
        static constexpr int side_bit = 0, front_bit = 3, back_bit = 4, left_bit = 6;

        template<class T, class Pack>
        OOA_PSR_INLINE constexpr auto project(Ray<T> p, T side, Pack pack) const noexcept {
            const auto [x, y, z] = p;
            const T span = side - T(fy) * z;
            const T aft = T(rx) * z - x;
            const T back = T(back_slope) * aft;
            // Fold left/right to identify the supporting face. Use
            // signed y for both diagonals of the rear or polar quad.
            const T split = aft > 0 ? back - T(ry) * z : T(diagonal_slope) * (x - T(fx) * z) + T(fy) * z;
            // A height speaker on the same azimuth as its base speaker
            // gives a radial edge. The front projection can differ by one
            // rounding step. The selected face still needs an interior hit.
            const double offset = fx - front_slope * fy;
            // Include the radial line so its intersection with the rear
            // boundary at the pole retains the overhead face.
            const auto past_front = -epsilon < offset && offset < epsilon
                                      ? x <= T(front_slope) * side : x < T(fx) * z + T(front_slope) * span;
            const T rear_edge = ry == -back_slope * rx ? -T(back_slope) * x : T(ry) * z + back;
            const T side_edge = side_slope == 0. ? T(fx) * z : T(fx) * z + T(side_slope) * (span < 0 ? T{} : span);
            return pack(x > side_edge, aft > 0, span > 0, past_front, side > rear_edge,
                        span > T(rim_slope) * (x - T(fx) * z), y > 0, y > -split, y < split);
        }

        template<class T = double>
        OOA_PSR_INLINE constexpr auto key(Ray<T> p) const noexcept {
            return project(p, p.y < 0 ? -p.y : p.y, [](auto... signs) {
                const auto bits = std::array{signs...};
                const auto bit = [&](unsigned shift) {
                    if constexpr (std::is_same_v<T, double>) return static_cast<unsigned>(bits[shift]) << shift;
                    else return bits[shift] & (1 << shift);
                };
                return bit(side_bit) | bit(1) | bit(2) | bit(front_bit) | bit(back_bit) | bit(5) |
                       bit(left_bit) | bit(7) | bit(8);
            });
        }
    } regions{};
    std::array<RayHint, 1 << 9> seeds{};

    template<class T>
    RayHint seed(Ray<T> p) const noexcept {
        return seed(Vector{p.x[0], p.y[0], p.z[0]});
    }

    OOA_PSR_INLINE RayHint seed(Vector p) const noexcept { return seeds[regions.key(p)]; }

    consteval void index_faces(const std::array<Vector, Vertices>& speakers) {
        // Each hull has four heights after its equatorial speakers.
        constexpr auto ring = Vertices - 4;
        const auto front = speakers[ring], rear = speakers[ring + 2];
        const auto side = speakers[3], back = speakers[ring - 2];
        const double fx = front.x / front.z, fy = front.y / front.z;
        const double rx = rear.x / rear.z, ry = rear.y / rear.z;
        regions = {fx, fy, rx, ry, speakers[0].x / speakers[0].y, side.x / side.y,
                   -back.y / back.x, (fy - ry) / (fx - rx), (fy + ry) / (fx - rx)};

        // Use the octahedral grid only to identify a candidate for
        // each region. A miss or an edge still takes the ordered search.
        constexpr unsigned width = 64;
        const auto* faces = triangles.data();
        for (unsigned i = 0; i < width; ++i) {
            for (unsigned j = 0; j < width; ++j) {
                const double x = i + j + 1. - width, y = static_cast<double>(i) - j;
                const Vector p{x, y, width - (x < 0 ? -x : x) - (y < 0 ? -y : y)};
                RayHint slot{Faces, Faces};
                for (std::uint8_t index = 0; index < Faces; ++index) {
                    const auto& tri = faces[index];
                    const auto* rows = tri.inverse.data();
                    if (dot(rows[0], p) <= interior || dot(rows[1], p) <= interior ||
                        dot(rows[2], p) <= interior) continue;
                    if (slot.first == Faces) slot.first = index;
                    if (tri.sole_triangle || slot.first != index) {
                        slot.second = index;
                        seeds[regions.key(p)] = slot;
                        break;
                    }
                }
            }
        }
    }
#endif

    OOA_PSR_INLINE bool try_face(Vector p, RayHint hint, auto single, auto pair) const noexcept {
        if (hint.first >= Faces || hint.second >= Faces) return false;
        const auto& a = triangles[hint.first];
        const auto g = a.solve(p);
        if (!inside(g)) return false;
        if (a.sole_triangle) {
            single(a, g);
        } else {
            if (hint.first == hint.second) return false;
            const auto& b = triangles[hint.second];
            const auto f = b.solve(p);
            if (!inside(f)) return false;
            pair(a, g, b, f);
        }
        return true;
    }

    // ETSI TS 103 584 §6.5.3. On a quadrilateral the ray can meet both
    // diagonal splits. An edge and any triangle containing it represent
    // one solution, even when their third gains straddle the tolerance.
    OOA_PSR_INLINE std::array<double, Vertices> pan(Vector p, RayHint* hint = nullptr) const noexcept {
        std::array<double, Vertices> gains{};
        const auto store = [&](const auto& a, const auto& g) {
            for (unsigned i = 0; i < 3; ++i) gains[a.vertices[i]] = g[i];
        };
        const auto combine = [&](const auto& a, const auto& g, const auto& b, const auto& f) {
            store(a, g);
            for (unsigned i = 0; i < 3; ++i) gains[b.vertices[i]] += f[i];
        };
        if (hint && try_face(p, *hint, store, combine)) return gains;

        // On a miss or near any edge, keep the canonical search order.
        unsigned first = 0;
        for (std::uint8_t index = 0; index < Faces; ++index) {
            const auto& triangle = triangles[index];
            const auto& v = triangle.vertices;
            const auto g = triangle.solve(p);
            if (g[0] < -epsilon || g[1] < -epsilon || g[2] < -epsilon) continue;
            if (!first && triangle.sole_triangle && g[0] > epsilon && g[1] > epsilon && g[2] > epsilon) {
                for (unsigned i = 0; i < 3; ++i) gains[v[i]] = g[i];
                if (hint) *hint = {index, index};
                return gains;
            }
            unsigned active = 0;
            for (unsigned i = 0; i < 3; ++i)
                if (g[i] > epsilon) active |= 1u << v[i];
            const unsigned shared = active & first;
            if (first && (shared == first || shared == active)) continue;
            for (unsigned i = 0; i < 3; ++i)
                if (g[i] > epsilon) gains[v[i]] += g[i];
            if (first) {
                if (hint) hint->second = index;
                break;
            }
            if (hint) *hint = {index, index};
            first = active;
        }
        // The mean's divisor cancels in final normalization.
        return gains;
    }
};

// §6.3.5. The sum of the rows of [a b c]^-1 is the plane normal
// scaled to n.a = n.b = n.c = 1. Keep all triangles of a supporting
// plane, including overlapping triangles on a coplanar speaker ring.
template<std::size_t Faces, std::size_t N>
consteval auto make_hull(const std::array<Vector, N>& speakers) {
    Hull<N, Faces> result;
    unsigned count = 0;
    for (unsigned i = 0; i < N; ++i) {
        for (unsigned j = 0; j < i; ++j) {
            for (unsigned k = 0; k < j; ++k) {
                const auto a = speakers[i], b = speakers[j], c = speakers[k];
                std::array rows{cross(b, c), cross(c, a), cross(a, b)};
                const double det = dot(a, rows[0]);
                if (det >= -epsilon && det <= epsilon) continue;
                Vector normal{};
                for (auto& row : rows) {
                    normal.x += row.x /= det;
                    normal.y += row.y /= det;
                    normal.z += row.z /= det;
                }
                bool face = true;
                unsigned coplanar = 0;
                std::array<std::uint8_t, N> plane{};
                for (unsigned v = 0; v < N; ++v) {
                    const double projection = dot(normal, speakers[v]);
                    if (projection > 1 + epsilon) {
                        face = false;
                        break;
                    }
                    if (projection >= 1 - epsilon) plane[coplanar++] = static_cast<std::uint8_t>(v);
                }
                if (!face) continue;
                auto& triangle = result.triangles[count++];
                triangle = {{i, j, k}, {}, coplanar == 3, rows};
                if (coplanar != 3 && coplanar != 4) throw "unexpected PSR supporting plane";
                for (std::uint8_t slot = 0; slot < coplanar; ++slot) {
                    triangle.speakers[slot] = plane[slot];
                    if (triangle.sole_triangle)
                        triangle.pcm_planes[slot] = static_cast<std::uint8_t>(pcm_plane(plane[slot]));
                    if (plane[slot] != i && plane[slot] != j && plane[slot] != k) triangle.missing = slot;
                }
            }
        }
    }
    if (count != Faces) throw "unexpected PSR hull topology";
#ifdef OOA_PSR_PAIRED
    result.index_faces(speakers);
#endif
    return result;
}

template<std::size_t Channels, std::size_t N, class Plane = decltype(&pcm_plane)>
inline auto normalized(const std::array<double, N>& gains, Plane plane = pcm_plane) noexcept {
    double power = 0;
    for (const auto g : gains) power += g * g;
    const double scale = 1 / std::sqrt(power);
    std::array<double, Channels> out{};
    for (unsigned i = 0; i < N; ++i) out[plane(i)] = gains[i] * scale;
    return out;
}

} // namespace ooa::detail::psr
