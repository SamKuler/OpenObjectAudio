// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/asf_decoder.hpp"
#include "../src/ac4/oamd.hpp"

#include <bitset>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using ooa::ac4::OamdState;
using Data = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

Data pack(std::string_view fields) {
    Data bytes;
    unsigned bit = 0;
    for (char c : fields) {
        if (c == ' ') continue;
        CHECK(c == '1' || c == '0');
        if (!(bit % 8)) bytes.push_back(0);
        if (c == '1') bytes.back() |= static_cast<std::uint8_t>(0x80U >> (bit % 8));
        ++bit;
    }
    return bytes;
}

void reject(OamdState& state, std::span<const std::uint8_t> data, unsigned objects, bool independent,
            unsigned samples = 2048, bool unsupported = false, std::optional<unsigned> lfe = std::nullopt) {
    try {
        (void)state.decode(data, objects, independent, samples, independent, lfe);
    } catch (std::string_view error) {
        CHECK(error.starts_with("unsupported ") == unsupported);
        return;
    }
    CHECK(false);
}

void motion() {
    // Self-authored separate OAMD. One timeline followed by all three
    // updates of signal 0, then all three updates of signal 1.
    const auto packet = pack(
        "1 1 0 0 1 10 11 011 000000 01 000011 11 1 0111 001011 11 0 00101010101 "
        "0 0 10 0 001110 00101 000000 111111 0 1111 1 1 0 "
        "0 0 0 0 0 001111 0 1 001 1 011 100 011 0 "
        "0 1 1 0 "
        "0 0 0 11 011111 000000 1 1111 1 1 0 "
        "0 0 0 0 11 0 0 0 111110 011111 0 0111 1 1 0 "
        "1 0");
    OamdState state;
    for (std::size_t end = 0; end < packet.size(); ++end)
        reject(state, std::span(packet).first(end), 2, true);
    const auto updates = state.decode(packet, 2, true, 2048, true);
    constexpr unsigned samples[]{24, 120, 376}, ramps[]{512, 1001, 341};
    CHECK(updates.size() == 6);
    for (unsigned i = 0; i < 6; ++i) {
        const auto& u = updates[i];
        CHECK(u.signal_index == i % 2 && u.sample_offset == samples[i / 2]);
        CHECK(u.ramp_samples == ramps[i / 2] && u.active == (i != 5));
    }
    // Same-time gain inheritance crosses signals, even when signal 0
    // changes its gain between updates and the bitstream is object-major.
    CHECK(std::abs(updates[0].gain - 1.1220184543019633) < 1e-14);
    CHECK(std::abs(updates[2].gain - 0.8912509381337456) < 1e-14);
    CHECK(updates[1].gain == updates[0].gain && updates[3].gain == updates[2].gain);
    CHECK(updates[0].priority == 5.0 / 31 && updates[1].priority == 1);
    CHECK(updates[0].x == 0 && updates[0].y == 1 && updates[0].z == -1);
    CHECK(updates[1].x == 0.5 && updates[1].y == 0 && updates[1].z == 1);
    CHECK(updates[2].x == 3.0 / 62 && updates[2].y == 58.0 / 62 && updates[2].z == -12.0 / 15);
    CHECK(updates[3].x == 1 && updates[3].y == 0.5 && updates[3].z == -7.0 / 15);
    CHECK(updates[4].gain == updates[2].gain && updates[4].x == updates[2].x);
    CHECK(updates[5].gain == 0 && updates[5].priority == 0);
    CHECK(updates[5].x == 0.5 && updates[5].y == 0.5 && updates[5].z == 0);

    // An AU with no updates preserves the predictor. A failed AU also
    // leaves both objects intact, even after reading the first object.
    CHECK(state.decode(pack("0 1 0 000"), 2, false, 2048, false).empty());
    CHECK(state.decode(pack("0 1 0 000"), 2, true, 2048, false).empty());
    reject(state, pack("0 1 0 000"), 2, true); // I-frame even after earlier updates.
    reject(state, pack("0 1 0 001 000000 00 1 0 0 1 1 0"), 2, false, 2048, true);
    const auto next = state.decode(pack(
        "0 1 10 10 001 000001 10 "
        "0 1 0 1 001 1 100 011 100 0 "
        "0 0 1 0 0 0 011111 011111 1 0000 0 001 000 0 0000 0"), 2, false, 2048, false);
    CHECK(next.size() == 2 && next[0].sample_offset == 40 && next[0].ramp_samples == 1536);
    CHECK(next[0].x == 0 && next[0].y == 61.0 / 62 && next[0].z == -1);
    CHECK(next[0].gain == updates[4].gain && next[0].priority == 1);
    CHECK(next[1].active && next[1].gain == 1 && next[1].priority == 1);
}

void precision() {
    OamdState state;
    // One-byte tables with each flag in isolation. The Z increment is
    // added to the signed base, even for a negative zero sign code.
    const auto axes = state.decode(pack(
        "0 1 0 001 000000 00 "
        "0 1 011111 011111 0 0000 1 1 1 0000 0 1 001 10 0 "
        "0 1 011111 011111 0 0000 1 1 1 0000 0 1 010 00 0 "
        "0 1 011111 011111 0 0000 1 1 1 0000 0 1 100 01 0"), 3, true, 2048, true);
    CHECK(axes.size() == 3);
    CHECK(axes[0].x == 154.0 / 310 && axes[0].y == .5 && axes[0].z == 0);
    CHECK(axes[1].x == .5 && axes[1].y == 156.0 / 310 && axes[1].z == 0);
    CHECK(axes[2].x == .5 && axes[2].y == .5 && axes[2].z == 2.0 / 75);

    // Absolute (11,42,-4), full reuse, zone-only update, then a delta
    // of (-4,+3,+2) from the standard grid with new fifths (-1,+1,+2).
    const auto motion = state.decode(pack(
        "0 1 0 100 000000 00 000001 00 000010 00 000011 00 "
        "0 1 001011 101010 0 0100 1 1 1 0001 0 1 111 01 11 00 0 0000 "
        "0 1 1 0 "
        "0 1 0 1 010 1 0 "
        "0 1 0 1 001 1 100 011 010 1 0001 0 1 111 10 00 01 0 0000"), 1, true, 2048, true);
    CHECK(motion.size() == 4);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(motion[i].x == 57.0 / 310 && motion[i].y == 208.0 / 310);
        CHECK(motion[i].z == -19.0 / 75);
    }
    CHECK(motion[3].x == 34.0 / 310 && motion[3].y == 226.0 / 310 && motion[3].z == -8.0 / 75);
    CHECK(state.decode(pack("0 1 0 000"), 1, false, 2048, false).empty());
    const auto next = state.decode(pack("0 1 0 001 000000 00 0 1 0 1 001 1 001 111 111 0"),
                                   1, false, 2048, false);
    CHECK(next.size() == 1);
    CHECK(next[0].x == 8.0 / 62 && next[0].y == 44.0 / 62 && next[0].z == -3.0 / 15);
}

void neutral_object_metadata() {
    // §6.2.8.10. The LFE and inactive signal have no b_ext_prec_pos
    // bit. The next two points omit and request refinement respectively.
    const auto packet = pack(
        "1 0 001 000001 01 "
        "0 1 1 0000 0 0 000000 "
        "1 1 0000 0 0 000000 "
        "0 1 001011 101010 0 0100 1 1 1 0000 0 0 0 00000 "
        "0 1 011111 011111 1 0000 1 1 1 0000 0 1 001 00 0 "
        "0 10101");
    ooa::BitReader bits(packet);
    ooa::ac4::OamdSchedule schedule;
    OamdState state;
    const auto first = state.decode_downmix(bits, 4, true, 2048, true, 1, schedule);
    CHECK(first.size() == 4 && first[0].gain == 1 && !first[0].elevation);
    CHECK(!first[1].active && first[1].gain == 0);
    CHECK(first[2].x == 11.0 / 62 && first[2].y == 42.0 / 62 && first[2].z == -4.0 / 15);
    CHECK(first[3].x == 156.0 / 310);
    std::uint64_t tail;
    CHECK(bits.read(5, tail) && tail == 0b10101);

    // A table without new coordinates preserves the refined position on reuse.
    const auto reuse = pack("1 0 001 000000 00  0 1 0  1 0  0 1 1 0  0 1 1 1 0000 0 0 0 00000  0");
    ooa::BitReader next(reuse);
    const auto held = state.decode_downmix(next, 4, false, 2048, false, 1, schedule);
    CHECK(held.size() == 4 && held[3].x == first[3].x);
}

void precision_boundaries() {
    OamdState state;
    // An absolute code of 63 saturates to 62 before the refinement.
    // The next delta overshoots all three walls by one step, so the
    // inward two-fifths corrections still leave the result on the walls.
    const auto edges = state.decode(pack(
        "0 1 0 010 000000 00 000001 00 "
        "0 1 111111 000000 0 1111 1 1 1 0001 0 1 111 11 01 01 0 0000 "
        "0 1 0 1 001 1 001 111 111 1 0001 0 1 111 11 01 01 0 0000"), 1, true, 2048, true);
    CHECK(edges.size() == 2);
    CHECK(edges[0].x == 308.0 / 310 && edges[0].y == 2.0 / 310 && edges[0].z == -73.0 / 75);
    CHECK(edges[1].x == 1 && edges[1].y == 0 && edges[1].z == -1);

    const std::string update = "0 1 0 001 000000 00 0 1 0 1 001 0 011111 011111 1 0000 1 ";
    reject(state, pack(update + "0001 0 1 111 00"), 1, false); // Two bytes declared.
    reject(state, pack(update + "0000 0 1 111 00 10 01 0 0000"), 1, false); // Values exceed table.
    reject(state, pack(update + "0000 0 1 001 00 1 011"), 1, false); // Headphone bits outside table.
    for (const auto fields : {"0000 0 0 0 00001",                  // Reserved bit without precision.
                              "0001 0 0 0 00000 00000000",         // Reserved byte without precision.
                              "0000 0 0 1 101 01",                 // Nonzero tail after headphone data.
                              "0000 1 0 0 00001",                  // Nonzero tail after trim override.
                              "0001 0 1 111 00 10 01 1 101 1",    // Nonzero tail after both tools.
                              "0001 0 1 111 00 10 01 0 0001",     // Reserved bit.
                              "0001 0 1 001 00 0 00000000"})      // Reserved byte.
        reject(state, pack(update + fields), 1, false, 2048, true);
    reject(state, pack("0 1 0 001 000000 00 0 1 1 1 0000 0 1 001 01 0"), 1, false, 2048, true);

    // Rejected updates leave the clipped predictors intact. An empty
    // presence mask has zero residuals and two bits of alignment.
    const auto back = state.decode(pack("0 1 0 001 000000 00 0 1 0 1 001 1 111 001 001 1 0000 0 1 000 0 00"),
                                   1, false, 2048, false);
    CHECK(back.size() == 1);
    CHECK(back[0].x == 61.0 / 62 && back[0].y == 1.0 / 62 && back[0].z == -14.0 / 15);
}

void warp_history() {
    // Table 113. Refined Y = (30 + 2/5)/62, then reuse with another
    // headphone mode. Only the delivered positions are doubled.
    const std::string warp = "1 1 0 1 0 1 01 00 01 0 ";
    OamdState state;
    const auto first = state.decode(pack(warp +
        "1 0 010 000000 00 000001 01 "
        "0 1 001011 011110 1 0000 1 1 1 0001 0 1 010 01 1 11 1 00000 "
        "0 1 1 1 0000 0 0 1 10 1 00"), 1, true, 2048, true);
    CHECK(first.size() == 2 && first[0].y == 304.0 / 310 && first[1].y == first[0].y);
    CHECK(first[1].sample_offset == 32 && first[1].ramp_samples == 512);

    // One fifth of a step beyond the supported boundary. Failure must
    // leave the unadjusted, refined predictor available for the next AU.
    const std::string delta = "1 0 001 000000 00 0 1 0 1 001 1 000 001 000 ";
    reject(state, pack(warp + delta + "1 0000 0 1 010 00 0"), 1, false, 2048, true);
    const auto held = state.decode(pack("0 1 0 001 000000 00 0 1 1 0"), 1, false, 2048, false);
    CHECK(held[0].y == 152.0 / 310);
    const auto wall = state.decode(pack(warp + delta + "0"), 1, false, 2048, false);
    CHECK(wall[0].y == 1);
    const auto inactive = state.decode(pack(warp + "1 0 001 000000 00 1 1 0000 0 1 000 000"),
                                       1, false, 2048, false);
    CHECK(!inactive[0].active && inactive[0].y == .5);
}

void trim_history() {
    // 18 bytes. All nine configurations use surround -6 dB and height
    // -15 dB. The first point reaches the upper rear corner after warp.
    const std::string prefix = "1 1 0 1 1 111 000 1 01 00 10 ";
    const std::string cfg = "00 00110 1000 1110 ";
    std::string table = prefix;
    for (int i = 0; i < 8; ++i) table += cfg;
    const std::string data =
        "0 0 1 0 011 000000 00 000001 00 000010 00 "
        "0 1 000000 011111 1 1111 1 1 0 "
        "0 1 1 1 0000 10000000 "              // Exempt only the second update.
        "0 1 1 0 "
        "0 0 0 11 111111 000000 1 0000 1 1 0 " // Copy the first object's coded gain.
        "0 1 1 0 0 1 1 0";
    OamdState state;
    const auto result = state.decode(pack(table + cfg + data), 2, true, 2048, true);
    CHECK(result.size() == 6);
    CHECK(std::abs(result[0].gain - std::pow(10., -21. / 20)) < 1e-14);
    CHECK(result[2].gain == 1 && result[4].gain == result[0].gain);
    for (unsigned i = 0; i < 6; i += 2)
        CHECK(result[i].y == 1 && result[i + 1].gain == 1);

    // Reject the ninth configuration independently of reserved codes.
    reject(state, pack(table + "00 00110 1000 1111 " + data), 2, true, 2048, true);
    for (const auto* row : {"00 00110 0011 1110 ", "00 00110 1000 0000 ", "00 00101 0100 1110 "}) {
        // Uniform but reserved surround, reserved height, or stereo centre.
        std::string invalid = prefix;
        for (int i = 0; i < 9; ++i) invalid += row;
        reject(state, pack(invalid + data), 2, true, 2048, true);
    }
    // The next frame reuses the original gain and position.
    const auto held = state.decode(pack("0 1 0 001 000000 00 0 1 1 0 0 1 1 0"), 2, false, 2048, false);
    CHECK(held[0].y == .5 && held[0].gain == 1 && held[1].gain == 1);
}

void zone_controls() {
    OamdState state;
    state.set_bind_zones(true);
    // Table 103 transmits snap, elevation disable, mask presence. A new
    // zone group replaces all three properties, even with PART_REUSE.
    const auto u = state.decode(pack(
        "0 1 0 111 000000 00 000001 00 000010 00 000011 00 000100 00 000101 00 000110 00 "
        "0 1 001011 101010 0 0100 0 111 110 1 0 "   // Proscenium, no height, snap.
        "0 1 0 1 001 1 001 010 111 0 "             // Position only.
        "0 1 0 1 010 0 100 0 "                     // Snap only.
        "0 1 0 1 010 0 010 0 "                     // Height disabled.
        "0 1 0 1 010 0 001 100 0 "                 // Screen only.
        "0 1 0 1 010 1 0 "                         // Group defaults.
        "0 1 0 1 010 0 111 011 0"), 1, true, 2048, true);
    CHECK(u.size() == 7);
    CHECK(u[0].zone_mask == 6 && !u[0].elevation && u[0].snap);
    CHECK(u[1].zone_mask == 6 && !u[1].elevation && u[1].snap);
    CHECK(u[1].x == 12.0 / 62 && u[1].y == 44.0 / 62 && u[1].z == -5.0 / 15);
    CHECK(u[2].zone_mask == 0 && u[2].elevation && u[2].snap);
    CHECK(u[3].zone_mask == 0 && !u[3].elevation && !u[3].snap);
    CHECK(u[4].zone_mask == 4 && u[4].elevation && !u[4].snap);
    CHECK(u[5].zone_mask == 0 && u[5].elevation && !u[5].snap);
    CHECK(u[6].x == u[1].x && u[6].y == u[1].y && u[6].z == u[1].z);

    // Empty and rejected AUs leave the last complete group available.
    CHECK(state.decode(pack("0 1 0 000"), 1, false, 2048, false).empty());
    reject(state, pack("0 1 0 001 000000 00 0 1 0 1 010 0 001 111 0"), 1, false, 2048, true);
    reject(state, pack("0 1 11 00001 001 000000 00 0 1 0 1 010 0 001 1"), 1, false); // One mask bit.
    const auto reuse = pack("0 1 0 001 000000 00 0 1 1 0");
    state.set_bind_zones(false);
    reject(state, reuse, 1, false, 2048, true);
    state.set_bind_zones(true);
    const auto next = state.decode(reuse, 1, false, 2048, false);
    CHECK(next.size() == 1 && next[0].zone_mask == 3 && !next[0].elevation && next[0].snap);

    // Table 99 DEFAULT clears the zone and snap and disables elevation.
    // Reusing render metadata on reactivation keeps that height setting.
    const auto reset = state.decode(pack(
        "0 1 0 011 000000 00 000001 00 000010 00 "
        "1 0 "
        "0 0 1 1 0 "
        "0 1 0 1 010 0 000 0"), 1, false, 2048, false);
    CHECK(reset.size() == 3 && !reset[0].active && reset[1].active && reset[1].gain == 1);
    CHECK(reset[0].zone_mask == 0 && !reset[0].elevation && !reset[0].snap);
    CHECK(reset[1].zone_mask == 0 && !reset[1].elevation && !reset[1].snap);
    CHECK(reset[2].zone_mask == 0 && reset[2].elevation && !reset[2].snap);
}

void width_controls() {
    using Width = std::array<double, 3>;
    constexpr Width xyz{0, 6.0 / 31, 1}, radial{17.0 / 31, 17.0 / 31, 17.0 / 31};
    OamdState state;
    state.set_bind_zones(true);
    state.set_bind_divergence(true);
    const auto initial = pack(
        "0 1 0 001 000000 00 "
        "0 1 011111 000000 1 0000 1 0 1001 1 00000 00110 11111 00 11 0");
    reject(state, initial, 1, true, 2048, true); // Width requires its own opt-in.
    state.set_bind_width(true);
    const auto first = state.decode(initial, 1, true, 2048, true);
    CHECK(first.size() == 1 && first[0].width == xyz && first[0].divergence == 1);

    // A failed group must leave both predictors intact, even if the error
    // occurs after the width, in the following divergence field.
    const auto invalid = pack("0 1 0 001 000000 00 0 1 0 1 100 0 1001 0 10001 10 000000 0");
    reject(state, invalid, 1, false, 2048, true);
    for (std::size_t end = 0; end < initial.size(); ++end)
        reject(state, std::span(initial).first(end), 1, true);
    CHECK(state.decode(pack("0 1 0 000"), 1, false, 2048, false).empty());

    const auto u = state.decode(pack(
        "0 1 0 111 000000 00 000001 00 000010 00 000011 00 000100 00 000101 00 000110 00 "
        "0 1 1 0 "                             // Full reuse across AUs.
        "0 1 0 1 010 0 100 0 "                 // Change snap only.
        "0 1 0 1 100 0 1001 0 10001 01 0 "     // Radial width, reuse divergence.
        "0 1 0 1 100 0 1000 00 11 0 "         // Divergence without width.
        "0 1 0 1 100 0 0001 0 10001 0 "       // Width without divergence.
        "0 1 0 1 100 1 0 "                     // Other group defaults.
        "0 1 0 1 100 0 0001 0 11111 0"), 1, false, 2048, false);
    CHECK(u.size() == 7);
    CHECK(u[0].width == xyz && !u[0].snap && u[0].divergence == 1);
    CHECK(u[1].width == xyz && u[1].snap && u[1].divergence == 1);
    CHECK(u[2].width == radial && u[2].snap && u[2].divergence == 1);
    CHECK(u[3].width == Width{} && u[3].divergence == 1);
    CHECK(u[4].width == radial && !u[4].divergence);
    CHECK(u[5].width == Width{} && !u[5].divergence);
    CHECK((u[6].width == Width{1, 1, 1}));

    const auto restart = state.decode(pack(
        "0 1 0 010 000000 00 000001 00 1 0 0 0 1 1 0"), 1, false, 2048, false);
    CHECK(restart.size() == 2 && !restart[0].active && restart[1].active);
    CHECK(restart[0].width == Width{} && restart[1].width == Width{});
}

constexpr double infinity = std::numeric_limits<double>::infinity();

bool anchors(const ooa::ac4::ObjectUpdate& u, double screen, double exponent, double distance) {
    return u.screen_factor == screen && u.depth_exponent == exponent && u.distance_factor == distance;
}

void anchor_controls() {
    OamdState state;
    state.set_bind_zones(true);
    state.set_bind_divergence(true);
    state.set_bind_width(true);
    const std::string start = "0 1 0 001 000000 00 0 1 001011 101010 0 0100 1 0 ";
    reject(state, pack(start + "0010 000 00 0"), 1, true, 2048, true);
    reject(state, pack(start + "0100 1 0"), 1, true, 2048, true);
    state.set_bind_anchors(true);

    // Table 108 gives the finite entries explicitly, including the jump
    // from 25.1 to 50.1 at the end of the code range.
    constexpr unsigned tenths[]{11, 13, 16, 20, 25, 32, 40, 50, 63, 79, 100, 126, 158, 200, 251, 501};
    for (unsigned code = 0; code < 16; ++code) {
        const auto packet = pack(start + "0100 0 " + std::bitset<4>(code).to_string() + " 0");
        const auto d = state.decode(packet, 1, true, 2048, true);
        CHECK(d.size() == 1 && anchors(d[0], 0, 0, tenths[code] / 10.0));
    }

    // Non-default master screen size, radial width, smallest screen and
    // depth codes, largest finite distance, then short-form divergence.
    const auto initial = pack(
        "1 0 00101 0 0 1 0 001 000000 00 "
        "0 1 001011 101010 0 0100 1 0 1111 0 11111 000 00 0 1111 00 11 0");
    const auto first = state.decode(initial, 1, true, 2048, true);
    CHECK(first.size() == 1 && anchors(first[0], .125, .25, 50.1));
    CHECK(first[0].width[0] == 1 && first[0].divergence == 1);
    CHECK(first[0].x == 11.0 / 62 && first[0].y == 42.0 / 62 && first[0].z == -4.0 / 15);

    // A short independent packet and a new screen with a missing finite
    // distance code must both leave the last complete update available.
    for (std::size_t end = 0; end < initial.size(); ++end)
        reject(state, std::span(initial).first(end), 1, true);
    reject(state, pack("0 1 0 001 000000 00 0 1 0 1 100 0 0110 101 10 0"), 1, false);
    CHECK(state.decode(pack("0 1 0 000"), 1, false, 2048, false).empty());
    const auto u = state.decode(pack(
        "0 1 0 111 000000 00 000001 00 000010 00 000011 00 000100 00 000101 00 000110 00 "
        "0 1 1 0 "                             // Reuse across AUs.
        "0 1 0 1 001 1 001 010 111 0 "         // Position only.
        "0 1 0 1 100 0 1100 1 01 0 "           // Infinity, reuse divergence.
        "0 1 0 1 100 0 0010 111 01 0 "         // Screen only.
        "0 1 0 1 100 1 0 "                     // Group defaults.
        "0 1 0 1 100 0 0110 010 10 0 1011 0 "
        "0 1 0 1 010 0 100 0"), 1, false, 2048, false); // Snap only.
    CHECK(u.size() == 7);
    CHECK(anchors(u[0], .125, .25, 50.1) && anchors(u[1], .125, .25, 50.1));
    CHECK(u[1].x == 12.0 / 62 && u[1].y == 44.0 / 62 && u[1].z == -5.0 / 15);
    CHECK(anchors(u[2], 0, 0, infinity) && u[2].divergence == 1 && !u[2].width[0]);
    CHECK(anchors(u[3], 1, .5, 0) && !u[3].divergence);
    CHECK(anchors(u[4], 0, 0, 0));
    CHECK(anchors(u[5], .375, 1, 12.6) && !u[5].snap);
    CHECK(anchors(u[6], .375, 1, 12.6) && u[6].snap);

    const auto restart = state.decode(pack(
        "0 1 0 011 000000 00 000001 00 000010 00 "
        "1 0 0 0 1 1 0 0 1 0 1 100 0 0110 011 11 0 0000 0"), 1, false, 2048, false);
    CHECK(restart.size() == 3 && !restart[0].active && restart[1].active);
    CHECK(anchors(restart[0], 0, 0, 0) && anchors(restart[1], 0, 0, 0));
    CHECK(anchors(restart[2], .5, 2, 1.1));
    const auto independent = state.decode(pack(start + "0001 0 01010 0"), 1, true, 2048, true);
    CHECK(independent.size() == 1 && anchors(independent[0], 0, 0, 0));
}

void ajoc_controls() {
    // Downmix and upmix share timing only. LFE receives table 99 DEFAULT
    // without consuming the following dynamic object's rendering fields.
    const auto packet = pack(
        "1 0 001 000001 01 0 1 0 0 1 011111 000000 1 0000 0 001 101 0 0111 0 11111 000 01 0 0101 0 0 "
        "0 1 0 1 0 0 1 011111 000000 1 0000 0 100 0 0111 1 00101 11111 00000 111 10 1 0 10101");
    ooa::BitReader bits(packet);
    ooa::ac4::OamdSchedule schedule;
    OamdState downmix, upmix;
    for (auto* state : {&downmix, &upmix}) {
        state->set_bind_zones(true);
        state->set_bind_divergence(true);
        state->set_bind_width(true);
        state->set_bind_anchors(true);
    }
    const auto d = downmix.decode_downmix(bits, 2, true, 2048, true, 1, schedule);
    const auto u = upmix.decode_upmix(bits, 2, true, 2048, true, true, &schedule);
    std::uint64_t tail;
    CHECK(bits.read(5, tail) && tail == 0b10101);
    CHECK(d.size() == 2 && u.size() == 2);
    CHECK(d[0].active && !d[0].elevation && !d[0].snap && d[0].zone_mask == 0);
    CHECK(u[0].active && !u[0].elevation && !u[0].snap && u[0].zone_mask == 0);
    CHECK(d[1].zone_mask == 5 && d[1].elevation && !d[1].snap);
    CHECK(u[1].zone_mask == 0 && u[1].elevation && u[1].snap);
    using Width = std::array<double, 3>;
    CHECK(d[0].width == Width{} && u[0].width == Width{});
    CHECK((d[1].width == Width{1, 1, 1}));
    CHECK((u[1].width == Width{5.0 / 31, 1, 0}));
    CHECK(anchors(d[0], 0, 0, 0) && anchors(u[0], 0, 0, 0));
    CHECK(anchors(d[1], .125, .5, 3.2) && anchors(u[1], 1, 1, infinity));
    CHECK(u[1].sample_offset == 32 && u[1].ramp_samples == 512);

    const auto reused = pack("1 0 001 000000 00 0 1 0 0 1 1 0 0 0 1 0 1 0 0 1 1 0");
    ooa::BitReader next(reused);
    const auto dd = downmix.decode_downmix(next, 2, false, 2048, false, 1, schedule);
    const auto uu = upmix.decode_upmix(next, 2, false, 2048, false, true, &schedule);
    CHECK(dd.size() == 2 && dd[1].width == d[1].width);
    CHECK(uu.size() == 2 && uu[1].width == u[1].width);
    CHECK(anchors(dd[1], .125, .5, 3.2) && anchors(uu[1], 1, 1, infinity));
}

void ajoc_static_prefix() {
    // The second bed input and the dynamic point inherit -6 dB from
    // the first bed input. Only the point carries position and zone data.
    const auto packet = pack("1 0 001 000001 01 "
                             "0 0 0 0 010100 0  0 0 0 11 0  0 0 0 11 111110 000000 1 0000 1 1 0  0 10101");
    ooa::BitReader bits(packet);
    OamdState downmix;
    ooa::ac4::OamdSchedule schedule;
    const auto d = downmix.decode_downmix(bits, 3, true, 2048, true, 2, schedule);
    CHECK(d.size() == 3 && std::abs(d[0].gain - std::pow(10.0, -6.0 / 20)) < 1e-14);
    CHECK(d[1].gain == d[0].gain && d[2].gain == d[0].gain);
    CHECK(!d[0].elevation && !d[1].elevation && d[2].elevation && d[2].x == 1);
    std::uint64_t next;
    CHECK(bits.read(5, next) && next == 0b10101);

    // Disable all signals, then give an incomplete size, a short body
    // or a count larger than the whole downmix. Reject the entire update.
    for (const auto* bad : {"0001", "0010 1 010 1111", "0000 1 100 0000"}) {
        const auto malformed = pack(std::string("1 0 001 000000 00 1 0 1 0 1 0 1 ") + bad);
        ooa::BitReader input(malformed);
        try {
            (void)downmix.decode_downmix(input, 3, false, 2048, false, 2, schedule);
            CHECK(false);
        } catch (std::string_view) {}
    }
    const auto reuse = pack("1 0 001 000000 00 0 1 0 0 1 0 0 1 1 0 1 0000 1 010 1101 10101");
    ooa::BitReader bound(reuse);
    const auto held = downmix.decode_downmix(bound, 3, false, 2048, false, 2, schedule);
    CHECK(held.size() == 3 && held[0].gain == d[0].gain && held[1].gain == d[1].gain && held[2].x == 1);
    CHECK(bound.read(5, next) && next == 0b10101);
}

void levels_and_clock() {
    OamdState state;
    const auto updates = state.decode(pack(
        "0 1 10 0 001 000000 00 "
        "0 0 0 0 000000 000000 000000 0 0000 1 1 0 "
        "0 0 0 0 111111 000000 000000 0 0000 1 1 0 "
        "0 0 0 10 000000 000000 0 0000 1 1 0 "
        "0 0 11 10000 000000 000000 0 0000 1 1 0 "
        "0 1 000000 000000 0 0000 1 1 0"), 5, true, 2048, true);
    CHECK(updates.size() == 5 && updates[0].sample_offset == 16 && !updates[0].ramp_samples);
    CHECK(std::abs(updates[0].gain - 5.623413251903491) < 1e-14);
    CHECK(std::abs(updates[1].gain - 0.0035481338923357532) < 1e-15);
    CHECK(updates[2].active && updates[2].gain == 0 && updates[2].priority == 1);
    CHECK(updates[3].gain == 1 && updates[3].priority == 16.0 / 31);
    CHECK(updates[4].gain == 1 && updates[4].priority == 1);

    // 29.97 fps. The last PCM sample of a 1602-sample output AU is
    // outside a 1601-sample AU. The coded ramp can extend into the next AU.
    const auto edge = pack("0 1 11 00001 001 110010 11 1 1111 1 0");
    reject(state, edge, 1, true, 1601);
    const auto valid = state.decode(edge, 1, true, 1602, true);
    CHECK(valid.size() == 1 && valid[0].sample_offset == 1601 && valid[0].ramp_samples == 2048);
}

void boundaries() {
    OamdState state;
    reject(state, pack("0 1 0 001 000000 00 0 1 1 0"), 1, false); // No previous AU.
    reject(state, pack("0 1 0 000"), 1, true);
    reject(state, pack("0 1 0 010 000001 00 000001 00 1 0 1 0"), 1, true);
    reject(state, pack("0 1 0 010 000010 00 000001 00 1 0 1 0"), 1, true);
    reject(state, pack("0 1 0 001 000000 00 0 0 0 11 000000 000000 0 0000 1 1 0"), 1, true);
    reject(state, pack("0 1 0 001 000000 00 1 0 00000000"), 1, true);
    reject(state, pack("1 1 0 1 1 000 00000000"), 1, true); // Two common bytes declared.
    reject(state, pack("0 1 0 001 000000 00 1 1 0001 00000000"), 1, true);

    // Keep a complete timing block and point after each table. A
    // missing schedule would also fail even if a control went unnoticed.
    const auto common = [](const char* table) {
        return pack(std::string("1 1 0 1 ") + table + " 1 0 001 000011 01 0 1 011111 000000 1 0000 1 1 0");
    };
    for (const auto* table : {"0 00000000", "0 01000000", "0 10000010", // Empty or trim disabled.
                              "0 00100000", "0 00100110", "0 00101000", "0 00101100", // Table 120a.
                              "0 01001000", "1 000 01001001 10000000",  // With empty bed header.
                              "1 000 10100010 10101000"}) {             // Warp then FAR with tracking off.
        const auto updates = state.decode(common(table), 1, true, 2048, true);
        CHECK(updates.size() == 1 && updates[0].sample_offset == 96 && updates[0].x == .5);
    }
    for (const auto* table : {"0 00000001",           // Reserved bit.
                              "1 000 00000000 00000000", // Extra byte.
                              "0 10000000",           // Default trim.
                              "1 000 10000101 11111111", // Explicit per-layout defaults.
                              "0 11000010",           // Reserved warp.
                              "0 10001010",           // Reserved bit inside trim.
                              "0 01100000",           // Stereo mix.
                              "0 01010000",           // Immersive mix.
                              "0 00110000",           // Reserved headphone mode.
                              "0 00100001"})          // Nonzero tail after stereo mode.
        reject(state, common(table), 1, true, 2048, true);
    reject(state, common("0 01001001"), 1, true); // Missing tracking bit after NEAR.
    reject(state, common("0 10100011"), 1, true); // Missing bed mix flags.
    reject(state, common("0 10100100"), 1, true); // Missing first custom trim entry.
    reject(state, common("0 10100101"), 1, true); // Only the first of nine default entries fits.
    for (const auto fields : {"0 0",
                              "0 1 0 001 000000 00 0 1 000000 000000 0 0000 0 100 1 0",
                              "0 1 0 001 000000 00 0 1 000000 000000 0 0000 0 001 100 1 0",
                              "0 1 0 001 000000 00 0 1 000000 000000 0 0000 1 0 0001 0 11111 0"})
        reject(state, pack(fields), 1, true, 2048, true);
}

void direct_assignments() {
    using Decoder = ooa::ac4::AsfDecoder;
    const auto submit = [](Decoder& decoder, const Data& raw) {
        const auto info = ooa::inspect_ac4_sample(raw);
        CHECK(info.status == ooa::Ac4Status::frame_ready);
        return decoder.decode_objects({info, raw, 0, false}, true, false, true);
    };

    // Part 2 §6.2.1.11. Two stereo elements consume four static objects.
    // Keep the audio, metadata and physical slot widths unchanged.
    const auto stereo = [](const std::string& first, const std::string& second) {
        auto raw = pack("10 0000000000 0 1 1101 1 1 00 1 10 001 0 0000000000 0 000 00 0 1 00 "
                        "10 0 00 0 1 1 01 0 010 " + first + " 00 1 10 0 010 " + second +
                        " 00 1 11 000 0 00 000 00000000011 00000000110 00000001101 00000001101");
        constexpr std::uint8_t body[]{
        0x60, 0x04, 0x00, 0xce, 0x72, 0x02, 0x0a, 0x12, 0x40, 0x00, 0x12, 0x08,
        0x48, 0x42, 0x17, 0x5c, 0x02, 0x15, 0x5b, 0x00, 0x00, 0x20, 0x00, 0x12,
        0x08, 0x48, 0x42, 0x16, 0x5d, 0x02, 0x1a, 0x1a, 0x00, 0x00, 0x20};
        raw.insert(raw.end(), std::begin(body), std::end(body));
        return raw;
    };
    const std::string pair = "0111 000", isf = "0011 000", bed_tail = "010", isf_tail = "0010";
    Decoder beds;
    const auto two = submit(beds, stereo(pair, pair));
    CHECK(two.error.empty() && two.pcm.size() == 4*2048 && two.slots.size() == 4);
    for (unsigned i = 0; i < 4; ++i) {
        const auto& s = std::get<ooa::OamdBedSlot>(two.slots[i]);
        CHECK(s.instance == i/2 && s.speaker == (i%2 ? ooa::OamdSpeaker::right : ooa::OamdSpeaker::left));
    }
    Decoder spatial;
    const auto four = submit(spatial, stereo(isf, isf_tail));
    CHECK(four.error.empty() && four.pcm == two.pcm && four.slots.size() == 4);
    CHECK(std::get<ooa::OamdIsfSlot>(four.slots[3]).ring == ooa::OamdRing::upper);

    for (const auto& raw : {stereo(bed_tail, pair), stereo(isf, bed_tail), stereo(pair, bed_tail),
                            stereo(isf, pair), stereo(pair, isf), stereo("0111 001", bed_tail),
                            stereo("0111 010", bed_tail), stereo("000 0000", pair)}) {
        Decoder invalid;
        const auto r = submit(invalid, raw);
        CHECK(r.error.starts_with("unsupported ") && r.slots.empty() && r.pcm.empty());
    }

    // A dynamic signal, a stereo bed and another point with an explicit
    // LFE. The second AU refreshes group OAMD on dependent audio.
    const Data first{
        0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x45, 0xa3, 0x1d, 0x13, 0x83, 0x0e,
        0x70, 0x10, 0x03, 0x01, 0x80, 0x34, 0x06, 0x00, 0x90, 0x60, 0x04, 0x00,
        0xce, 0x72, 0x02, 0xda, 0xfc, 0xf0, 0x28, 0x40, 0xa1, 0xb1, 0xf9, 0xe0,
        0x00, 0x12, 0x08, 0x48, 0x42, 0x15, 0x5b, 0x02, 0x16, 0x5d, 0x00, 0x00,
        0x20, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x42, 0x1a, 0x1a, 0x00, 0x00,
        0x20, 0x00, 0x0a, 0x21, 0x08, 0x5d, 0x70, 0x00, 0x00, 0x20};
    const Data next{
        0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x45, 0xa3, 0x0d, 0x13, 0x81, 0x0e,
        0x30, 0x10, 0x03, 0x01, 0x80, 0x34, 0x06, 0x00, 0x90, 0x60, 0x04, 0x00,
        0xce, 0xd2, 0x02, 0xda, 0xfc, 0xf0, 0x28, 0x40, 0xa1, 0xb1, 0xf9, 0xe0,
        0x00, 0x12, 0x08, 0x48, 0x42, 0x15, 0x5b, 0x02, 0x16, 0x5d, 0x00, 0x00,
        0x20, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x42, 0x1a, 0x1a, 0x00, 0x00,
        0x20, 0x00, 0x0a, 0x21, 0x08, 0x5d, 0x70, 0x00, 0x00, 0x20};
    Decoder mixed;
    mixed.set_allow_direct_lfe(true);
    const auto a = submit(mixed, first);
    const auto b = submit(mixed, next);
    const std::vector<ooa::OamdSlot> expected{
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::lfe}, ooa::OamdDynamicSlot{0},
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::left}, ooa::OamdBedSlot{0, ooa::OamdSpeaker::right},
        ooa::OamdDynamicSlot{1}};
    for (const auto* block : {&a, &b}) {
        CHECK(block->error.empty() && block->slots == expected && block->pcm.size() == 5*2048);
        CHECK(block->updates.size() == 5);
        for (unsigned i = 0; i < 5; ++i) {
            const auto& u = block->updates[i];
            CHECK(u.signal_index == i && u.sample_offset == (block == &a ? 7u : 13u));
            CHECK(u.elevation == (i == 1 || i == 4));
        }
        CHECK(block->updates[1].x == 45./62 && block->updates[4].x == 44./62);
    }
    auto distributed = next;
    distributed[24] |= 0x20; // b_bed_object_chan_distribute in the OAMD substream.
    Decoder rejected;
    rejected.set_allow_direct_lfe(true);
    CHECK(submit(rejected, first).error.empty());
    const auto failed = submit(rejected, distributed);
    CHECK(failed.oamd_error && failed.error.starts_with("unsupported ") && failed.slots.empty());

    // Distribution applies to the L/R bed, independently of the
    // dynamic substream's LFE. Neither the reorder nor the PCM changes.
    Decoder named;
    named.set_allow_direct_lfe(true);
    named.set_allow_distributed_beds(true);
    const auto plain = submit(named, first);
    const auto enabled = submit(named, distributed);
    CHECK(plain.error.empty() && !plain.distribute_bed_channels && plain.pcm == a.pcm);
    CHECK(enabled.error.empty() && enabled.distribute_bed_channels && enabled.pcm == b.pcm);
    CHECK(enabled.slots == expected && enabled.updates.size() == 5);
    CHECK(enabled.updates[0].signal_index == 0 && enabled.updates[0].gain == b.updates[0].gain);
    CHECK(enabled.updates[2].signal_index == 2 && enabled.updates[2].sample_offset == 13);

    // A change to the standard mask selects another pair while
    // leaving the number of static objects and the audio payload intact.
    const Data start{
        0x80, 0x06, 0xf3, 0x16, 0x00, 0x00, 0x95, 0xa4, 0xc0, 0x04, 0xcc, 0x01,
        0x80, 0x00, 0x02, 0x60, 0x04, 0x00, 0x00};
    const Data continuation{
        0x80, 0x16, 0xd3, 0x16, 0x00, 0x00, 0x15, 0x24, 0xc0, 0x04, 0x4c, 0x00,
        0x00, 0x10, 0x0a, 0xce, 0x12, 0x08, 0x48, 0x42, 0x17};
    for (bool change : {false, true}) {
        auto part = continuation;
        if (change) part[9] = 0x20; // L/R to Ls/Rs.
        Decoder hfr;
        hfr.set_allow_hfr(true);
        const auto head = submit(hfr, start);
        CHECK(head.error.empty() && hfr.assembling() && head.slots.empty());
        const auto r = submit(hfr, part);
        CHECK(r.error.empty() == !change && !r.error.starts_with("unsupported "));
        CHECK(r.slots.empty() && r.pcm.empty());
    }
}

#ifdef OOA_HAVE_AC4_AJOC
void full_assignment() {
    // fixtures.ac4_adaptive.assigned_full(3, true, seq, bed_mask(8), 2)
    // with two Core bed signals. Full uses Ls/Rs and a dynamic difference
    // row. Only the first schedule is present in AU 1.
    using Decoder = ooa::ac4::AsfDecoder;
    const Data first{
        0xac, 0x40, 0x00, 0x38, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x53, 0x08,
        0x80, 0x1c, 0x21, 0x01, 0x05, 0x40, 0x0c, 0x12, 0x00, 0x64, 0x04, 0x00,
        0x00, 0x40, 0x08, 0x81, 0xef, 0x04, 0x28, 0x42, 0x17, 0x5c, 0x02, 0x15,
        0x5b, 0x1c, 0xe4, 0x05, 0x08, 0x83, 0xa0, 0x03, 0xf7, 0xdf, 0xff, 0xff,
        0xac, 0xc4, 0x7f, 0xa9, 0x06, 0x42, 0x27, 0xc8, 0xa7, 0x80, 0x00, 0x20};
    const Data hold{
        0xac, 0x40, 0x00, 0x2a, 0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x53, 0x08,
        0x81, 0x0c, 0x21, 0x01, 0x01, 0x40, 0x0c, 0x0b, 0x00, 0x64, 0x04, 0x00,
        0x00, 0x24, 0x08, 0x81, 0xee, 0x8c, 0x20, 0x42, 0xeb, 0x60, 0x42, 0xab,
        0x43, 0x9c, 0x82, 0xa4, 0x83, 0x97, 0x80, 0x00, 0x00, 0x20};
    const Data reuse{
        0xac, 0x40, 0x00, 0x2d, 0x80, 0x27, 0x53, 0x10, 0x00, 0x00, 0x53, 0x08,
        0x81, 0x0c, 0x21, 0x01, 0x01, 0x40, 0x0c, 0x0c, 0x80, 0x64, 0x04, 0x00,
        0x00, 0x2a, 0x08, 0x81, 0xee, 0x04, 0x28, 0x42, 0x17, 0x5a, 0x02, 0x15,
        0x59, 0x1c, 0xe4, 0x25, 0x24, 0x1c, 0xbe, 0xa4, 0x39, 0x24, 0xc0, 0x00,
        0x20};
    const auto submit = [](Decoder& decoder, const Data& bytes) {
        const auto info = ooa::inspect_ac4_frame(bytes);
        CHECK(info.status == ooa::Ac4Status::frame_ready);
        return decoder.decode_ajoc_objects({info, bytes, 0, false}, true, true, true);
    };
    const auto info = ooa::inspect_ac4_frame(first);
    Decoder core;
    const auto down = core.decode_ajoc_adaptive_core({info, first, 0, false}, false, true);
    const std::vector<ooa::OamdSlot> input{
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::lfe}, ooa::OamdBedSlot{0, ooa::OamdSpeaker::left},
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::right}};
    CHECK(down.error.empty() && down.slots == input);
    CHECK(down.updates.size() == 3 && down.updates[1].sample_offset == 7);

    // Table 65. The downmix changes from L/R to Lb/Rb in AU 1,
    // retaining its basic-info count. Full keeps its own assignments.
    const std::vector<ooa::OamdSlot> expected{
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::lfe},
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::left_surround},
        ooa::OamdBedSlot{0, ooa::OamdSpeaker::right_surround}, ooa::OamdDynamicSlot{0}};
    Decoder full;
    const auto a = submit(full, first);
    const auto b = submit(full, hold);
    const auto c = submit(full, reuse);
    for (const auto* result : {&a, &b, &c})
        CHECK(result->error.empty() && result->slots == expected);
    CHECK(a.updates.size() == 4 && b.updates.empty() && c.updates.size() == 4);
    CHECK(a.updates[1].gain == 0 && c.updates[1].gain == 0 && c.updates[2].gain == 1);
    CHECK(a.updates[3].x == 60./62 && c.updates[3].x == a.updates[3].x);
    CHECK(a.updates[3].sample_offset == 53 && c.updates[3].sample_offset == 117);
    const auto tail = full.finish();
    CHECK(a.pcm.empty() && b.pcm.size() == 8192 && c.pcm.size() == 8192 && tail.size() == 8192);
    // QMF with L[1]=8, R[2]=-4 halved per AU. UMX row 2 is
    // (L-R)*1025/1024 even when row 0 is muted in the metadata.
    CHECK(std::abs(b.pcm[6003] + .000412436985) < 3e-9);
    CHECK(std::abs(c.pcm[6003] + .000206218299) < 3e-9);
    CHECK(std::abs(tail[6003] + .000051468947) < 3e-9);

    // Common metadata on an AU without new per-object updates still
    // belongs to that AU. The QMF output is one AU behind it.
    auto distributed = hold;
    distributed[13] |= 2;
    Decoder named;
    named.set_allow_distributed_beds(true);
    const auto initial = submit(named, first);
    const auto changed = submit(named, distributed);
    const auto resumed = submit(named, reuse);
    CHECK(initial.error.empty() && !initial.distribute_bed_channels);
    CHECK(changed.error.empty() && changed.distribute_bed_channels && changed.updates.empty());
    CHECK(resumed.error.empty() && !resumed.distribute_bed_channels && resumed.updates.size() == 4);
    CHECK(changed.slots == expected && resumed.updates[3].x == a.updates[3].x);
    CHECK(changed.pcm == b.pcm && resumed.pcm == c.pcm && named.finish() == tail);

    // §5.1.3. Switch only the Full mask in transmission 1 of a
    // four-part frame. The width and every audio payload byte agree.
    const Data start{
        0xac, 0x40, 0x00, 0x14, 0x80, 0x06, 0xf3, 0x16, 0x00, 0x00, 0x94, 0xc2,
        0x20, 0x07, 0x08, 0x40, 0x41, 0x50, 0x03, 0x00, 0x00, 0x64, 0x04, 0x00};
    const Data next{
        0xac, 0x40, 0x00, 0x12, 0x80, 0x16, 0xd3, 0x16, 0x00, 0x00, 0x14, 0xc2,
        0x20, 0x07, 0x08, 0x40, 0x80, 0x50, 0x00, 0x00, 0x20, 0x00};
    auto same = next;
    same[16] = 0x40; // Preserve the Ls/Rs bit from the first transmission.
    Decoder control;
    control.set_allow_hfr(true);
    CHECK(submit(control, start).error.empty());
    CHECK(submit(control, same).error.empty() && control.assembling());
    Decoder fragments;
    fragments.set_allow_hfr(true);
    const auto partial = submit(fragments, start);
    CHECK(partial.error.empty() && fragments.assembling() && partial.slots.empty());
    const auto mismatch = submit(fragments, next);
    CHECK(!mismatch.error.empty() && !mismatch.error.starts_with("unsupported "));
    CHECK(mismatch.slots.empty() && mismatch.pcm.empty());

    // Even with identical row assignments, a single audio unit cannot
    // select two distribution policies in different transmissions.
    auto changed_flag = same;
    changed_flag[14] |= 0x80;
    Decoder hfr;
    hfr.set_allow_hfr(true);
    hfr.set_allow_distributed_beds(true);
    CHECK(submit(hfr, start).error.empty());
    const auto conflict = submit(hfr, changed_flag);
    CHECK(conflict.oamd_error && !conflict.error.empty() && !conflict.error.starts_with("unsupported "));
    CHECK(conflict.slots.empty() && conflict.pcm.empty());
}

void adaptive_core_slots() {
    // fixtures/ac4_adaptive.assigned_packet(2, false, seq, assignment, 2).
    // Tables 65, 64 and 66 signal L/R in three ways. The first two include
    // both inapplicable LFE flags. AU 0 sends two updates, AU 1 none,
    // AU 2 reuses the last basic information from AU 0 on each signal.
    const Data first{
        0xac, 0x40, 0x00, 0x3a, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x52, 0x08,
        0xa0, 0x5c, 0x29, 0x50, 0x03, 0x05, 0x00, 0x64, 0x04, 0x00, 0x00, 0x48,
        0x10, 0xa1, 0x08, 0x5d, 0x70, 0x08, 0x55, 0x6c, 0x74, 0xa0, 0x10, 0x80,
        0x50, 0x04, 0x43, 0x06, 0x0e, 0x80, 0x0f, 0xdf, 0x7f, 0xff, 0xfe, 0xb3,
        0x11, 0xfe, 0xa4, 0x19, 0xfa, 0x29, 0xe7, 0xd8, 0xa7, 0x9f, 0x22, 0x9e,
        0x00, 0x20};
    const Data hold{
        0xac, 0x40, 0x00, 0x22, 0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x52, 0x08,
        0xe0, 0x01, 0x78, 0x50, 0xa0, 0x06, 0x03, 0xc0, 0x64, 0x04, 0x00, 0x00,
        0x16, 0x30, 0x81, 0x0b, 0xad, 0x81, 0x0a, 0xad, 0x0e, 0x00, 0x1c, 0xa8,
        0x00, 0x20};
    const Data reuse{
        0xac, 0x40, 0x00, 0x27, 0x80, 0x27, 0x53, 0x10, 0x00, 0x00, 0x52, 0x08,
        0x40, 0x70, 0xa1, 0x40, 0x0c, 0x0a, 0x80, 0x64, 0x04, 0x00, 0x00, 0x22,
        0x10, 0xa1, 0x08, 0x5d, 0x68, 0x08, 0x55, 0x64, 0x73, 0x90, 0x94, 0x83,
        0x97, 0xd4, 0x87, 0x33, 0x30, 0x00, 0x20};
    using Decoder = ooa::ac4::AsfDecoder;
    const auto submit = [](Decoder& decoder, const Data& bytes) {
        const auto info = ooa::inspect_ac4_frame(bytes);
        CHECK(info.status == ooa::Ac4Status::frame_ready);
        return decoder.decode_ajoc_adaptive_core({info, bytes, 0, false}, false, true);
    };
    Decoder decoder;
    const auto a = submit(decoder, first);
    const auto b = submit(decoder, hold);
    const auto c = submit(decoder, reuse);
    const std::vector<ooa::OamdSlot> lr{ooa::OamdBedSlot{0, ooa::OamdSpeaker::left},
                                        ooa::OamdBedSlot{0, ooa::OamdSpeaker::right}};
    for (const auto* result : {&a, &b, &c}) {
        CHECK(result->error.empty() && result->slots == lr);
    }
    CHECK(a.updates.size() == 4 && b.updates.empty() && c.updates.size() == 2);
    const auto tail = decoder.finish();
    CHECK(a.pcm.empty() && b.pcm.size() == 4096 && c.pcm.size() == 4096 && tail.size() == 4096);
    // Tables 101–102. L sends values 20 and 17, R inherits from L at
    // each timestamp. The raw signals retain their original amplitudes.
    constexpr double expected[][2]{{-.001548209577, -.001136175008},  // QMF, sample 1500 of each AU
                                   {-.000774104672, -.000568087562},
                                   {-.000292653684, -.000241234957}};
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(a.updates[i].signal_index == i && a.updates[i].sample_offset == 9);
        CHECK(std::abs(a.updates[i].gain - std::pow(10., -6./20)) < 1e-14);
        CHECK(a.updates[i+2].signal_index == i && a.updates[i+2].sample_offset == 73);
        CHECK(std::abs(a.updates[i+2].gain - std::pow(10., -3./20)) < 1e-14);
        CHECK(c.updates[i].signal_index == i && c.updates[i].sample_offset == 71);
        CHECK(c.updates[i].gain == a.updates[i+2].gain);
        CHECK(std::abs(b.pcm[3000+i] - expected[0][i]) < 3e-9);
        CHECK(std::abs(c.pcm[3000+i] - expected[1][i]) < 3e-9);
        CHECK(std::abs(tail[3000+i] - expected[2][i]) < 3e-9);
    }

    // §6.3.9.2.4. Legacy readers require an explicit opt-in before
    // handing a distributed bed to a named speaker configuration.
    auto distributed = first;
    distributed[13] |= 2;
    Decoder other;
    const auto rejected = submit(other, distributed);
    CHECK(rejected.oamd_error && rejected.error.starts_with("unsupported ") && rejected.slots.empty());
    Decoder named;
    named.set_allow_distributed_beds(true);
    const auto marked = submit(named, distributed);
    CHECK(marked.error.empty() && marked.distribute_bed_channels && marked.slots == lr);
    CHECK(marked.updates.size() == 4 && marked.updates[0].gain == a.updates[0].gain);
    const auto unmarked = submit(named, hold);
    CHECK(unmarked.error.empty() && !unmarked.distribute_bed_channels && unmarked.pcm == b.pcm);
}
#endif

// Part 2 §§6.2.1.11, 6.2.8.4–5. ac4_direct_lfe.lane_frame, one
// LFE plus a silent object, followed by a second substream with X[1]=8.
// The dependent frame reuses the first frame's gain and coordinates.
void direct_lfe() {
    constexpr std::uint8_t first[]{
        0xac, 0x40, 0x00, 0x2f, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x41, 0xa3,
        0x98, 0x63, 0x80, 0x00, 0x18, 0x09, 0x01, 0x40, 0x20, 0x60, 0x04, 0x00,
        0xc8, 0x80, 0x02, 0x84, 0x07, 0xc1, 0x97, 0xc4, 0x06, 0x00, 0x0c, 0x22,
        0x07, 0xbc, 0x08, 0x0c, 0x80, 0x00, 0x20, 0x00, 0x08, 0x20, 0x88, 0x1c,
        0xe0, 0x00, 0x20};
    constexpr std::uint8_t follow[]{
        0xac, 0x40, 0x00, 0x28, 0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x41, 0x23,
        0x88, 0x61, 0x80, 0x00, 0x18, 0x04, 0x01, 0x00, 0x20, 0x60, 0x04, 0x00,
        0xc8, 0x80, 0x26, 0x60, 0x00, 0x08, 0x0c, 0x82, 0x03, 0x20, 0x00, 0x20,
        0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0x00, 0x20};
    const auto start = ooa::inspect_ac4_frame(first);
    const auto next = ooa::inspect_ac4_frame(follow);
    CHECK(start.status == ooa::Ac4Status::frame_ready && next.status == ooa::Ac4Status::frame_ready);
    const auto& sub = start.substreams[1];
    const auto metadata = std::span(first).subspan(sub.byte_offset, sub.byte_count);
    OamdState state;
    for (std::size_t end = 0; end < metadata.size(); ++end)
        reject(state, metadata.first(end), 3, true, 2048, false, 0u);

    const auto run = [&](bool qmf) {
        ooa::ac4::AsfDecoder decoder;
        decoder.set_allow_direct_lfe(true);
        const auto a = decoder.decode_objects({start, first, 0, false}, true, qmf);
        const auto b = decoder.decode_objects({next, follow, 0, false}, true, qmf);
        CHECK(a.error.empty() && b.error.empty());
        CHECK(decoder.channel_mode() == ooa::ac4::AsfDecoder::object_lfe_first && decoder.channels() == 3);
        for (const auto* block : {&a, &b}) {
            const auto& u = block->updates;
            CHECK(u.size() == 3);
            for (unsigned i = 0; i < 3; ++i) CHECK(u[i].signal_index == i && u[i].active);
            CHECK(std::abs(u[0].gain - std::pow(10.0, -6.0 / 20)) < 1e-14);
            CHECK(u[0].priority == 1 && u[0].x == 0 && u[0].y == 0 && u[0].z == 0);
            CHECK(u[1].gain == 1 && u[1].x == 0 && u[1].y == 0.5);
            CHECK(u[2].gain == 1 && u[2].x == 0.5 && u[2].y == 4.0 / 62);
        }
        const auto& pcm = qmf ? b.pcm : a.pcm;
        CHECK(pcm.size() == 3 * 2048);
        CHECK(pcm[3 * 1024] != 0 && pcm[3 * 1024 + 2] != 0);
        for (std::size_t n = 1; n < pcm.size(); n += 3) CHECK(pcm[n] == 0);
    };
    run(false);
#ifdef OOA_HAVE_AC4_AJOC
    run(true);
#endif
}
} // namespace

int main() try {
    direct_lfe();
    direct_assignments();
    motion();
    precision();
    neutral_object_metadata();
    precision_boundaries();
    warp_history();
    trim_history();
    zone_controls();
    width_controls();
    anchor_controls();
    ajoc_controls();
    ajoc_static_prefix();
#ifdef OOA_HAVE_AC4_AJOC
    adaptive_core_slots();
    full_assignment();
#endif
    levels_and_clock();
    boundaries();
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
