// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/psr_motion.hpp"

#include <cstdio>
#include <limits>
#include <stdexcept>

namespace {

using ooa::detail::PsrLayout;
using Layout = std::optional<PsrLayout>;
using Power = std::array<double, 12>;

Power point(Layout layout, double az, double el) {
    Power result{};
    const auto square = [&](const auto& gains) {
        for (unsigned i = 0; i < gains.size(); ++i) result[i] = gains[i] * gains[i];
    };
    if (layout) square(psr_gains(*layout, az, el));
    else square(ooa::detail::psr_51_gains(az, el));
    return result;
}

void check(const char* test, const Power& actual, const Power& expected) {
    for (unsigned i = 0; i < actual.size(); ++i) {
        if (!(std::abs(actual[i] - expected[i]) < 2e-12)) {
            std::fprintf(stderr, "%s plane %u got %.16g, expected %.16g\n", test, i, actual[i], expected[i]);
            throw std::runtime_error("PSR extent power");
        }
    }
}

void distance(Layout layout, unsigned full_band) {
    const auto render = [&](double r, double aux, double width = 0, double height = 0) {
        return ooa::detail::psr_extent_power(layout, 0, 0, true, {0, 1, width, height}, {0, 1, r, aux});
    };
    Power uniform{}, near{}, span{};
    for (unsigned i = 0; i <= full_band; ++i) {
        if (i == 3) continue;
        uniform[i] = 1. / full_band;
        near[i] = .5 * uniform[i] + (i == 2 ? .5 : 0.);
        span[i] = .5 * near[i] + (i == 2 ? .125 : 0.);
    }
    check("at listener", render(0, 0, 120, 42).power, uniform);
    check("inside", render(.5, .5).power, near);
    check("near to far", render(.5, 2).power, span);
    check("far to near", render(2, .5).power, span);

    // A finite source amplitude can be as large as its distance. Factoring
    // out the nearer distance keeps both far endpoint powers representable.
    const double far = std::numeric_limits<double>::max();
    const auto scaled = render(far, far / 2);
    if (scaled.scale_radius != far / 2) throw std::runtime_error("far attenuation");
    check("two far radii", scaled.power, {0, 0, .625});

    for (double el : {-80., -24., 0., 13., 71.}) {
        const auto p = ooa::detail::psr_extent_power(layout, -43, el, false, {}, {0, 1, 2, 2});
        if (p.scale_radius != 2 || p.power != point(layout, -43, el))
            throw std::runtime_error("single distant point");
    }
}

void angular(Layout layout) {
    const auto render = [&](double az, double el, bool arc, double w, double h) {
        return ooa::detail::psr_extent_power(layout, az, el, arc, {0, 1, w, h}, {}).power;
    };
    // Mirror symmetry of the two horizontal speaker arcs. The samples at
    // 7.5° and 22.5° exchange the power of the centre and the left speaker.
    for (bool arc : {false, true}) {
        check("horizontal", render(0, 0, arc, 60, 0), {.25, .25, .5});
        const double a = std::sin(.75 * std::numbers::pi / 180);
        const double b = std::sin(29.25 * std::numbers::pi / 180);
        const double side = .5 * a * a / (a * a + b * b);
        check("smallest coded width", render(0, 0, arc, 3, 0), {side, side, 1 - 2 * side});
        check("full turn", render(21, 19, arc, 360, 48), render(-95, 19, arc, 360, 48));

        // At 354°, blend the 22 full cells and two 12° edge cells
        // with a complete turn. Evaluate both sides independently.
        for (double el : {-37., 61.}) {
            Power combined{};
            const auto add = [&](double az, double weight) {
                const auto p = render(az, el, arc, 0, 354);
                for (unsigned i = 0; i < p.size(); ++i) combined[i] += weight * p[i];
            };
            for (int j = -12; j < 12; ++j) add((j + .5) * 15, .8 / 24);
            for (int j = -11; j < 11; ++j) add(39 + (j + .5) * 15, .2 * 15 / 354);
            for (double edge : {-171., 171.}) add(39 + edge, .2 * 12 / 354);
            check("partial and complete turn", render(39, el, arc, 354, 354), combined);
        }
    }
    for (double sign : {-1., 1.}) {
        Power meridian{};
        for (const auto& p : {point(layout, 25, sign * 60), point(layout, 25, sign * 75),
                              point(layout, 25, sign * 90), point(layout, -155, sign * 75)})
            for (unsigned i = 0; i < p.size(); ++i) meridian[i] += p[i] / 4;
        check("cross pole", render(25, sign * 82.5, false, 0, 60), meridian);
    }

    // At the pole equal-area cells become latitude bands with uniformly
    // spaced longitudes. The entire sphere comprises six such bands.
    const auto latitude = [&](double sine) {
        const auto el = std::asin(sine) * 180 / std::numbers::pi;
        Power result{};
        for (int az = -165; az <= 165; az += 30) {
            const auto p = point(layout, az, el);
            for (unsigned i = 0; i < p.size(); ++i) result[i] += p[i] / 12;
        }
        return result;
    };
    check("north cap", render(23, 90, true, 90, 60), latitude(.5 + std::numbers::sqrt3 / 4));
    check("south cap", render(39, -90, true, 0, 60), latitude(-.5 - std::numbers::sqrt3 / 4));
    // A 90° aperture covers one full ring and half of the next, with
    // equal-area coordinates 1/3 and 5/6 of the way from pole to edge.
    const double depth = 1 - std::numbers::sqrt2 / 2;
    auto partial = latitude(1 - depth / 3);
    const auto tail = latitude(1 - 5 * depth / 6);
    for (unsigned i = 0; i < partial.size(); ++i) partial[i] = (2 * partial[i] + tail[i]) / 3;
    check("partial cap ring", render(0, 90, true, 0, 90), partial);
    Power sphere{};
    for (int j = -5; j <= 5; j += 2) {
        const auto ring = latitude(j / 6.);
        for (unsigned i = 0; i < ring.size(); ++i) sphere[i] += ring[i] / 6;
    }
    check("complete sphere", render(-125, 19, true, 135, 360), sphere);
}

void spread_boundaries(Layout layout) {
    constexpr double delta = 1e-8;
    for (int angle = 0; angle <= 360; angle += 30) {
        for (bool arc : {false, true}) {
            for (bool first : {false, true}) {
                const auto sample = [&](double t) {
                    const ooa::PointSpread span{0, 1, first ? t : 0, first ? 0 : t};
                    return ooa::detail::psr_extent_power(layout, 17, 24, arc, span, {}).power;
                };
                const auto before = sample(std::max(0., angle - delta));
                const auto after = sample(std::min(360., angle + delta));
                for (unsigned i = 0; i < before.size(); ++i) {
                    if (!(std::abs(before[i] - after[i]) < delta)) {
                        std::fprintf(stderr, "spread boundary %d° plane %u power %.12g -> %.12g\n",
                                     angle, i, before[i], after[i]);
                        throw std::runtime_error("discontinuous spread");
                    }
                }
            }
        }
    }
}

void cap_motion(Layout layout) {
    // The two endpoints approach the pole from opposite meridians. A
    // longitude-dependent bearing grid would rotate as the ray reaches it.
    constexpr double delta = 1e-7;
    for (const double width : {0., 48.}) {
        for (const double aperture : {150., 180., 240.}) {
            const auto cap = [&](double a, double e) {
                return ooa::detail::psr_extent_power(layout, a, e, true, {0, 1, width, aperture}, {}).power;
            };
            const auto continuous = [](const Power& a, const Power& b) {
                for (unsigned i = 0; i < a.size(); ++i) {
                    const double step = std::abs(std::sqrt(a[i]) - std::sqrt(b[i]));
                    if (!(step < delta)) {
                        std::fprintf(stderr, "cap transition plane %u gain step %.12g\n", i, step);
                        throw std::runtime_error("discontinuous spherical cap");
                    }
                }
            };
            for (double sign : {-1., 1.}) {
                const auto pole = cap(0, sign * 90);
                continuous(pole, cap(15, sign * (90 - delta)));
                continuous(pole, cap(-165, sign * (90 - delta)));
                continuous(cap(17, 0), cap(17, sign * delta));
                continuous(cap(-180 + delta, sign * 47), cap(180 - delta, sign * 47));
            }
        }
    }
}

void longitude_motion() {
    ooa::detail::psr::ExtentScratch scratch;
    const auto move = [&](Layout layout, double el, bool arc, double w, double h) {
        const ooa::PointSpread spread{0, 1, w, h};
        for (const double az : {-179., 13., 87.}) {
            const ooa::PointRadius radial{0, 1, az < 0 ? 1. : .5, 2.};
            const auto expected = ooa::detail::psr_extent_power(layout, az, el, arc, spread, radial);
            const auto actual = ooa::detail::psr_extent_power(layout, az, el, arc, spread, radial, &scratch);
            if (actual.power != expected.power || actual.scale_radius != expected.scale_radius)
                throw std::runtime_error("fixed longitude grid changed moving source");
        }
    };
    // Vary one grid coordinate at a time. A stationary latitude permits
    // reuse even as the longitude and radial attenuation change.
    using enum PsrLayout;
    Layout layout = surround_7_1_4;
    move(layout, 0, true, 354, 354);
    move(layout, 43, true, 354, 354);
    // A cap collapses at the pole. Returning to a nearby latitude must
    // recover the weighted half-turn, including after a scratch reset.
    for (double el : {std::nextafter(90., 0.), 90., 43., std::nextafter(90., 0.)})
        move(layout, el, true, 354, 354);
    scratch = {};
    move(layout, 43, true, 354, 354);
    move(layout, 43, true, 342, 354);
    move(layout, 43, true, 342, 72);
    move(layout, 43, false, 342, 72);
    move(std::nullopt, 43, false, 342, 72);
    move(surround_5_1_4, -90, false, 360, 354);
    move(surround_5_1_4, -90, true, 360, 354);
    // Change the blend without rebuilding the target, then reuse the
    // same scratch with a different number of active full-band channels.
    for (Layout target : {Layout{surround_7_1_4}, Layout{}, Layout{surround_7_1}, Layout{surround_5_1_4}})
        for (double height : {300., std::nextafter(300., 360.), 321., 359.9, 360.})
            move(target, 25., true, 327., height);
}

#ifdef OOA_PSR_PAIRED
void inactive_cap_grids() {
    using namespace ooa::detail::psr;
    constexpr auto target = PsrLayout::surround_7_1_4;
    constexpr unsigned n = ExtentScratch::cap / 2;
    constexpr ooa::PointSpread spread{0, 1, 354, 354};
    const double near_pole = std::nextafter(90., 0.);
    for (double first : {0., -0., near_pole, -near_pole}) {
        ExtentScratch scratch;
        Accumulator sum, half;
        const bool polar_only = first != 0.;
        for (double el : {first, polar_only ? std::copysign(89.99, first) : .5}) {
            const auto start = scratch.resume(0., el);
            const bool one_grid = el == first;
            unsigned seen = 0;
            bool valid = true;
            const auto inspect = [&](Vector ray, double, RayHint* hint) {
                // The surviving orientation keeps its half of every longitude.
                const auto offset = one_grid ? seen + (seen / n + polar_only) * n : seen;
                valid &= hint == start.hints + offset;
                const bool polar = (offset / n) % 2;
                if (!one_grid && polar != polar_only) {
                    const auto seed = seed_ray(target, ray);
                    valid &= hint->first == seed.first && hint->second == seed.second;
                }
                ++seen;
            };
            sweep_grid(target, 0., el, spread, spread.second, .9, start, false, sum, half,
                       [&](auto&) { return inspect; });
            if (!valid || seen != (one_grid ? 1 : 2) * n * ExtentScratch::longitudes)
                throw std::runtime_error("cap lost longitude slots or newly active candidates");
        }
    }
}
#endif

void restarted_grids() {
    using namespace ooa::detail::psr;
    ExtentScratch scratch;
    // All four histories are occupied when the tracks jump to the rear.
    // Each track is now closer to a neighbour than to any old centre.
    for (double az : {-45., -15., 15., 45.}) scratch.resume(az, 0.);
    constexpr std::array rear{-160., -110., 110., 160.};
    std::array<RayHint*, rear.size()> grids{};
    for (unsigned i = 0; i < rear.size(); ++i) {
        const auto start = scratch.resume(rear[i], 0.);
        grids[i] = start.hints;
        if (!start.seed_base || !start.seed_polar) throw std::runtime_error("distant PSR path reused stale ray hints");
        for (unsigned j = 0; j < i; ++j)
            if (grids[j] == grids[i]) throw std::runtime_error("restarted PSR paths displaced each other");
    }
    for (unsigned i = 0; i < rear.size(); ++i) {
        const auto above = scratch.resume(rear[i] + .5, .5);
        if (above.hints != grids[i] || above.seed_base || above.seed_polar)
            throw std::runtime_error("lost PSR grid on the block after a restart");
        const auto below = scratch.resume(rear[i] + .5, -.5);
        if (below.hints != grids[i] || below.seed_base || !below.seed_polar)
            throw std::runtime_error("crossing should refresh only the rotated PSR grid");
    }
}

void ray_motion(Layout layout) {
    using namespace ooa::detail::psr;
    RayHint hint;
    const auto check_ray = [&](double az, double el) {
        const auto p = direction(az, el);
        Accumulator full, moving;
        full.add(layout, p, 1.);
        moving.add(layout, p, 1., &hint);
        if (moving.power != full.power) throw std::runtime_error("ray history changed PSR power");
    };
    // Approach the same edges from opposite faces, including the virtual
    // ring, the shared equator and the diagonals through the pole.
    for (double sign : {-1., 1.}) {
        for (double az : {-135., -110., -90., -45., -30., 0., 30., 45., 90., 110., 135., 180.}) {
            for (double el : {-45., 0., 30., 45., 90.}) {
                for (double d : {2., 1., 1e-9, 5e-11, 0., -5e-11, -1e-9, -1.})
                    check_ray(az + sign * d, el - sign * d);
            }
        }
    }

    ExtentScratch scratch, interleaved;
    for (unsigned i = 0; i < 16; ++i) {
        const auto az = 35. + i * .25, el = -1.5 + i * .25;
        const bool arc = i % 4 != 0;
        const ooa::PointSpread spread{0, 1, 354. + .125 * i, 359. - .125 * i};
        const auto full = ooa::detail::psr_extent_power(layout, az, el, arc, spread, {});
        const auto moving = ooa::detail::psr_extent_power(layout, az, el, arc, spread, {}, &scratch);
        if (moving.power != full.power) throw std::runtime_error("moving grid changed PSR power");
        // Start some blocks cold. Alternate two moving paths and bring
        // in a third to displace a grid before the first path resumes.
        if (i % 5 == 0) interleaved = {};
        else {
            const auto other = az + (i % 3 ? -120. : 120.);
            const auto expected = ooa::detail::psr_extent_power(layout, other, -el, arc, spread, {});
            const auto actual = ooa::detail::psr_extent_power(layout, other, -el, arc, spread, {}, &interleaved);
            if (actual.power != expected.power) throw std::runtime_error("interleaving changed PSR power");
        }
        const auto resumed = ooa::detail::psr_extent_power(layout, az, el, arc, spread, {}, &interleaved);
        if (moving.power != resumed.power) throw std::runtime_error("block history changed PSR power");
    }
}

#ifdef OOA_PSR_PAIRED
// On a polar sector, (l, r, z-l-r) are all strictly positive. Reconstruct
// each omitted diagonal in that basis from the actual projection rows.
void polar_sectors(const auto& hull) {
    using namespace ooa::detail::psr;
    for (std::size_t i = 0; i < hull.arcs.size(); ++i) {
        const auto& arc = hull.arcs[i];
        const auto& sector = hull.sectors[i];
        const auto det = cross(arc.left, arc.right).z;
        unsigned kept = 0;
        for (const auto& edge : hull.diagonals) {
            const auto n = edge.normal;
            if (kept < sector.count) {
                const auto& next = sector.edges[kept];
                if (n.x == next.normal.x && n.y == next.normal.y && n.z == next.normal.z &&
                    edge.change == next.change) {
                    ++kept;
                    continue;
                }
            }
            const auto a = cross(n, arc.right).z / det + n.z;
            const auto b = cross(arc.left, n).z / det + n.z;
            // The three coordinates sum to z. Even assigning the whole
            // height bound to the largest positive coefficient must leave
            // the dot product negative after projection and dot rounding.
            const auto upper = 64 * std::max({0., a, b, n.z}) +
                               (interior - epsilon) * std::min({0., a, b, n.z});
            if (!(upper < -epsilon))
                throw std::runtime_error("PSR omitted a diagonal that can contribute on its sector");
        }
        if (kept != sector.count) throw std::runtime_error("PSR polar coefficients changed order or value");
    }
}

template<PsrLayout layout>
void paired_folds(const auto& equator, const auto& hull, const auto& folds) {
    using namespace ooa::detail::psr;
    LaneSum<layout> paired;
    Accumulator first, second;
    RayHint hint{};
    const auto compare = [&](Vector a, Vector b) {
        paired.add(pack(a, b), Pair{.23, .19}, &hint);
        first.add(layout, a, .23);
        second.add(layout, b, .19);
        if (first.power != paired.lane(0).power || second.power != paired.lane(1).power)
            throw std::runtime_error("paired virtual folds changed individual powers");
    };
    // Visit every arc without stepping through adjacent sectors.
    for (unsigned i = 0; i < hull.arcs.size(); ++i) {
        const auto& arc = hull.arcs[(2 * i) % hull.arcs.size()];
        const auto a = equator[arc.i], b = equator[arc.j];
        const auto ray = [&](double z, double t = .375) -> Vector {
            return {(1 - t) * a.x + t * b.x, (1 - t) * a.y + t * b.y, z};
        };
        // Warm each arc, then move both lanes onto the polar face at
        // different times. The last pair straddles the equator.
        // At the equator both virtual terms are zero. The virtual
        // gains switch on at z=2h*epsilon. Near the rim the two direct
        // gains each get half of the remaining horizontal amplitude.
        compare(ray(0.), ray(0., .625));
        compare(ray(-h * epsilon), ray(-3 * h * epsilon));
        compare(ray(-1. + epsilon), ray(-1. + 3 * epsilon));
        compare(ray(-.25), ray(-.24));
        compare(ray(-.49), ray(-.5));
        compare(ray(-1.), ray(-1. - 2 * epsilon));
        compare(ray(-1.02), ray(-1.04));
        compare(ray(-2.5), ray(-2.51));
        // A polar hint may lead straight to the equator. Both lanes
        // must then be rechecked when they cross the rim independently.
        const auto fast = [&](Vector x, Vector y) {
            auto previous = hint;
            LaneSum<layout> probe;
            return probe.virtual_ring(hull, folds, pack(x, y), Pair{.23, .19}, &previous);
        };
        if (!fast(ray(-0.), ray(0.)) || fast(ray(-0.), ray(-h * epsilon)) || fast(ray(0.), ray(0., 0.)))
            throw std::runtime_error("virtual ring misclassified an equator transition");
        compare(ray(-0.), ray(0.));
        for (const auto d : {2 * interior, interior, 0., -interior, -2 * interior})
            compare(ray(-1. + d), ray(-1. - 2 * interior));
        // Sweep opposite sides of each polar sector, from the rim to
        // the pole. Both rays stay strictly inside the same arc.
        for (double t : {2 * interior, .1, .3}) {
            for (double z : {-1. - 2 * epsilon, -1.25, -4., -32.})
                compare(ray(z, t), ray(z, 1 - t));
        }
        compare(ray(-.001), ray(.001));
        // Start above and below the equator with an interior arc hint.
        // A nonzero lane must not inherit the zero-height exception.
        compare(ray(.25), ray(-.25));
        compare(ray(-.25), ray(.25));
        compare(ray(-0.), ray(.25));
        compare(ray(.25), ray(0.));
        compare(ray(-1.5), ray(1.5));
        compare(ray(1.5), ray(-1.5));
        if constexpr (layout == PsrLayout::surround_7_1) {
            compare(ray(.25), ray(.24));
            compare(ray(1.02), ray(-1.04));
            compare(ray(2.5), ray(2.51));
        }
    }
}

#ifdef OOA_PSR_QUAD
void polar_crossings() {
    using namespace ooa::detail::psr;
    constexpr auto layout = PsrLayout::surround_7_1_4;
    constexpr ooa::PointSpread spread{0, 1, 347., 319.};
    ExtentScratch scratch;
    const auto visit = [&](double az, double el, std::optional<bool> reuse = {}) {
        if (reuse) {
            auto copy = scratch;
            const ExtentScratch::Key key{layout, el, spread.first, spread.second, true};
            const auto start = copy.resume(az, el, &key);
            const bool reused = !start.seed_polar && !start.missing_polar;
            if (start.seed_base || reused != *reuse)
                throw std::runtime_error("unexpected PSR candidate refresh at a crossing");
        }
        const auto expected = angular_power(layout, az, el, true, spread, nullptr);
        const auto actual = angular_power(layout, az, el, true, spread, &scratch);
        if (actual.power != expected.power || actual.total != expected.total)
            throw std::runtime_error("polar history changed PSR power");
    };
    // Interleave four tracks, one crossing the longitude seam. Reverse
    // immediately, then turn far enough to require fresh polar guesses.
    constexpr std::array centres{-135., -60., 45., 180.};
    for (int i = 12; i >= 0; --i) {
        for (double centre : centres) {
            const auto az = std::remainder(centre - (i - .5) * .125, 360.);
            visit(az, (i - .5) * .0625, i ? std::nullopt : std::optional{true});
        }
    }
    for (double centre : centres) {
        visit(centre - .0625, .03125, true);
        visit(std::remainder(centre + 1., 360.), -.03125, false);
    }

    // Drift along the equator while oscillating within a degree of it.
    // Odd lengths touch zero, where the polar grid has no weight.
    for (int length : {31, 32}) {
        scratch = {};
        const auto middle = (length - 1) * .5;
        for (int i = 0; i < 4 * length; ++i) {
            const auto az = std::remainder(179. + i / 32., 360.);
            const int j = i % length;
            const auto el = ((i / length) % 2 ? j - middle : middle - j) / 32.;
            const bool first_across = j == length / 2 + length % 2;
            visit(az, el, first_across ? std::optional{true} : std::nullopt);
        }
    }
}

// Compare candidates before the face retry can conceal a reversed turn.
// A partial outer cell moves less than a quarter cell in these cases.
void rotated_cap_columns() {
    using namespace ooa::detail::psr;
    constexpr auto layout = PsrLayout::surround_7_1_4;
    constexpr ooa::PointSpread spread{0, 1, 356., 331.};
    constexpr auto turn = 360 / cell_degrees;
    constexpr auto n = ExtentScratch::cap / 2;
    const auto longitudes = [&](double az) {
        std::array<double, ExtentScratch::longitudes> result{};
        unsigned i = 0;
        spread_axis(az, spread.first, true, [&](double x, double, bool) { result[i++] = x; });
        return result;
    };
    const auto same = [](RayHint a, RayHint b) { return a.first == b.first && a.second == b.second; };
    for (double sign : {-1., 1.}) {
        ExtentScratch scratch;
        const auto visit = [&](double az, double el) {
            const auto ordered = angular_power(layout, az, el, true, spread, nullptr);
            const auto actual = angular_power(layout, az, el, true, spread, &scratch);
            if (actual.total != ordered.total || actual.power != ordered.power)
                throw std::runtime_error("rotated cap changed ordered power");
        };
        const auto from = 165. * sign, to = -90.25 * sign;
        visit(from, sign * .25);
        const auto source = longitudes(from), dest = longitudes(to);
        const auto select = [&](double el) {
            const ExtentScratch::Key key{layout, el, spread.first, spread.second, true};
            auto copy = scratch;
            const auto start = copy.resume(to, el, &key);
            if (start.seed_base || start.seed_polar != (el * sign < 0))
                throw std::runtime_error("rotated cap selected a different orientation");
            for (unsigned i = 0; i < dest.size(); ++i) {
                const auto distance = [&](double x) { return std::abs(std::remainder(x - dest[i], 360.)); };
                const auto j = i < turn ? std::ranges::min_element(source.begin(), source.begin() + turn, {}, distance)
                                              - source.begin() : i;
                const auto* base = scratch.histories.front().hints.data() + 2 * n * j;
                const auto* moved = start.hints + 2 * n * i;
                if (!std::equal(base, base + n, moved, same))
                    throw std::runtime_error("wrong longitude for base candidates");
                if (start.seed_polar) continue;
                const auto* polar = sign < 0. ? scratch.opposite.front().south.data() + n * j : base + n;
                const auto* current = start.south ? start.south + n * i : moved + n;
                if (!std::equal(polar, polar + n, current, same))
                    throw std::runtime_error("wrong longitude for polar candidates");
            }
        };
        select(sign * .375);
        select(-sign * .375);
        visit(to, sign * .375);
        visit(0., -sign * .375);
        visit(from, -sign * .25);
    }
}

void polar_lane_gains() {
    using namespace ooa::detail::psr;
    // Check the unnormalized amplitudes before integration can mask
    // differences. Vary the fold to exercise each virtual speaker alone.
    for (unsigned i = 0; i < virtual7.arcs.size(); ++i) {
        const auto& arc = virtual7.arcs[i];
        const auto a = equator7[arc.i], b = equator7[arc.j];
        const auto ray = [&](double l, double z) -> Vector {
            return {l * a.x + (1 - l) * b.x, l * a.y + (1 - l) * b.y, z};
        };
        const auto p = ray(.125, 1. + 2 * interior), q = ray(.875, 1.75);
        const auto r = ray(.375, 3.125), t = ray(.625, 1.25);
        VirtualHull<7>::Folds identity{};
        for (unsigned k = 0; k < identity.size(); ++k) identity[k][k] = 1.;
        for (const auto& folds : {identity, folds7}) {
            const auto pair = virtual7.pole(pack(p, q), folds, virtual7.sectors[i]);
            const auto quad = virtual7.pole(pack<Quad>(p, q, r, t), folds, virtual7.sectors[i]);
            const std::array rays{p, q, r, t};
            for (unsigned j = 0; j < rays.size(); ++j) {
                const auto dense = virtual7.pole(rays[j], folds, virtual7.diagonals);
                const auto single = virtual7.pole(rays[j], folds, virtual7.sectors[i]);
                for (unsigned k = 0; k < dense.size(); ++k) {
                    if (single[k] != dense[k] || (j < 2 && pair[k][j] != dense[k]) || quad[k][j] != dense[k])
                        throw std::runtime_error("polar projection changed a speaker amplitude");
                }
            }
        }
    }
}

// A ray on an edge can leave only one triangle in the history. Its
// repeated index may address a valid overlap on a different face.
template<const auto& hull>
void quadrilateral_history(Layout layout) {
    using namespace ooa::detail::psr;
    for (double az : {-171., -121., -53., 19., 73., 143.}) {
        for (double el : {13., 49., 77.}) {
            const auto p = direction(az, el);
            RayHint canonical{UINT8_MAX, UINT8_MAX};
            hull.pan(p, &canonical);
            if (canonical.first == canonical.second) continue;
            Accumulator ordered;
            ordered.add(layout, p, .375);
            for (std::uint8_t i = 0; i < hull.triangles.size(); ++i) {
                if (hull.triangles[i].sole_triangle) continue;
                RayHint edge{i, i};
                Accumulator moving;
                moving.add(layout, p, .375, &edge);
                if (moving.power != ordered.power || moving.total != ordered.total ||
                    edge.first != canonical.first || edge.second != canonical.second)
                    throw std::runtime_error("stale quadrilateral changed the overlap or channel powers");
            }
        }
    }
}

void cap_candidate_interiors() {
    using namespace ooa::detail::psr;
    // Visit both hemispheres and the equatorial arcs of the height layouts.
    struct Slot { Vector ray; };
    std::array<RayHint, 4> hints;
    const auto check = [&](Layout layout, const std::array<Slot, 4>& slots) {
        for (unsigned i = 0; i < slots.size(); ++i) {
            // Compare the initial choice before a retry can hide a miss.
            const auto p = slots[i].ray;
            Accumulator ordered;
            RayHint face{UINT8_MAX, UINT8_MAX};
            ordered.add(layout, p, .25, &face);
            if (hints[i].first != face.first || ((!layout || p.z > 0) && hints[i].second != face.second))
                throw std::runtime_error("cap interior selected the wrong face or arc");
        }
    };
    for (int az = -172; az < 180; az += 15) {
        std::array slots{Slot{direction(az, 18)}, Slot{direction(az + 90, 0)},
                         Slot{direction(az - 180, 48)}, Slot{direction(az - 90, -20)}};
        seed_column74(slots.data(), slots.size(), hints.data());
        check(PsrLayout::surround_7_1_4, slots);
        seed_column<upper54, equator5.size()>(slots.data(), slots.size(), hints.data());
        check(PsrLayout::surround_5_1_4, slots);
        slots[1].ray = direction(az + 90, -58);
        seed_column<hull51>(slots.data(), slots.size(), hints.data());
        check(std::nullopt, slots);
    }
}

void cap_candidate_boundaries() {
    using namespace ooa::detail::psr;
    // Each pair rounds to one float direction but straddles the 30-degree
    // radial boundary in double precision, above and below the equator.
    constexpr double d = 1e-8;
    struct Slot { Vector ray; };
    std::array slots{Slot{{left.x, left.y - d, .2}}, Slot{{left.x, left.y + d, .2}},
                     Slot{{left.x, left.y - d, -.2}}, Slot{{left.x, left.y + d, -.2}}};
    std::array<RayHint, 4> hints;
    Accumulator actual;
    const auto check = [&](Layout layout, auto visit) {
        Accumulator ordered;
        for (unsigned i = 0; i < slots.size(); ++i) {
            RayHint reference{UINT8_MAX, UINT8_MAX};
            ordered.add(layout, slots[i].ray, .25, &reference);
            visit(slots[i].ray, .25, &hints[i]);
            if (actual.power != ordered.power || actual.total != ordered.total ||
                hints[i].first != reference.first || hints[i].second != reference.second)
                throw std::runtime_error("cap candidate changed the face or power at an edge");
        }
        actual = {};
    };
    constexpr auto layout = PsrLayout::surround_7_1_4;
    seed_column74(slots.data(), slots.size(), hints.data());
    AdjacentRays<layout> visit{actual};
    if (visit.try_pair(slots[2].ray, slots[3].ray, .25, hints.data() + 2))
        throw std::runtime_error("paired rays across a virtual arc boundary");
    check(layout, visit);
    seed_column<upper54, equator5.size()>(slots.data(), slots.size(), hints.data());
    check(PsrLayout::surround_5_1_4, SingleRays<PsrLayout>{actual, PsrLayout::surround_5_1_4});

    // In folded 5.1 both pairs cross a diagonal of the same polar face.
    slots = {Slot{{.375, .375 - d, .8}}, Slot{{.375, .375 + d, .8}},
             Slot{{.375, .375 - d, -.8}}, Slot{{.375, .375 + d, -.8}}};
    seed_column<hull51>(slots.data(), slots.size(), hints.data());
    check(std::nullopt, SingleRays<std::nullopt_t>{actual, std::nullopt});
}

template<class Tag>
void cap_column_weights(Tag layout) {
    using namespace ooa::detail::psr;
    // A partial outer ring has a different per-ray weight. Both grids
    // must extend the incoming total in bearing order, including on reuse.
    const CapGrid grid(31., 354.);
    std::array<RayHint, ExtentScratch::cap> hints{};
    Accumulator actual;
    actual.add(layout, direction(-65., 40.), .375);
    auto reference = actual;
    const auto visit = [&] {
        if constexpr (std::is_same_v<Tag, std::nullopt_t> ||
                      std::is_same_v<Tag, std::integral_constant<PsrLayout, PsrLayout::surround_5_1_4>>)
            return SingleRays<Tag>{actual, layout};
        else
            return AdjacentRays<Tag::value>{actual};
    }();
    for (double az : {17., 17.5}) {
        const bool restart = az == 17.;
        grid.samples(az, .125, {hints.data(), restart, restart}, visit, layout);
        grid.samples(az, .125, {}, [&](Vector p, double w, RayHint*) { reference.add(layout, p, w); }, layout);
        if (actual.total != reference.total || actual.power != reference.power)
            throw std::runtime_error("cap column changed the ordered weight or channel power");
    }
}

template<PsrLayout layout>
void adjacent_faces() {
    using namespace ooa::detail::psr;
    Accumulator scalar, grouped;
    AdjacentRays<layout> visit{grouped};
    for (std::uint8_t i = 0; i < virtual7.arcs.size(); ++i) {
        const auto& arc = virtual7.arcs[i];
        const auto a = equator7[arc.i], b = equator7[arc.j];
        const auto ray = [&](double l, double z) -> Vector {
            return {l * a.x + (1 - l) * b.x, l * a.y + (1 - l) * b.y, z};
        };
        // Keep the previous sums so that combining two normalized
        // powers before adding them changes the observable rounding.
        const auto check = [&](Vector p, Vector q, std::uint8_t index, bool expected) {
            RayHint hints[]{{index, 255}, {index, 255}};
            if (visit.try_pair(p, q, .19, hints) != expected)
                throw std::runtime_error("unexpected adjacent face selection");
            if (expected) {
                scalar.add(layout, p, .19);
                scalar.add(layout, q, .19);
            }
            if (grouped.power != scalar.power || grouped.total != scalar.total)
                throw std::runtime_error("adjacent rays changed ordered integration");
            for (auto hint : hints)
                if (hint.first != index || hint.second != (expected ? index : 255))
                    throw std::runtime_error("adjacent rays changed face history");
        };
        const auto p = ray(.625, -.25), q = ray(.375, -.625);
        check(p, q, i, true);
        // Opposite ends of the same arc, with a small direct contribution
        // near the rim and a small folded contribution near the equator.
        check(ray(2 * interior, -1. + 2 * interior), ray(1. - 2 * interior, -2 * interior), i, true);
        check(q, p, (i + 1) % virtual7.arcs.size(), false);
        check(p, ray(.375, -.0), i, false);
        check(ray(.625, -1. + epsilon), q, i, false);
        check(p, ray(.375, .625), i, layout == PsrLayout::surround_7_1);
        // In one polar sector, exercise opposite edges and the strict rim.
        const auto polar = ray(.625, -1. - 2 * interior);
        check(polar, ray(2 * interior, -4.), i, true);
        check(polar, ray(.375, -1. - epsilon), i, false);
        check(polar, q, i, false);
        check(polar, ray(.375, 1.25), i, layout == PsrLayout::surround_7_1);
    }
}
#endif

void grouped_motion(Layout layout) {
    using namespace ooa::detail::psr;
    // A fifth point makes cache misses on either path observable.
    constexpr auto count = 5u;
    const auto lookaheads = [&](const std::array<double, count>& elevations) {
        Motion motion(layout);
        constexpr ooa::PointSpread ring{0, count, 150, ring_degrees};
        // Nearby directions straddle the rear seam on the third sample.
        const auto at = [&](std::int64_t i) {
            return std::pair{std::remainder(179.875 + .125 * i, 360.), elevations[i]};
        };
        std::array<bool, count> looked_ahead{};
        for (unsigned i = 0; i < elevations.size(); ++i) {
            const auto [az, el] = at(i);
            const auto& actual = motion.get(az, el, true, ring, {}, i, elevations.size(), [&](std::int64_t j) {
                looked_ahead[i] = true;
                return std::optional{at(j)};
            });
            const auto scalar = ooa::detail::psr_extent_power(layout, az, el, true, ring, {});
            if (actual.power != scalar.power || actual.scale_radius != scalar.scale_radius)
                throw std::runtime_error("cap prefetch changed individual powers");
        }
        return looked_ahead;
    };
    // Each side of an interleaved path should precompute the following
    // direction on that side. Negative zero belongs to the upper side.
    const auto alternating = lookaheads({-.25, -0., -.125, .125, -.0625});
    if (!alternating[1] || alternating[2] || alternating[3])
        throw std::runtime_error("cap prefetch paired opposite hemispheres");
#ifdef OOA_PSR_QUAD
    const auto crossing = lookaheads({-.25, -.125, -.0625, 0., .125});
    if (crossing[1] || crossing[2] || !crossing[3])
        throw std::runtime_error("cap prefetch lost the three directions before a crossing");
#endif

    ExtentScratch scratch;
    // Nearby centres can send individual bearings to opposite
    // hemispheres or across different faces. The equator uses only
    // one grid, and a near-pole latitude can round to unit sine.
    const auto compare = [&]<class T>(T az, T el, double width, double height) {
        const ooa::PointSpread spread{0, lanes<T>, width, height};
        const ooa::PointRadius radius{0, lanes<T>, .75, 2.};
        for (const bool cap : {false, true}) {
            const auto group = ooa::detail::psr_extent_lanes(layout, az, el, cap, spread, radius, scratch);
            if (cap) {
                // Compare a newly seeded ring with the previous rectangle's hints.
                ExtentScratch cold;
                const auto seeded = ooa::detail::psr_extent_lanes(layout, az, el, cap, spread, radius, cold);
                for (unsigned i = 0; i < group.size(); ++i)
                    if (seeded[i].power != group[i].power)
                        throw std::runtime_error("cold PSR ring changed individual powers");
            }
            for (unsigned i = 0; i < group.size(); ++i) {
                const auto scalar = ooa::detail::psr_extent_power(layout, az[i], el[i], cap, spread, radius);
                if (scalar.power != group[i].power || scalar.scale_radius != group[i].scale_radius)
                    throw std::runtime_error("grouped PSR changed individual powers");
            }
        }
    };
    // Enter and leave the fixed rectangle rows independently on each
    // axis. Reuse the same scratch while changing their relative weight.
    for (double width : {330., std::nextafter(330., 360.), 343.125, 360.})
        for (double height : {360., 339.25, std::nextafter(330., 360.), 330.})
            compare(Pair{13., 13.125}, Pair{-17., -16.875}, width, height);
    // Reorder two latitudes across a jump. Then change only the second
    // lane so a partial hit must recompute both sums from zero.
    compare(Pair{13., 13.125}, Pair{24., 24.5}, 354, 354);
    compare(Pair{-154., -154.125}, Pair{24.5, 24.}, 354, 354);
    compare(Pair{-155., -155.125}, Pair{24.5, 25.}, 354, 354);
#ifdef OOA_PSR_QUAD
    // The first two centres stay level while the remaining centres
    // cross the equator. Each lane needs its own latitude's sum.
    const Quad wrap{179.9, 179.95, -180., -179.95};
    compare(wrap, Quad{}, 354, 354);
    compare(wrap, Quad{0., 0., .25, -.25}, 354, 354);
    compare(wrap, Quad{0., 0., 0., .25}, 354, 354);
    compare(Quad{29.9, 30., 30.1, 30.2}, Quad{44.8, 44.9, 45., 45.1}, 149., 89.);
    compare(wrap, Quad{89.9, 89.95, 89.99, 89.9999999}, 360, 354);
#endif
    // Alternate scalar tails and paired interior runs at the same latitude.
    // Moving off the equator must repopulate both cap orientations.
    for (const bool cap : {false, true}) {
        for (const double elevation : {0., 23., -23., 0.}) {
            const ooa::PointSpread spread{0, 4, 354, 354};
            for (unsigned j = 0; j < 4; ++j) {
                const Pair az{179.3 + j * .2, 179.4 + j * .2};
                if (j == 1) {
                    const auto scalar = ooa::detail::psr_extent_power(layout, az[0], elevation, cap, spread, {}, &scratch);
                    if (scalar.power != ooa::detail::psr_extent_power(layout, az[0], elevation, cap, spread, {}).power)
                        throw std::runtime_error("scalar tail after paired longitude grid");
                    continue;
                }
                const auto pair = ooa::detail::psr_extent_lanes(layout, az, broadcast<Pair>(elevation), cap, spread, {}, scratch);
                for (unsigned i = 0; i < 2; ++i)
                    if (pair[i].power != ooa::detail::psr_extent_power(layout, az[i], elevation, cap, spread, {}).power)
                        throw std::runtime_error("paired longitude grid changed scalar powers");
            }
        }
    }
    for (const auto width : {0., 137., 354., 360.}) {
        for (const auto height : {3., 120., 151., 354.}) {
            compare(Pair{179.75, -179.75}, Pair{0., -.25}, width, height);
            compare(Pair{-179.8, 179.8}, Pair{.25, -.25}, width, height);
            compare(Pair{30., 30.2}, Pair{89.9999999, 89.9}, width, height);
            // For full cells the first offsets touch the equator or cross the pole.
            compare(Pair{-90., -90.1}, Pair{7.5, 7.501}, width, height);
            compare(Pair{0., .1}, Pair{82.4999, 82.5001}, width, height);
            compare(Pair{-135., -135.1}, Pair{-45., -44.9}, width, height);
        }
    }
}
#endif

// Each side has two real and two virtual speakers. At height 1/4 the
// two diagonal splits put that height entirely on opposite endpoints.
// Their mean leaves direct amplitudes 1/2 and 1/4 at the chosen bearing.
void virtual_sides(PsrLayout layout, const auto& equator, const auto& hull, const auto& folds) {
    using namespace ooa::detail::psr;
    for (const auto& arc : hull.arcs) {
        const auto a = equator[arc.i], b = equator[arc.j];
        const Vector p{.625 * a.x + .375 * b.x, .625 * a.y + .375 * b.y, -.25};
        auto gains = folds[arc.i];
        for (unsigned k = 0; k < gains.size(); ++k)
            gains[k] = (.125 / h) * (folds[arc.i][k] + folds[arc.j][k]);
        gains[arc.i] += .5;
        gains[arc.j] += .25;
        auto expected = normalized<12>(gains);
        for (auto& g : expected) g *= g;
        Accumulator actual;
        actual.add(layout, p, 1.);
        check("mixed direct and virtual paths", actual.power, expected);

        // Keep the same arc while the virtual terms disappear near
        // the equator and the direct terms disappear near the rim.
        // The two basis coefficients sum to one, so the rim is at z = 1.
        RayHint hint{};
        for (double z : {.25, 0., epsilon, 2 * interior, .375, .625, 1. - 2 * interior,
                         1. - 2 * epsilon, 1. - epsilon, 1., 1. + 2 * epsilon, 1.5, 1., .75}) {
            const Vector ray{p.x, p.y, z};
            if (hull.pan(ray, folds, &hint) != hull.pan(ray, folds))
                throw std::runtime_error("virtual arc history changed the polar transition");
        }
    }
}

#ifdef OOA_PSR_PAIRED
// A 1:2:3 combination of a supporting triangle's vertices has squared
// gains in the ratio 1:4:9. Weight 7/8 makes all three powers dyadic.
template<const auto& hull>
void triangle_powers(const auto& speakers) {
    using namespace ooa::detail::psr;
    for (std::uint8_t i = 0; i < hull.triangles.size(); ++i) {
        const auto& face = hull.triangles[i];
        if (!face.sole_triangle) continue;
        const auto [a, b, c] = face.vertices;
        const auto x = speakers[a], y = speakers[b], z = speakers[c];
        const Vector p{x.x + 2 * y.x + 3 * z.x, x.y + 2 * y.y + 3 * z.y, x.z + 2 * y.z + 3 * z.z};
        const auto norm = std::sqrt(dot(p, p));
        RayHint hint{i, i};
        Accumulator sum;
        if (!sum.add_face<hull>({p.x / norm, p.y / norm, p.z / norm}, .875, &hint))
            throw std::runtime_error("missed a strict triangle interior");
        Power expected{};
        expected[pcm_plane(a)] = 1. / 16;
        expected[pcm_plane(b)] = 4. / 16;
        expected[pcm_plane(c)] = 9. / 16;
        check("triangle gain order", sum.power, expected);
    }
}

// The last virtual arc can have the same numeric index as an unrelated
// upper triangle. Only a strict hit may replace the ordered search.
template<const auto& upper>
void enter_upper(PsrLayout layout, const auto& ring, const auto& equator) {
    using namespace ooa::detail::psr;
    for (const auto& arc : ring.arcs) {
        const auto a = equator[arc.i], b = equator[arc.j];
        const Vector p{.625 * a.x + .375 * b.x, .625 * a.y + .375 * b.y, .01};
        RayHint hint;
        Accumulator moving;
        moving.add(layout, {p.x, p.y, -p.z}, .4, &hint);
        auto expected = moving;
        auto edge = hint;
        if (moving.add_face<upper>({p.x, p.y, epsilon}, .6, &edge))
            throw std::runtime_error("accepted an upper face at the equator tolerance");
        RayHint canonical{UINT8_MAX, UINT8_MAX};
        expected.add(layout, p, .6, &canonical);
        if (!moving.add_face<upper>(p, .6, &hint) || hint.first != canonical.first || hint.second != canonical.second ||
            moving.power != expected.power || moving.total != expected.total)
            throw std::runtime_error("virtual arc to upper face transition");
    }
}
#endif

// Enter each upper face, move within it and leave across each edge.
// On quadrilaterals this also crosses each interior diagonal while
// the other split can still cover the ray.
// Keep the accumulated channel powers between rays so a change in either
// channel order or multiply-add rounding is observable.
template<auto layout>
void upper_motion(const auto& hull, const auto& speakers) {
    using namespace ooa::detail::psr;
    RayHint hint{};
    Accumulator full, moving;
#ifdef OOA_PSR_PAIRED
    auto paired = [] {
        if constexpr (std::is_same_v<decltype(layout), PsrLayout>) return LaneSum<layout>{};
        else return Folded51Sum{};
    }();
    Accumulator second;
    RayHint paired_hint{};
    // A point's direction bin may straddle this edge or a quad diagonal.
    // Compare with the unhinted search on both sides of the equator.
    const auto compare_point = [](Vector p) {
        if constexpr (std::is_same_v<decltype(layout), PsrLayout>) {
            const auto expected = pan(layout, p, [](const auto& gains) { return normalized<12>(gains); });
            if (psr_gains(layout, p) != expected) throw std::runtime_error("indexed point changed PSR gains");
        }
    };
#endif
    const auto cross_edge = [&](Vector a, Vector b, Vector c) {
        for (const double t : {.39, .38, .37, .17, 1e-9, 1e-13, 0., -1e-13, -1e-9}) {
            const Vector p{.31 * a.x + .47 * b.x + t * c.x, .31 * a.y + .47 * b.y + t * c.y,
                           .31 * a.z + .47 * b.z + t * c.z};
            const double weight = .011 + .02 * t;
            full.add(layout, p, weight);
            moving.add(layout, p, weight, &hint);
            if (full.power != moving.power || full.total != moving.total)
                throw std::runtime_error("upper face transition changed integrated power");
#ifdef OOA_PSR_PAIRED
            compare_point(p);
            compare_point({p.x, p.y, -p.z});
            // The second ray leaves the face while the first can still
            // use its previous hint. Accumulate through the crossing.
            const Vector q{p.x - 1e-6 * c.x, p.y - 1e-6 * c.y, p.z - 1e-6 * c.z};
            second.add(layout, q, .023);
            paired.add(pack(p, q), Pair{weight, .023}, &paired_hint);
            if (paired.lane(0).power != full.power || paired.lane(1).power != second.power ||
                paired.total[0] != full.total || paired.total[1] != second.total)
                throw std::runtime_error("paired upper edge transition changed integrated power");
#endif
        }
    };
    for (const auto& triangle : hull.triangles) {
        const auto [i, j, k] = triangle.vertices;
        const auto a = speakers[i], b = speakers[j], c = speakers[k];
        cross_edge(a, b, c);
        cross_edge(b, c, a);
        cross_edge(c, a, b);
    }
}

} // namespace

int main() {
    try {
        using namespace ooa::detail::psr;
        longitude_motion();
        restarted_grids();
#ifdef OOA_PSR_PAIRED
        inactive_cap_grids();
        triangle_powers<upper54>(hemisphere(equator5, heights));
        triangle_powers<upper74>(hemisphere(equator7, heights));
        enter_upper<upper54>(PsrLayout::surround_5_1_4, virtual5, equator5);
        enter_upper<upper74>(PsrLayout::surround_7_1_4, virtual7, equator7);
        polar_sectors(virtual5);
        polar_sectors(virtual7);
        paired_folds<PsrLayout::surround_5_1_4>(equator5, virtual5, folds5);
        paired_folds<PsrLayout::surround_7_1>(equator7, virtual7, folds7);
        paired_folds<PsrLayout::surround_7_1_4>(equator7, virtual7, folds7);
#ifdef OOA_PSR_QUAD
        polar_crossings();
        rotated_cap_columns();
        polar_lane_gains();
        quadrilateral_history<hull51>(std::nullopt);
        quadrilateral_history<upper54>(PsrLayout::surround_5_1_4);
        quadrilateral_history<upper74>(PsrLayout::surround_7_1_4);
        cap_candidate_interiors();
        cap_candidate_boundaries();
        cap_column_weights(std::nullopt);
        cap_column_weights(std::integral_constant<PsrLayout, PsrLayout::surround_5_1_4>{});
        cap_column_weights(std::integral_constant<PsrLayout, PsrLayout::surround_7_1>{});
        cap_column_weights(std::integral_constant<PsrLayout, PsrLayout::surround_7_1_4>{});
        adjacent_faces<PsrLayout::surround_7_1>();
        adjacent_faces<PsrLayout::surround_7_1_4>();
#endif
        grouped_motion(std::nullopt);
        grouped_motion(PsrLayout::surround_5_1_4);
        grouped_motion(PsrLayout::surround_7_1);
        grouped_motion(PsrLayout::surround_7_1_4);
#endif
        virtual_sides(PsrLayout::surround_5_1_4, equator5, virtual5, folds5);
        virtual_sides(PsrLayout::surround_7_1_4, equator7, virtual7, folds7);
        upper_motion<std::nullopt>(hull51, hemisphere(equator5, heights51));
        upper_motion<PsrLayout::surround_5_1_4>(upper54, hemisphere(equator5, heights));
        upper_motion<PsrLayout::surround_7_1_4>(upper74, hemisphere(equator7, heights));
        struct Target { Layout layout; unsigned full_band; };
        for (const auto& [layout, n] : {Target{std::nullopt, 5}, Target{PsrLayout::surround_7_1, 7},
                                        Target{PsrLayout::surround_5_1_4, 9}, Target{PsrLayout::surround_7_1_4, 11}}) {
            distance(layout, n);
            angular(layout);
            spread_boundaries(layout);
            cap_motion(layout);
            ray_motion(layout);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
