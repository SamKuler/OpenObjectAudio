// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/psr.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <span>
#include <stdexcept>

namespace {

using Gains = std::array<double, 6>;
constexpr double rad = std::numbers::pi / 180;
const double near_gain = std::pow(10., -0.4576 / 20);
const double far_gain = std::pow(10., -10. / 20);

template<std::size_t N>
void compare(double azimuth, double elevation, const std::array<double, N>& actual,
             const std::array<double, N>& expected, double tolerance = 2e-12) {
    double length = 0;
    for (double g : expected) length = std::hypot(length, g);
    for (unsigned i = 0; i < expected.size(); ++i) {
        const double target = expected[i] / length;
        if (!(std::abs(actual[i] - target) < tolerance)) {
            std::fprintf(stderr, "(%.12g, %.12g) channel %u got %.16g, expected %.16g\n",
                         azimuth, elevation, i, actual[i], target);
            throw std::runtime_error("PSR gain");
        }
    }
}

void expect(double azimuth, double elevation, Gains expected) {
    compare(azimuth, elevation, ooa::detail::psr_51_gains(azimuth, elevation), expected);
}

void horizontal() {
    // The two equatorial gains are proportional to the sines of the
    // angular distances from the opposite ends of the speaker arc.
    struct Arc {
        int start, end;
        unsigned first, second;
    };
    for (const auto [start, end, i, j] : {
             Arc{-110, -30, 5, 1}, Arc{-30, 0, 1, 2}, Arc{0, 30, 2, 0}, Arc{30, 110, 0, 4}, Arc{110, 250, 4, 5}}) {
        for (double a = start; a <= end; a += 0.5) {
            Gains expected{};
            expected[i] = std::sin((end - a) * rad);
            expected[j] = std::sin((a - start) * rad);
            expect(a > 180 ? a - 360 : a, 0, expected);
        }
    }
}

void virtual_speakers() {
    for (double elevation : {-45., 45.}) {
        expect(45, elevation, {1, 0, 0, 0, 0, 0});
        expect(-45, elevation, {0, 1, 0, 0, 0, 0});
        expect(135, elevation, {0, 0, 0, 0, near_gain, far_gain});
        expect(-135, elevation, {0, 0, 0, 0, far_gain, near_gain});
    }
    for (double elevation : {-90., 90.})
        for (double azimuth : {-180., -127., 0., 45., 180.})
            expect(azimuth, elevation, {1, 1, 0, 0, near_gain + far_gain, near_gain + far_gain});
}

void check_ray(double x, double y, double z, Gains expected) {
    const double a = std::atan2(y, x) / rad;
    const double e = std::atan2(z, std::hypot(x, y)) / rad;
    for (double elevation : {e, -e}) {
        expect(a, elevation, expected);
        expect(-a, elevation, {expected[1], expected[0], expected[2], 0, expected[5], expected[4]});
    }
}

void triangular_faces() {
    // Construct rays as weighted physical and virtual speaker directions.
    const double x = std::cos(110 * rad), y = std::sin(110 * rad), h = std::sin(45 * rad);
    check_ray(3 + 2 * std::cos(30 * rad) + .5, 1.5, h, {3, 0, 3, 0, 0, 0}); // C L front-left
    check_ray(3 + 1.5, .5, 3 * h, {2, 1, 3, 0, 0, 0}); // C and both front virtual speakers
    check_ray(2 * std::cos(30 * rad) + 3 * x + .5, 1.5 + 3 * y, h, {3, 0, 0, 0, 3, 0}); // L Ls front-left
    check_ray(2 * x - 1, 2 * y + 2, 4 * h, {1, 0, 0, 0, 2 + 3 * near_gain, 3 * far_gain}); // Ls and left pair
}

void quadrilateral(bool rear, double row_a, double row_b) {
    // The rear and polar patches each have two parallel rows. At fixed
    // row totals, lateral position constrains the two left gains:
    // width * left_a + 0.5 * left_b = s. The two extreme solutions
    // (one zero gain each) are the two triangle contributions.
    const double width = rear ? std::sin(110 * rad) : .5;
    const double x = (rear ? std::cos(110 * rad) : .5) * row_a - .5 * row_b;
    const double z = (rear ? row_b : row_a + row_b) * std::sin(45 * rad);
    const double span = width * row_a + .5 * row_b;
    const auto sample = [&](double s) {
        const double lo = std::max(0., 2 * (s - width * row_a));
        const double hi = std::min(row_b, 2 * s);
        const double bl = .5 * (lo + hi), br = row_b - bl;
        const double al = (s - .5 * bl) / width, ar = row_a - al;
        const double ls = near_gain * bl + far_gain * br, rs = far_gain * bl + near_gain * br;
        const Gains expected = rear ? Gains{0, 0, 0, 0, al + ls, ar + rs} : Gains{al, ar, 0, 0, ls, rs};
        check_ray(x, 2 * s - span, z, expected);
    };
    for (double s : {0., .13 * span, .5 * span, .79 * span, span}) sample(s);
    // Near a diagonal, roundoff can admit triangles on both sides. The
    // solution from the other diagonal split must retain its full weight.
    for (double diagonal : {width * row_a, .5 * row_b})
        for (int i = -12; i <= 12; ++i) sample(diagonal + i * 1e-13 * span);
}

using ooa::detail::PsrLayout;
using AutoGains = std::array<double, 12>;

struct Speaker {
    double azimuth;
    unsigned channel;
};

std::span<const Speaker> equator(PsrLayout layout) {
    static constexpr Speaker five[]{{-110, 5}, {-30, 1}, {0, 2}, {30, 0}, {110, 4}};
    static constexpr Speaker seven[]{{-135, 7}, {-90, 5}, {-30, 1}, {0, 2}, {30, 0}, {90, 4}, {135, 6}};
    if (layout == PsrLayout::surround_5_1_4) return five;
    return seven;
}

// Equatorial unit vector in the basis of its two neighbours. Keep the
// sine-law denominator: it affects the relative level of the three rays.
AutoGains horizontal(PsrLayout layout, double a) {
    const auto speakers = equator(layout);
    if (a < speakers.front().azimuth) a += 360;
    for (unsigned i = 0; i < speakers.size(); ++i) {
        const auto [start, first] = speakers[i];
        const auto [next, second] = speakers[(i + 1) % speakers.size()];
        const double end = next > start ? next : next + 360;
        if (a > end) continue;
        AutoGains gains{};
        const double den = std::sin((end - start) * rad);
        gains[first] = std::sin((end - a) * rad) / den;
        gains[second] = std::sin((a - start) * rad) / den;
        return gains;
    }
    throw std::runtime_error("equatorial arc");
}

AutoGains virtual_fold(PsrLayout layout, double a) {
    const auto left = horizontal(layout, a + 45), right = horizontal(layout, a - 45);
    const double k = std::pow(10., -3. / 20);
    auto g = horizontal(layout, a);
    for (unsigned i = 0; i < g.size(); ++i) g[i] = std::hypot(g[i], k * left[i], k * right[i]);
    return g;
}

void automatic_rings(PsrLayout layout) {
    for (int a = -180; a <= 180; ++a)
        compare(a, 0, psr_gains(layout, a, 0), horizontal(layout, a));
    for (const auto [a, channel] : equator(layout)) {
        auto g = virtual_fold(layout, a);
        compare(a, -45, psr_gains(layout, a, -45), g);
        if (layout == PsrLayout::surround_7_1) compare(a, 45, psr_gains(layout, a, 45), g);
        // The midpoint of the vertical arc gets equal direct and folded amplitudes.
        g[channel] += 1;
        compare(a, -22.5, psr_gains(layout, a, -22.5), g);
    }
    if (layout == PsrLayout::surround_7_1) return;
    const unsigned first = layout == PsrLayout::surround_5_1_4 ? 6 : 8;
    const double heights[]{30, -30, 135, -135};
    for (unsigned i = 0; i < 4; ++i) {
        AutoGains expected{};
        expected[first + i] = 1;
        compare(heights[i], 30, psr_gains(layout, heights[i], 30), expected);
    }
    // Equal left/right gains and zero front/back moment at the zenith.
    AutoGains zenith{};
    zenith[first] = zenith[first + 1] = -std::cos(135 * rad);
    zenith[first + 2] = zenith[first + 3] = std::cos(30 * rad);
    compare(0, 90, psr_gains(layout, 0, 90), zenith);
}

void virtual_pole(PsrLayout layout) {
    AutoGains expected{};
    const auto add = [&](double azimuth, double weight) {
        const auto g = virtual_fold(layout, azimuth);
        for (unsigned i = 0; i < g.size(); ++i) expected[i] += weight * g[i];
    };
    // A triangle enclosing the pole has one front and two side/rear
    // vertices. Their horizontal moments cancel when the weights are
    // proportional to the sines of the opposite arcs. Multiplicities
    // count complete triangulations sharing this central triangle.
    const auto triangles = [&](double right, double left, std::array<int, 3> multiplicities) {
        double front = -30;
        for (int copies : multiplicities) {
            const double r = std::sin((left - front) * rad), l = std::sin((front - right) * rad);
            const double f = std::sin((360 + right - left) * rad), scale = copies / (r + l + f);
            add(right, r * scale);
            add(left, l * scale);
            add(front, f * scale);
            front += 30;
        }
    };
    if (layout == PsrLayout::surround_5_1_4) {
        triangles(-110, 110, {2, 1, 2});
    } else {
        triangles(-135, 90, {2, 2, 5});
        triangles(-135, 135, {5, 4, 5});
        triangles(-90, 135, {5, 2, 2});
        // Ten remaining triangulations cross the pole along the ±90° diagonal.
        add(90, 5);
        add(-90, 5);
    }
    for (double a : {-180., -90., 0., 90., 180.}) {
        compare(a, -90, psr_gains(layout, a, -90), expected);
        compare(a, -90 + 1e-7, psr_gains(layout, a, -90 + 1e-7), expected, 1e-8);
        if (layout == PsrLayout::surround_7_1) compare(a, 90, psr_gains(layout, a, 90), expected);
    }
}

void virtual_cap(PsrLayout layout) {
    // Intersect rays with the ring plane. Off the diagonals, each
    // triangulation contains exactly one triangle covering the point.
    // Its three gains are proportional to the opposite subtriangle areas.
    struct Point { double x, y; };
    const auto area = [](Point a, Point b, Point c) {
        return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    };
    const auto speakers = equator(layout);
    const auto vertex = [&](unsigned i) {
        const auto az = speakers[i].azimuth * rad;
        return Point{std::cos(az), std::sin(az)};
    };
    for (double az : {-173., -127., -62., 11., 49., 98., 156.}) {
        for (double el : {-72., -81.}) {
            const Point p{std::cos(az * rad) / std::tan(-el * rad), std::sin(az * rad) / std::tan(-el * rad)};
            AutoGains expected{};
            for (unsigned i = 0; i < speakers.size(); ++i)
                for (unsigned j = i + 1; j < speakers.size(); ++j)
                    for (unsigned k = j + 1; k < speakers.size(); ++k) {
                        const auto a = vertex(i), b = vertex(j), c = vertex(k);
                        const double u = area(p, b, c), v = area(a, p, c), w = area(a, b, p);
                        if (std::min({u, v, w}) < 0) continue;
                        constexpr unsigned ways[]{1, 1, 2, 5, 14};
                        const auto copies = ways[j - i - 1] * ways[k - j - 1] * ways[speakers.size() + i - k - 1];
                        const auto add = [&](unsigned index, double weight) {
                            const auto fold = virtual_fold(layout, speakers[index].azimuth);
                            for (unsigned n = 0; n < fold.size(); ++n)
                                expected[n] += fold[n] * weight * copies / area(a, b, c);
                        };
                        add(i, u);
                        add(j, v);
                        add(k, w);
                    }
            compare(az, el, psr_gains(layout, az, el), expected);
        }
    }
}

// At zero height the two direct terms reach the endpoints unchanged.
// Check the raw amplitudes before normalization, including the cutoff.
template<std::size_t N>
void side_endpoints(const ooa::detail::psr::VirtualHull<N>& hull, const auto& folds) {
    using namespace ooa::detail::psr;
    for (const auto& arc : hull.arcs) {
        const auto check = [&](double l, double r) {
            std::array<double, N> expected{};
            if (l > epsilon) expected[arc.i] = l;
            if (r > epsilon) expected[arc.j] = r;
            if (hull.side(folds, arc, 0., l, r) != expected)
                throw std::runtime_error("virtual arc changed a direct amplitude");
        };
        check(std::numbers::pi / 8, std::numbers::sqrt2 / 4);
        check(epsilon, std::nextafter(epsilon, 1.));
    }
}

#ifdef OOA_PSR_PAIRED
// The spoke at 90 degrees belongs to the arc towards the rear, on
// both sides of the listener. Check the closest representable rays.
void lateral_sectors() {
    using namespace ooa::detail::psr;
    const auto step = std::nextafter(0., 1.);
    for (double x : {-step, -0., 0., step}) {
        if (virtual7.sector_for(x, 1.) != (x > 0. ? 4 : 5) ||
            virtual7.sector_for(x, -1.) != (x > 0. ? 1 : 0))
            throw std::runtime_error("virtual arc changed at the lateral spoke");
    }
}
#endif

// Just above the virtual rim, the full polar solve can still clip small
// contributions. Compare the point path with that solve across every arc.
void polar_points(PsrLayout layout, const auto& hull, const auto& ring, const auto& folds) {
    using namespace ooa::detail::psr;
    for (const auto& arc : hull.arcs) {
        const auto a = ring[arc.i], b = ring[arc.j];
        for (double l : {0., .125, .375}) {
            const double r = .5 - l;
            for (double lift : {1.25 * epsilon, .25}) {
                const Vector p{a.x * l + b.x * r, a.y * l + b.y * r, .5 + lift};
                const auto full = normalized<12>(hull.pole(p, folds, hull.diagonals));
                const auto point = psr_gains(layout, Vector{p.x, p.y, -p.z});
                for (unsigned k = 0; k < point.size(); ++k)
                    if (!(std::abs(point[k] - full[k]) < 1e-14))
                        throw std::runtime_error("polar point changed folded gains");
            }
        }
    }
}

#ifdef OOA_PSR_QUAD
// Distinct weights expose any exchanged rows even when the physical
// left and right coefficients happen to be equal.
void polar_fold_order() {
    using namespace ooa::detail::psr;
    auto weighted = folds7;
    for (unsigned i = 0; i < weighted.size(); ++i)
        for (unsigned k = 0; k < weighted[i].size(); ++k)
            weighted[i][k] *= 1. + (i * weighted.size() + k) / 64.;

    for (const auto& arc : virtual7.arcs) {
        const auto a = equator7[arc.i], b = equator7[arc.j];
        for (double l : {.125, .5, .75}) {
            const auto r = .875 - l;
            const Vector p{a.x * l + b.x * r, a.y * l + b.y * r, 1.};
            const auto compare_fold = [&](const auto& matrix) {
                if (virtual7.pan<true>(p, matrix) != virtual7.pole(p, matrix, virtual7.diagonals))
                    throw std::runtime_error("single-ray polar fold changed the ordered amplitudes");
            };
            compare_fold(folds7);
            compare_fold(weighted);
        }
    }
}
#endif

void cap_edges(PsrLayout layout) {
    // Cross every diagonal and perimeter edge of the virtual cap in both
    // coordinates, including the boundary to the vertical quadrilaterals.
    const auto speakers = equator(layout);
    for (const auto a : speakers) {
        for (const auto b : speakers) {
            if (a.channel == b.channel) continue;
            const double x = std::cos(a.azimuth * rad) + .7 * std::cos(b.azimuth * rad);
            const double y = std::sin(a.azimuth * rad) + .7 * std::sin(b.azimuth * rad);
            const double az = std::atan2(y, x) / rad, el = -std::atan2(1.7, std::hypot(x, y)) / rad;
            auto g = psr_gains(layout, az, el);
            for (double d : {-1e-8, 1e-8}) {
                compare(az + d, el, psr_gains(layout, az + d, el), g, 1e-8);
                compare(az, el + d, psr_gains(layout, az, el + d), g, 1e-8);
            }
            for (unsigned i = 0; i < g.size(); i += 2)
                if (i != 2) std::swap(g[i], g[i + 1]);
            compare(-az, el, psr_gains(layout, -az, el), g);
        }
    }
}

} // namespace

int main() {
    try {
        horizontal();
        virtual_speakers();
        using namespace ooa::detail::psr;
        side_endpoints(virtual5, folds5);
        side_endpoints(virtual7, folds7);
#ifdef OOA_PSR_PAIRED
        lateral_sectors();
#endif
        polar_points(PsrLayout::surround_5_1_4, virtual5, equator5, folds5);
        polar_points(PsrLayout::surround_7_1_4, virtual7, equator7, folds7);
#ifdef OOA_PSR_QUAD
        polar_fold_order();
#endif
        triangular_faces();
        for (bool rear : {false, true}) {
            quadrilateral(rear, 1, 3);
            quadrilateral(rear, 2, 1);
            quadrilateral(rear, 1, rear ? 2 * std::sin(110 * rad) : 1);
        }
        for (auto layout : {PsrLayout::surround_7_1, PsrLayout::surround_5_1_4, PsrLayout::surround_7_1_4}) {
            automatic_rings(layout);
            virtual_pole(layout);
            virtual_cap(layout);
            cap_edges(layout);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
