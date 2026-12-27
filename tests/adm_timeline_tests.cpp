// SPDX-License-Identifier: Apache-2.0
#include "timeline.hpp"
#include "ooa/renderer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <set>

using namespace ooa;
using namespace ooa::adm_detail;
namespace {
constexpr XmlLimits xml_limits{12u << 20, 64, 110000, 64, 200000, 128, 24u << 20};
constexpr TimelineLimits limits{20000, 64, 40000, 8u << 20};
using Kind = BindingErrorKind;
const std::string ac = "AC_00031001", pack = "AP_00031001", uid = "ATU_00000001";
const std::vector<ChnaEntry> mono{{1, uid, ac + "_00", pack, 0}};

void check(bool ok, const std::string& name) {
    if (!ok)
        throw std::runtime_error(name);
}
template <class Fn> BindingError rejects(Kind kind, Fn f) {
    try {
        f();
    } catch (const BindingError& e) {
        check(e.kind == kind, "unexpected diagnostic " + std::string(e.what()));
        return e;
    }
    throw std::runtime_error("expected a binding or timeline diagnostic");
}
std::string ref(std::string name, const std::string& id) {
    return "<" + name + ">" + id + "</" + name + ">";
}
std::string timecode(int n, int d) {
    auto num = std::to_string(n), den = std::to_string(d);
    return "00:00:00." + std::string(den.size() - num.size(), '0') + num + "S" + den;
}
std::string attr(std::string name, const std::string& value) { return " " + name + "='" + value + "'"; }
std::string times(int start, int duration, int base = 48000) {
    return attr("rtime", timecode(start, base)) + attr("duration", timecode(duration, base));
}
std::string object(const std::string& id, const std::string& body, const std::string& attrs = {}) {
    return "<audioObject audioObjectID='" + id + "' audioObjectName='Object'" + attrs + ">" + body +
           "</audioObject>";
}
std::string track_refs(std::string p = pack, std::string u = uid) {
    return ref("audioPackFormatIDRef", p) + ref("audioTrackUIDRef", u);
}
std::string channel(std::string id, std::string contents) {
    return "<audioChannelFormat audioChannelFormatID='" + id + "' audioChannelFormatName='Channel'>" +
           contents + "</audioChannelFormat>";
}
std::string defs(std::string ch, std::string p, std::string body) {
    return channel(ch, body) + "<audioPackFormat audioPackFormatID='" + p +
           "' audioPackFormatName='Pack'>" + ref("audioChannelFormatIDRef", ch) + "</audioPackFormat>";
}
std::string position(int az = 0) {
    return "<position coordinate='azimuth'>" + std::to_string(az) +
           "</position><position coordinate='elevation'>0</position>";
}
std::string block(std::string body, std::string attrs = {}, int az = 0) {
    return "<audioBlockFormat" + attrs + ">" + position(az) + body + "</audioBlockFormat>";
}
std::string gain(int value) { return ref("gain", std::to_string(value)); }
BoundPresentation bind_source(std::string body, const std::vector<ChnaEntry>& tracks = mono,
                              PcmFormat fmt = {48000, 2, 24, 8}, std::string version = "ITU-R_BS.2076-3") {
    auto xml = body.empty()
                   ? std::string{}
                   : "<audioFormatExtended version='" + version + "'>" + body + "</audioFormatExtended>";
    auto doc = std::make_shared<ParsedDocument>(parse_document(std::move(xml), tracks, xml_limits));
    return compile_presentation(std::move(doc), fmt, {}, {1000000});
}
BoundPresentation source(std::string blocks, std::string obj_args = {}, std::string controls = {},
                         std::uint32_t rate = 48000) {
    return bind_source(defs(ac, pack, blocks) + object("AO_1001", track_refs() + controls, obj_args), mono,
                       {rate, 1, 24, 8});
}
std::shared_ptr<const SceneFrame> frame(const PlannedFrame& plan, std::int64_t at, std::uint32_t rate) {
    SceneFrameData data;
    data.info = {7, rate, at, plan.sample_count, {}};
    std::set<SignalId> signals;
    for (const auto& e : plan.elements) {
        auto signal = std::holds_alternative<MonoObject>(e.content)
                          ? std::get<MonoObject>(e.content).signal
                          : std::get<AdmDirectSpeaker>(e.content).signal;
        if (signals.insert(signal).second)
            data.planes.push_back(
                {signal, std::vector<float>(plan.sample_count, static_cast<float>(signal))});
    }
    data.elements = plan.elements;
    auto out = SceneFrame::create(data);
    check(bool(out), "invalid planned SceneFrame " + std::to_string(int(out.error)));
    return out.frame;
}
std::vector<std::vector<float>> render(const CompiledTimeline& scene, std::int64_t start,
                                       std::initializer_list<int> pieces) {
    auto rate = scene.presentation().source.sample_rate;
    auto renderer = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), rate, 7);
    check(bool(renderer.renderer), "renderer setup");
    std::vector<std::vector<float>> output(6);
    for (int n : pieces) {
        while (n) {
            auto plan = scene.plan_frame(start, n);
            check(plan.sample_count > 0 && plan.sample_count <= static_cast<unsigned>(n),
                  "nonempty planned interval");
            auto audio = renderer.renderer->process(*frame(plan, start, rate));
            check(audio.error == RenderError::none && audio.audio.has_value(),
                  "renderer rejected elements");
            for (std::size_t i = 0; i < output.size(); ++i) {
                const auto& p = audio.audio->planes[i];
                output[i].insert(output[i].end(), p.begin(), p.end());
            }
            n -= plan.sample_count;
            start += plan.sample_count;
        }
    }
    return output;
}
void expect(const std::vector<float>& actual, std::vector<float> wanted) {
    check(actual.size() == wanted.size(), "PCM length");
    for (std::size_t i = 0; i < wanted.size(); ++i)
        check(std::abs(actual[i] - wanted[i]) < 2e-5f, "PCM[" + std::to_string(i) +
                                                           "]=" + std::to_string(actual[i]) +
                                                           ", expected " + std::to_string(wanted[i]));
}
void fractional() {
    for (int rate : {44100, 48000}) {
        const int base = 4 * rate;
        auto blocks = block(gain(0), times(0, 0, base)) + block(gain(6), times(0, 1, base)) +
                      block(gain(2), times(1, 2, base)) +
                      block(gain(10) + "<jumpPosition interpolationLength='6S" + std::to_string(base) +
                                "'>1</jumpPosition>",
                            times(3, 12, base)) +
                      block(gain(5), times(16, 8, base));
        auto out = compile_timeline(
            source(blocks, attr("start", timecode(1, base)) + attr("duration", timecode(24, base)), {},
                   rate),
            limits);
        const auto full = render(out, 0, {8});
        expect(full[2], {0, 2, 22.f / 3, 10, 0, 5, 5, 0});
        for (int i : {0, 1, 3, 4, 5})
            expect(full[i], std::vector<float>(8, 0));
        check(render(out, 0, {1, 2, 4, 1}) == full, "arbitrary read segmentation");
        expect(render(out, 2, {6})[2], {22.f / 3, 10, 0, 5, 5, 0});
        auto p = out.plan_frame(2, 8);
        const auto& ramp = std::get<AdmPolarRamp>(std::get<MonoObject>(p.elements.at(0).content).initial);
        check(ramp.begin_sample == 1 && ramp.end_sample == 3 && ramp.end_fraction.numerator == 1 &&
                  ramp.end_fraction.denominator == 2 && ramp.first.gain == 2 && ramp.last.gain == 10,
              "seek original endpoints");
        check(out.plan_frame(8, 1).sample_count == 0 && out.plan_frame(8, 1).elements.empty(), "exact EOF");
        for (auto [at, n] : std::array<std::pair<int, int>, 3>{{{-1, 1}, {9, 1}, {2, 0}}}) {
            try {
                out.plan_frame(at, n);
            } catch (const std::invalid_argument&) {
                continue;
            }
            throw std::runtime_error("invalid read interval accepted");
        }
    }
}

void motion_and_gain() {
    auto motion =
        block(gain(2), times(0, 0), 30) +
        block(gain(6) + "<jumpPosition interpolationLength='10S48000'>0</jumpPosition>", times(0, 4), -30) +
        block(gain(3) + "<jumpPosition>1</jumpPosition>", times(4, 2), 30);
    auto scene = compile_timeline(source(motion, {}, "<gain>0.5</gain>"), limits);
    auto pcm = render(scene, 0, {8});
    expect(pcm[0], {1, .75f, .5f, .25f, 1.5f, 1.5f, 0, 0});
    expect(pcm[1], {0, .75f, 1.5f, 2.25f, 0, 0, 0, 0});
    expect(pcm[2], std::vector<float>(8, 0));
    auto silent = compile_timeline(source(motion, {}, "<gain>2</gain><mute>1</mute>"), limits);
    for (const auto& p : render(silent, 0, {8}))
        expect(p, std::vector<float>(8, 0));
    auto gap = compile_timeline(
        source(block(gain(0), times(0, 2, 192000)) + block(gain(4), times(3, 7, 192000))), limits);
    expect(render(gap, 0, {4})[2], {0, 4, 4, 0});
}
void validation() {
    auto invalid = [&](std::string b, std::string attrs = {}) {
        return rejects(Kind::invalid, [&] { compile_timeline(source(b, attrs), limits); });
    };
    invalid(block({}, times(0, 3, 192000)) + block({}, times(2, 4, 192000)));
    invalid(block({}, attr("rtime", timecode(0, 48000))));
    invalid(block({}) + block({}, times(0, 1)));
    invalid(block("<jumpPosition interpolationLength='3S48000'>1</jumpPosition>", times(0, 2)));
    invalid(block({}, times(0, 3, 192000)), attr("duration", timecode(2, 192000)));
    invalid(block("<jumpPosition interpolationLength='3S48000'>1</jumpPosition>"),
            attr("duration", timecode(2, 48000)));
    invalid(block({}, times(9, 3)), attr("duration", timecode(11, 48000)));
    auto e = rejects(Kind::unsupported, [&] {
        compile_timeline(
            source(block("<headLocked>1</headLocked>", attr("audioBlockFormatID", "AB_00031001_00000001"))), limits);
    });
    check(e.where.line == 1 &&
              e.path.find("AO_1001/AP_00031001/AC_00031001/AB_00031001_00000001[0]") != e.path.npos &&
              e.path.ends_with("/headLocked"),
          "source provenance");
    for (const auto* body : {"<headLocked>1</headLocked>", "<future/>"})
        rejects(Kind::unsupported, [&] { compile_timeline(source(block(body)), limits); });
    auto neutral =
        block("<cartesian>0</cartesian><width>0</width><height>0</height><depth>0</depth>"
              "<diffuse>0</diffuse><screenRef>0</screenRef><position coordinate='distance'>1</position>"
              "<importance>10</importance><channelLock maxDistance='0.5'>0</channelLock>"
              "<objectDivergence azimuthRange='45'>0</objectDivergence><headLocked>0</headLocked>"
              "<headphoneVirtualise bypass='0' DRR='130'/><f:gain xmlns:f='urn:ignored'>9</f:gain>");
    auto scene = compile_timeline(bind_source(defs(ac, pack, neutral) + object("AO_1001", track_refs()) +
                                              channel("AC_00031002", block("<headLocked>1</headLocked>"))),
                                  limits);
    expect(render(scene, 0, {1})[2], {1});
    auto damaged = source(block({}));
    auto mutable_doc = std::make_shared<ParsedDocument>(*damaged.document);
    mutable_doc->elements.at(ac).blocks[0].id = "AB_00031002_00000001";
    damaged.document = mutable_doc;
    rejects(Kind::invalid, [&] { compile_timeline(std::move(damaged), limits); });
}

void containment() {
    auto leaf = [](std::string blocks, std::string child_attrs, std::string parent_attrs) {
        return bind_source(defs(ac, pack, blocks) +
                               object("AO_1001", ref("audioObjectIDRef", "AO_1002"), parent_attrs) +
                               object("AO_1002", track_refs(), child_attrs),
                           mono, {48000, 1, 24, 12});
    };
    auto open = attr("start", timecode(5, 48000));
    auto late = compile_timeline(leaf(block(gain(3)), open, {}), limits);
    expect(render(late, 0, {12})[2], {0, 0, 0, 0, 0, 3, 3, 3, 3, 3, 3, 3});
    auto parent = attr("start", timecode(2, 48000)) + attr("duration", timecode(7, 48000));
    auto child = attr("start", timecode(3, 48000));
    auto in =
        compile_timeline(leaf(block({}), child + attr("duration", timecode(5, 48000)), parent), limits);
    expect(render(in, 0, {12})[2], {0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0});
    auto beyond = leaf(block({}, times(0, 7)), child, parent);
    check(bool(beyond.implicit_containment), "binder defers unresolved implicit containment");
    rejects(Kind::invalid, [&] { compile_timeline(std::move(beyond), limits); });
    rejects(Kind::unsupported,
            [&] { compile_timeline(leaf(block({}, times(0, 4)), child, parent), limits); });
}
void shared_channel() {
    auto rows = mono;
    rows.push_back({2, "ATU_00000002", ac + "_00", pack, 1});
    auto scene =
        compile_timeline(bind_source(defs(ac, pack, block(gain(2), times(0, 3))) +
                                         object("AO_1001", track_refs() + "<gain>0.5</gain>") +
                                         object("AO_1002", track_refs(pack, "ATU_00000002") + gain(3),
                                                attr("start", timecode(2, 48000))),
                                     rows),
                         limits);
    auto p = scene.plan_frame(2, 1);
    check(scene.presentation().channels.size() == 1 && p.elements.size() == 2 &&
              p.elements[0].id != p.elements[1].id,
          "per-item source identity on shared channel");
    auto held = frame(p, 2, 48000);
    expect(render(scene, 0, {8})[2], {1, 1, 13, 12, 12, 0, 0, 0});
    check(held->data().planes.size() == 2 && held->data().planes[0].samples[0] == 1 &&
              held->data().planes[1].samples[0] == 2,
          "unmodified source samples");
}
void direct() {
    const std::string ds = "AC_00011001", ap = "AP_00011001";
    auto b =
        block("<speakerLabel>private:unmapped</speakerLabel><speakerLabel>M+030</speakerLabel>"
              "<speakerLabel>private:unmapped</speakerLabel><position coordinate='distance'>0</position>"
              "<jumpPosition interpolationLength='12S48000'>0</jumpPosition>" +
                  gain(2),
              times(0, 2)) +
        block("<speakerLabel>M-030</speakerLabel><position coordinate='azimuth' bound='min'>-45</position>"
              "<position coordinate='azimuth' bound='max'>-15</position><jumpPosition>1</jumpPosition>",
              times(2, 4), -30);
    auto s = compile_timeline(
        bind_source(defs(ds, ap, "<frequency typeDefinition='highPass'>160</frequency>" + b) +
                        object("AO_1001", track_refs(ap, uid) + "<gain>0.5</gain>"),
                    {{1, uid, ds + "_00", ap, 0}}),
        limits);
    auto p = s.plan_frame(0, 8);
    const auto& speaker = std::get<AdmDirectSpeaker>(p.elements.at(0).content);
    check(p.sample_count == 2 && !speaker.common_pack_id && speaker.position.distance == 0 &&
              speaker.high_pass == 160 &&
              speaker.speaker_labels ==
                  std::vector<std::string>{"private:unmapped", "M+030", "private:unmapped"},
          "direct speaker authored properties");
    auto other = s.plan_frame(2, 8);
    auto second = std::get<AdmDirectSpeaker>(other.elements.at(0).content);
    check(second.azimuth_min == -45 && second.azimuth_max == -15 && !second.low_pass,
          "second speaker bounds");
    auto pcm = render(s, 0, {8});
    expect(pcm[0], {1, 1, 0, 0, 0, 0, 0, 0});
    expect(pcm[1], {0, 0, .5f, .5f, .5f, .5f, 0, 0});
    std::vector<ChnaEntry> common;
    for (int i = 1; i <= 6; ++i)
        common.push_back({unsigned(i), "ATU_0000000" + std::to_string(i),
                          "AC_0001000" + std::to_string(i) + "_00", "AP_00010003", unsigned(i - 1)});
    auto std_scene = compile_timeline(bind_source({}, common, {48000, 6, 24, 1}), limits);
    auto cp = std_scene.plan_frame(0, 1);
    auto lfe = std::get<AdmDirectSpeaker>(cp.elements.at(3).content);
    check(lfe.common_pack_id == "AP_00010003" && lfe.low_pass == 120 && !lfe.speaker_labels.empty(),
          "common LFE properties");
    auto mixed = render(std_scene, 0, {1});
    for (std::size_t i = 0; i < 6; ++i)
        expect(mixed[i], {float(i + 1)});
}
std::string xyz(std::string x, std::string y, std::string z = {}, bool flag = true) {
    auto out = std::string(flag ? "<cartesian>1</cartesian>" : "") + "<position coordinate='X'>" + x +
               "</position><position coordinate='Y'>" + y + "</position>";
    return z.empty() ? out : out + "<position coordinate='Z'>" + z + "</position>";
}
std::string cblock(std::string position, std::string body = {}, std::string attrs = {}) {
    return "<audioBlockFormat" + attrs + ">" + position + body + "</audioBlockFormat>";
}
void position_offsets() {
    // The object and its parent shift both ends of a fractional ramp. The
    // predecessor lasts zero samples. A seek must use the same original phase.
    const auto motion = block({}, times(0, 0), 10) + block({}, times(0, 7, 96000), -50);
    const auto graph =
        defs(ac, pack, motion) +
        object("AO_1001", ref("audioObjectIDRef", "AO_1002") +
                              "<positionOffset coordinate='azimuth'>25</positionOffset>") +
        object("AO_1002", track_refs() + "<positionOffset coordinate='azimuth'>-5</positionOffset>");
    const auto shifted = compile_timeline(bind_source(graph), limits);
    const auto pcm = render(shifted, 0, {4});
    expect(pcm[0], {1, 5.f / 7, 3.f / 7, 1.f / 7});
    expect(pcm[1], {0, 2.f / 7, 4.f / 7, 6.f / 7});
    check(pcm == render(shifted, 0, {1, 2, 1}), "shifted fractional ramp segmentation");
    expect(render(shifted, 2, {2})[1], {4.f / 7, 6.f / 7});

    const auto wrapped = compile_timeline(source(block({}, {}, 170), {},
        "<positionOffset coordinate='azimuth'>80</positionOffset>"), limits);
    expect(render(wrapped, 0, {1})[5], {1});
    const auto clamped = compile_timeline(source(block({}), {},
        "<positionOffset coordinate='distance'>-1.5</positionOffset>"), limits);
    const auto origin = compile_timeline(source(block("<position coordinate='distance'>0</position>")), limits);
    check(render(clamped, 0, {1}) == render(origin, 0, {1}), "negative shifted distance floors at the origin");

    const auto cart = compile_timeline(source(cblock(xyz("0.5", "0", "-0.25")), {},
        "<positionOffset coordinate='X'>0.5</positionOffset><positionOffset coordinate='Y'>1</positionOffset>"
        "<positionOffset coordinate='Z'>0.25</positionOffset>"), limits);
    expect(render(cart, 0, {1})[1], {1});

    const auto polar_offset = "<positionOffset coordinate='azimuth'>20</positionOffset>";
    rejects(Kind::unsupported, [&] {
        compile_timeline(source(block({}, times(0, 1)) + cblock(xyz("0", "1"), {}, times(2, 1)), {}, polar_offset),
                         limits);
    });
    rejects(Kind::unsupported, [&] {
        compile_timeline(source(block({}), {}, "<positionOffset coordinate='X'>1</positionOffset>"), limits);
    });
    rejects(Kind::unsupported, [&] {
        compile_timeline(source(block({}), {}, "<positionOffset coordinate='elevation'>91</positionOffset>"), limits);
    });
    rejects(Kind::unsupported, [&] {
        compile_timeline(bind_source(object("AO_1001", track_refs("AP_00010001") + polar_offset),
                                     {{1, uid, "AC_00010003_00", "AP_00010001", 0}}), limits);
    });
}
void coordinate_jumps() {
    const auto polar = block(gain(2), times(0, 5, 96000), 30);
    const auto right = xyz("1", "1", "0");
    const auto positive =
        cblock(right, "<jumpPosition interpolationLength='1S96000'>1</jumpPosition>", times(5, 3, 96000));
    auto e = rejects(Kind::unsupported, [&] { compile_timeline(source(polar + positive), limits); });
    check(e.path.ends_with("[1]/cartesian"), "mixed fractional ramp diagnostic " + e.path);

    for (const auto* jump : {"<jumpPosition>1</jumpPosition>",
                             "<jumpPosition interpolationLength='0S48000'>1</jumpPosition>"}) {
        auto scene = compile_timeline(
            source(polar + cblock(right, gain(3) + jump, times(5, 3, 96000)) +
                   block(gain(4) + jump, times(4, 2), 30)),
            limits);
        const auto full = render(scene, 0, {8});
        expect(full[0], {2, 2, 2, 0, 4, 4, 0, 0});
        expect(full[1], {0, 0, 0, 3, 0, 0, 0, 0});
        check(render(scene, 0, {1, 3, 4}) == full, "coordinate jump segmentation");
        const auto sought = render(scene, 3, {3});
        expect(sought[0], {0, 4, 4});
        expect(sought[1], {3, 0, 0});

        const auto plan = scene.plan_frame(3, 8);
        const auto& ramp =
            std::get<AdmCartesianRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial);
        check(plan.sample_count == 1 && ramp.begin_sample == 3 && ramp.end_sample == 3 &&
                  ramp.begin_fraction.numerator == 1 && ramp.begin_fraction.denominator == 2 &&
                  ramp.end_fraction.numerator == 1 && ramp.end_fraction.denominator == 2 &&
                  ramp.first.x == 1 && ramp.first.y == 1 && ramp.first.z == 0 && ramp.first.gain == 3 &&
                  ramp.last.x == 1 && ramp.last.y == 1 && ramp.last.z == 0 && ramp.last.gain == 3,
              "fractional coordinate jump uses the new state at both endpoints");
    }
}
void cartesian() {
    // The cube corners convert to the 5.1 speaker directions, so this is the
    // Cartesian form of motion_and_gain ending on the left surround.
    auto motion = cblock(xyz("-1", "1", "0"), gain(2), times(0, 0)) +
                  cblock(xyz("1", "1", "0"), gain(6), times(0, 4)) +
                  cblock(xyz("-1", "-1", "0"), gain(3) + "<jumpPosition>1</jumpPosition>", times(4, 2));
    auto scene = compile_timeline(source(motion, {}, "<gain>0.5</gain>"), limits);
    auto pcm = render(scene, 0, {8});
    expect(pcm[0], {1, .75f, .5f, .25f, 0, 0, 0, 0});
    expect(pcm[1], {0, .75f, 1.5f, 2.25f, 0, 0, 0, 0});
    expect(pcm[4], {0, 0, 0, 0, 1.5f, 1.5f, 0, 0});
    for (int i : {2, 3, 5})
        expect(pcm[i], std::vector<float>(8, 0));
    check(render(scene, 0, {3, 5}) == pcm, "Cartesian ramp segmentation");
    auto p = scene.plan_frame(1, 8);
    const auto& ramp = std::get<AdmCartesianRamp>(std::get<MonoObject>(p.elements.at(0).content).initial);
    check(ramp.begin_sample == 0 && ramp.end_sample == 4 && ramp.first.x == -1 && ramp.first.y == 1 &&
              ramp.first.z == 0 && ramp.last.x == 1 && ramp.last.y == 1 && ramp.first.gain == 1 &&
              ramp.last.gain == 3,
          "Cartesian coordinates as authored");
    auto unflagged = compile_timeline(source(cblock(xyz("1", "1", {}, false))), limits);
    expect(render(unflagged, 0, {1})[1], {1});

    // A ramp keeps one coordinate system; blocks apart need none.
    auto e = rejects(Kind::unsupported, [&] {
        compile_timeline(source(block({}, times(0, 2), 30) + cblock(xyz("1", "1", "0"), {}, times(2, 2))),
                         limits);
    });
    check(e.path.ends_with("[1]/cartesian"), "mixed ramp diagnostic " + e.path);
    auto apart = compile_timeline(
        source(block({}, times(0, 2), 30) + cblock(xyz("1", "1", "0"), {}, times(3, 2))), limits);
    auto split = render(apart, 0, {5});
    expect(split[0], {1, 1, 0, 0, 0});
    expect(split[1], {0, 0, 0, 1, 1});

    // Labels route first; an unmatched label falls back to the converted position.
    const std::string ds = "AC_00011001", ap = "AP_00011001";
    auto speakers = [&](std::string blocks) {
        return compile_timeline(bind_source(defs(ds, ap, blocks) + object("AO_1001", track_refs(ap, uid)),
                                            {{1, uid, ds + "_00", ap, 0}}),
                                limits);
    };
    auto bed = speakers(cblock(xyz("1", "1", "0"), "<speakerLabel>M+030</speakerLabel>", times(0, 2)) +
                        cblock(xyz("1", "1", "0"), "<speakerLabel>private:unmapped</speakerLabel>", times(2, 2)));
    auto first = std::get<AdmDirectSpeaker>(bed.plan_frame(0, 4).elements.at(0).content);
    check(first.cartesian && first.cartesian->x == 1 && first.cartesian->y == 1 && first.cartesian->z == 0 &&
              !first.azimuth_min && first.speaker_labels == std::vector<std::string>{"M+030"},
          "Cartesian speaker position as authored");
    auto routed = render(bed, 0, {4});
    expect(routed[0], {1, 1, 0, 0});
    expect(routed[1], {0, 0, 1, 1});

    const auto bounded = xyz("-0.25", "0.5", "0.125") +
        "<position coordinate='X' bound='min'>-1</position><position coordinate='X' bound='max'>0</position>"
        "<position coordinate='Y' bound='min'>-0.5</position><position coordinate='Y' bound='max'>1</position>"
        "<position coordinate='Z' bound='min'>-0.125</position><position coordinate='Z' bound='max'>0.75</position>";
    const auto sparse = xyz("-0.25", "0.5", {}, false) +
        "<position coordinate='X' bound='max'>0</position><position coordinate='Z' bound='min'>-1</position>";
    bed = speakers(cblock(bounded, {}, times(0, 2)) +
                   cblock(bounded, gain(0) + "<jumpPosition>0</jumpPosition>", times(2, 4)) +
                   cblock(sparse, {}, times(6, 2)));
    const auto held = frame(bed.plan_frame(4, 4), 4, 48000);
    const auto& full = std::get<AdmDirectSpeaker>(held->data().elements.at(0).content);
    check(held->data().info.sample_count == 2 && full.gain_ramp && full.gain_ramp->begin_sample == 2 &&
              full.gain_ramp->end_sample == 6 && full.x_min == -1 && full.x_max == 0 &&
              full.y_min == -.5 && full.y_max == 1 && full.z_min == -.125 && full.z_max == .75,
          "seeking within a Cartesian gain ramp preserves all six bounds");
    const auto tail = frame(bed.plan_frame(6, 2), 6, 48000);
    const auto& one = std::get<AdmDirectSpeaker>(tail->data().elements.at(0).content);
    check(one.signal == full.signal && !one.gain_ramp && one.cartesian && one.cartesian->z == 0 &&
              !one.x_min && one.x_max == 0 && !one.y_min && !one.y_max && one.z_min == -1 && !one.z_max,
          "Cartesian bounds retain presence, including bounds on implicit Z");
    e = rejects(Kind::unsupported, [&] {
        speakers(cblock(sparse, {}, times(0, 2)) +
                 cblock(sparse + "<position coordinate='Y' bound='max'>1</position>",
                        gain(0) + "<jumpPosition>0</jumpPosition>", times(2, 2)));
    });
    check(e.path.ends_with("[1]/jumpPosition"), "Cartesian bounds changed during a gain ramp " + e.path);
    for (const auto* bad : {"<position coordinate='X' bound='min'>0.5</position>",
                            "<position coordinate='Y' bound='min'>0.75</position>"
                            "<position coordinate='Y' bound='max'>0.25</position>",
                            "<position coordinate='Z' bound='max'>-0.5</position>"}) {
        e = rejects(Kind::invalid, [&] { speakers(cblock(xyz("0", "0.5") + bad)); });
        check(e.path.ends_with("/position/bound"), "reversed Cartesian bounds " + e.path);
    }
}
void extent() {
    // A point at +30 degrees grows into a 60 by 20 degree source with depth over
    // four samples; the renderer crossfades the two endpoint gain vectors.
    auto blocks = block(gain(1), times(0, 0), 30) +
                  block("<width>60</width><height>20</height><depth>0.25</depth>", times(0, 4), 30) +
                  block("<width>360</width><height>360</height><jumpPosition>1</jumpPosition>", times(4, 2), 30);
    auto scene = compile_timeline(source(blocks), limits);
    auto p = scene.plan_frame(1, 8);
    const auto& ramp = std::get<AdmPolarRamp>(std::get<MonoObject>(p.elements.at(0).content).initial);
    check(ramp.first.extent.width == 0 && ramp.last.extent.width == 60 && ramp.last.extent.height == 20 &&
              ramp.last.extent.depth == 0.25,
          "authored sizes in the ramp");
    auto pcm = render(scene, 0, {8});
    check(render(scene, 0, {1, 2, 3, 2}) == pcm, "extended source segmentation");
    expect(pcm[0], {1, pcm[0][1], pcm[0][2], pcm[0][3], pcm[0][4], pcm[0][5], 0, 0});
    for (int n = 1; n < 6; ++n) {
        // Extended gains are power normalised; a crossfade between two such
        // vectors keeps the sum of squares at or below one.
        double power = 0;
        int sounding = 0;
        for (std::size_t c = 0; c < pcm.size(); ++c) {
            power += double(pcm[c][n]) * pcm[c][n];
            sounding += c != 3 && pcm[c][n] != 0;
        }
        check(power <= 1 + 1e-6 && power > .5 && sounding >= 2, "extended source spreads its energy");
    }
    for (int n : {4, 5}) // 360 by 360 degrees plays on every 5.1 speaker but the LFE.
        for (int c : {0, 1, 2, 4, 5})
            check(pcm[c][n] > .1f, "full sphere source");

    auto invalid = [&](std::string body) {
        return rejects(Kind::invalid, [&] { compile_timeline(source(block(body)), limits); });
    };
    check(invalid("<width>400</width>").path.ends_with("/width"), "polar width above 360");
    check(invalid("<height>-1</height>").path.ends_with("/height"), "negative height");
    auto e = rejects(Kind::unsupported, [&] {
        compile_timeline(source(cblock(xyz("1", "1", "0"), "<width>1.5</width>")), limits);
    });
    check(e.path.ends_with("/width"), "Cartesian size above 1");
    auto cartesian = compile_timeline(source(cblock(xyz("-1", "1", "0"), "<width>0.5</width><depth>1</depth>")),
                                      limits);
    const auto planned = cartesian.plan_frame(0, 1);
    const auto& state = std::get<AdmCartesianRamp>(std::get<MonoObject>(planned.elements.at(0).content).initial);
    check(state.last.extent.width == .5f && state.last.extent.depth == 1 && state.last.extent.height == 0,
          "Cartesian sizes as authored");
}
// Sounding output channels and their total power at sample n.
std::pair<int, double> spread(const std::vector<std::vector<float>>& pcm, std::size_t n) {
    int sounding = 0;
    double power = 0;
    for (const auto& plane : pcm) {
        sounding += std::abs(plane[n]) > 1e-3f;
        power += double(plane[n]) * plane[n];
    }
    return {sounding, power};
}
void distance() {
    // Distance changes no gain. Below 1 the source widens; beyond 1 a point
    // stays a point; at the origin it fills every direction.
    auto at = [&](std::string position) {
        return render(compile_timeline(source("<audioBlockFormat>" + position + "</audioBlockFormat>"), limits),
                      0, {1});
    };
    const auto polar = [](std::string az, std::string distance) {
        return "<position coordinate='azimuth'>" + az + "</position><position coordinate='elevation'>0</position>"
               "<position coordinate='distance'>" + distance + "</position>";
    };
    auto far = at(polar("30", "2"));
    expect(far[0], {1});
    check(spread(far, 0).first == 1, "a point beyond unit distance");
    for (const auto& pcm : {at(polar("30", "0.5")), at(polar("30", "0")), at(xyz("0.5", "0.5", "0")),
                            at(xyz("0", "0", "0"))}) {
        const auto [sounding, power] = spread(pcm, 0);
        check(sounding >= 3 && std::abs(power - 1) < 1e-6, "a nearer point spreads at unit power");
    }
    check(spread(at(polar("30", "0")), 0).first == 5, "the origin plays on every speaker but the LFE");

    // Approaching the listener over four samples, under any segmentation.
    auto approach = compile_timeline(
        source(block({}, times(0, 0), 30) + "<audioBlockFormat" + times(0, 4) + ">" + polar("30", "0.1") +
               "</audioBlockFormat>"),
        limits);
    auto pcm = render(approach, 0, {6});
    check(render(approach, 0, {1, 3, 2}) == pcm, "approach segmentation");
    check(spread(pcm, 0).first == 1 && spread(pcm, 3).first >= 3, "the point widens as it approaches");
    auto plan = approach.plan_frame(0, 6);
    const auto& ramp = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial);
    check(ramp.first.distance == 1 && std::abs(ramp.last.distance - .1) < 1e-6, "authored distances in the ramp");

}
void channel_lock() {
    // +15 degrees is equally near the 5.1 centre and left loudspeakers; the
    // lock takes the centre, the one with the lower absolute azimuth.
    auto locked = compile_timeline(source(block("<channelLock>1</channelLock>", {}, 15)), limits);
    auto pcm = render(locked, 0, {1});
    expect(pcm[2], {1});
    expect(pcm[0], {0});
    auto plan = locked.plan_frame(0, 1);
    const auto& state = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last;
    check(state.channel_lock && !state.channel_lock->max_distance, "lock without maxDistance");
    // No loudspeaker lies within 0.1, so the source stays between the two.
    auto near = compile_timeline(source(block("<channelLock maxDistance='0.1'>1</channelLock>", {}, 15)), limits);
    pcm = render(near, 0, {1});
    check(std::abs(pcm[0][0] - pcm[2][0]) < 1e-6 && pcm[0][0] > .7f, "maxDistance leaves the source unlocked");
    plan = near.plan_frame(0, 1);
    const auto& bounded = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last;
    check(bounded.channel_lock && std::abs(*bounded.channel_lock->max_distance - .1) < 1e-6, "authored maxDistance");
    // A lock released mid-programme crossfades from the loudspeaker to the panned position.
    auto release = compile_timeline(source(block("<channelLock>1</channelLock>", times(0, 0), 15) +
                                           block("<channelLock>0</channelLock>", times(0, 4), 15)),
                                    limits);
    pcm = render(release, 0, {4});
    check(pcm[2][0] == 1 && pcm[0][0] == 0 && pcm[0][3] > pcm[0][1] && render(release, 0, {1, 3}) == pcm,
          "lock release ramp");
    auto e = rejects(Kind::unsupported, [&] {
        compile_timeline(source(cblock(xyz("1", "1", "0"), "<channelLock>1</channelLock>")), limits);
    });
    check(e.path.ends_with("/channelLock"), "Cartesian channel lock " + e.path);
    compile_timeline(source(cblock(xyz("1", "1", "0"), "<channelLock maxDistance='0.5'>0</channelLock>")), limits);
}
void divergence() {
    // Full divergence over 30 degrees moves a centre source onto the 5.1 front pair.
    auto split = compile_timeline(source(block("<objectDivergence azimuthRange='30'>1</objectDivergence>")), limits);
    auto pcm = render(split, 0, {1});
    expect(pcm[2], {0});
    expect(pcm[0], {std::sqrt(.5f)});
    expect(pcm[1], {std::sqrt(.5f)});
    auto plan = split.plan_frame(0, 1);
    auto state = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last;
    check(state.divergence.value == 1 && state.divergence.azimuth_range == 30, "authored divergence");
    // Without azimuthRange, BS.2076-2 and later default to 0 degrees and earlier
    // versions to 45: no spread at all, or one onto the 5.1 front pair and beyond.
    auto later = compile_timeline(source(block("<objectDivergence>0.5</objectDivergence>")), limits);
    plan = later.plan_frame(0, 1);
    state = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last;
    check(state.divergence.value == .5 && state.divergence.azimuth_range == 0, "BS.2076-2 default range");
    expect(render(later, 0, {1})[2], {1});
    // BS.2076-1 binds PCM through the classic track and stream formats.
    const std::string at = "AT_00031001_01", as = "AS_00031001";
    auto classic = defs(ac, pack, block("<objectDivergence>0.5</objectDivergence>")) +
                   object("AO_1001", track_refs()) + "<audioTrackFormat audioTrackFormatID='" + at +
                   "' audioTrackFormatName='T' formatLabel='0001'>" + ref("audioStreamFormatIDRef", as) +
                   "</audioTrackFormat><audioStreamFormat audioStreamFormatID='" + as +
                   "' audioStreamFormatName='S' formatLabel='0001'>" + ref("audioChannelFormatIDRef", ac) +
                   ref("audioTrackFormatIDRef", at) + "</audioStreamFormat>";
    auto earlier = compile_timeline(
        bind_source(classic, {{1, uid, at, pack, 0}}, {48000, 1, 24, 8}, "ITU-R_BS.2076-1"), limits);
    plan = earlier.plan_frame(0, 1);
    state = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last;
    check(state.divergence.azimuth_range == 45, "BS.2076-1 default range");
    pcm = render(earlier, 0, {1});
    check(pcm[2][0] < 1 && pcm[0][0] > .1f && pcm[1][0] > .1f, "default range spreads earlier documents");
    auto e = rejects(Kind::unsupported, [&] {
        compile_timeline(source(cblock(xyz("1", "1", "0"), "<objectDivergence>0.5</objectDivergence>")), limits);
    });
    check(e.path.ends_with("/objectDivergence"), "Cartesian divergence " + e.path);
}
void zone_exclusion() {
    // Excluding the 5.1 front left loudspeaker moves a source there onto the
    // centre; a Cartesian zone over the left half moves it right instead.
    const std::string polar_zone = "<zone minElevation='-10' maxElevation='10' minAzimuth='20' maxAzimuth='40'>"
                                   "Front left</zone>";
    auto scene = compile_timeline(source(block("<zoneExclusion>" + polar_zone + "</zoneExclusion>", {}, 30)), limits);
    auto pcm = render(scene, 0, {1});
    expect(pcm[0], {0});
    expect(pcm[2], {1});
    auto plan = scene.plan_frame(0, 1);
    const auto zones = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last.zone_exclusion;
    check(zones.size() == 1 && std::get<AdmPolarZone>(zones[0]).min_azimuth == 20 &&
              std::get<AdmPolarZone>(zones[0]).max_elevation == 10,
          "authored polar zone");
    const std::string left_half = "<zone minX='-1' maxX='-0.1' minY='-1' maxY='1' minZ='-1' maxZ='1'/>";
    scene = compile_timeline(source(block("<zoneExclusion>" + left_half + polar_zone + "</zoneExclusion>", {}, 30)),
                             limits);
    plan = scene.plan_frame(0, 1);
    const auto both = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last.zone_exclusion;
    check(both.size() == 2 && std::get<AdmCartesianZone>(both[0]).max_x == -0.1 &&
              std::holds_alternative<AdmPolarZone>(both[1]),
          "zones in authored order");
    pcm = render(scene, 0, {1});
    check(pcm[0][0] == 0 && pcm[4][0] == 0 && (pcm[1][0] > .1f || pcm[2][0] > .1f), "left half excluded");

    auto invalid = [&](std::string zone) {
        return rejects(Kind::invalid, [&] {
            compile_timeline(source(block("<zoneExclusion>" + zone + "</zoneExclusion>")), limits);
        });
    };
    check(invalid("<zone minAzimuth='-45'/>").path.ends_with("/zoneExclusion/zone"), "incomplete zone");
    check(invalid("<zone minElevation='0' maxElevation='x' minAzimuth='0' maxAzimuth='1'/>")
              .path.ends_with("/zoneExclusion/zone/maxElevation"),
          "zone bound that is not a number");
    rejects(Kind::unsupported, [&] {
        compile_timeline(source(block("<zoneExclusion><zone minElevation='0' maxElevation='1' minAzimuth='0' "
                                      "maxAzimuth='1'><nested/></zone></zoneExclusion>")),
                         limits);
    });
    auto e = rejects(Kind::unsupported, [&] {
        compile_timeline(source(cblock(xyz("1", "1", "0"), "<zoneExclusion>" + left_half + "</zoneExclusion>")),
                         limits);
    });
    check(e.path.find("zoneExclusion") != std::string::npos, "Cartesian block zones " + e.path);
}
void screen() {
    // screenRef keeps the selected programme's reference screen, or the
    // default one; screenEdgeLock comes from the azimuth and elevation
    // positions of polar Objects and DirectSpeakers blocks.
    const auto in_programme = [](std::string blocks, std::string reference) {
        return bind_source(defs(ac, pack, blocks) + object("AO_1001", track_refs()) +
                           "<audioProgramme audioProgrammeID='APR_1001' audioProgrammeName='Programme'>" +
                           ref("audioContentIDRef", "ACO_1001") + reference + "</audioProgramme>" +
                           "<audioContent audioContentID='ACO_1001' audioContentName='Content'>" +
                           ref("audioObjectIDRef", "AO_1001") + "</audioContent>");
    };
    const auto state = [](const CompiledTimeline& scene) {
        const auto plan = scene.plan_frame(0, 1);
        return std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last;
    };
    const auto screen_of = [](std::string centre, std::string width, std::string aspect = "1.33") {
        return "<audioProgrammeReferenceScreen aspectRatio='" + aspect + "'><screenCentrePosition " + centre +
               "/><screenWidth " + width + "/></audioProgrammeReferenceScreen>";
    };
    const auto narrow = screen_of("azimuth='0' elevation='0'", "azimuth='40'");
    auto scene = compile_timeline(in_programme(block("<screenRef>1</screenRef>", {}, 20), narrow), limits);
    auto s = state(scene);
    const auto* polar = s.screen_ref ? std::get_if<AdmPolarScreen>(&*s.screen_ref) : nullptr;
    check(polar && polar->aspect_ratio == 1.33 && polar->azimuth == 0 && polar->distance == 1 &&
              polar->width_azimuth == 40,
          "programme reference screen");
    // The narrow screen's left edge (20 degrees) maps to the default
    // reproduction screen's (29 degrees), nearer the front left loudspeaker.
    const auto scaled = render(scene, 0, {1});
    const auto plain = render(compile_timeline(in_programme(block({}, {}, 20), narrow), limits), 0, {1});
    check(scaled[0][0] > plain[0][0] + .1f && scaled[2][0] < plain[2][0], "screen scaling moves the source");
    s = state(compile_timeline(
        in_programme(block("<screenRef>1</screenRef>"),
                     screen_of("X='-0.3' Y='0.9' Z='0.1'", "X='1.2'", "1.5")),
        limits));
    const auto* box = s.screen_ref ? std::get_if<AdmCartesianScreen>(&*s.screen_ref) : nullptr;
    check(box && box->x == -0.3 && box->y == 0.9 && box->z == 0.1 && box->width_x == 1.2 && box->aspect_ratio == 1.5,
          "Cartesian reference screen");
    for (auto without : {compile_timeline(in_programme(block("<screenRef>1</screenRef>"), {}), limits),
                         compile_timeline(source(block("<screenRef>1</screenRef>")), limits)}) {
        s = state(without);
        polar = s.screen_ref ? std::get_if<AdmPolarScreen>(&*s.screen_ref) : nullptr;
        check(polar && polar->aspect_ratio == 1.78 && polar->width_azimuth == 58, "default reference screen");
    }
    check(!state(compile_timeline(in_programme(block("<screenRef>0</screenRef>"), narrow), limits)).screen_ref,
          "screenRef 0");

    const auto locked = cblock("<position coordinate='azimuth' screenEdgeLock='right'>10</position>"
                               "<position coordinate='elevation' screenEdgeLock='top'>0</position>");
    scene = compile_timeline(source(locked), limits);
    s = state(scene);
    check(s.screen_edge_lock.horizontal == AdmScreenEdge::right && s.screen_edge_lock.vertical == AdmScreenEdge::top,
          "object screen edge lock");
    const auto pcm = render(scene, 0, {1});
    check(pcm[1][0] > pcm[0][0], "locked to the right screen edge");
    rejects(Kind::invalid, [&] {
        compile_timeline(source(block("<position coordinate='distance' screenEdgeLock='left'>1</position>")), limits);
    });
    rejects(Kind::unsupported,
            [&] { compile_timeline(source(cblock(xyz("0", "1", "0"), "<screenRef>1</screenRef>")), limits); });
    rejects(Kind::unsupported, [&] {
        compile_timeline(source(cblock("<cartesian>1</cartesian><position coordinate='X' screenEdgeLock='left'>0"
                                       "</position><position coordinate='Y'>1</position>")),
                         limits);
    });

    const std::string ds = "AC_00011001", ap = "AP_00011001";
    const auto direct = [&](std::string positions) {
        return compile_timeline(bind_source(defs(ds, ap, cblock(positions)) + object("AO_1001", track_refs(ap, uid)),
                                            {{1, uid, ds + "_00", ap, 0}}),
                                limits);
    };
    auto speaker_scene = direct("<position coordinate='azimuth' screenEdgeLock='left'>20</position>"
                                "<position coordinate='elevation'>0</position>");
    const auto plan = speaker_scene.plan_frame(0, 1);
    const auto& speaker = std::get<AdmDirectSpeaker>(plan.elements.at(0).content);
    check(speaker.screen_edge_lock.horizontal == AdmScreenEdge::left &&
              speaker.screen_edge_lock.vertical == AdmScreenEdge::none,
          "DirectSpeakers screen edge lock");
    rejects(Kind::invalid, [&] {
        direct("<position coordinate='azimuth'>20</position><position coordinate='azimuth' bound='min' "
               "screenEdgeLock='left'>0</position><position coordinate='elevation'>0</position>");
    });
    // Z can precede Y. Locks move only the nominal position at render time.
    const auto corner = direct("<position coordinate='Z' screenEdgeLock='bottom'>0.25</position>"
                               "<position coordinate='Y' bound='min'>-0.5</position>"
                               "<position coordinate='Y'>1</position>"
                               "<position coordinate='X' screenEdgeLock='right'>-0.25</position>");
    const auto snapshot = frame(corner.plan_frame(0, 1), 0, 48000);
    const auto& locked_speaker = std::get<AdmDirectSpeaker>(snapshot->data().elements.at(0).content);
    check(locked_speaker.cartesian && locked_speaker.cartesian->x == -.25 &&
              locked_speaker.cartesian->z == .25 && locked_speaker.y_min == -.5 &&
              locked_speaker.screen_edge_lock.horizontal == AdmScreenEdge::right &&
              locked_speaker.screen_edge_lock.vertical == AdmScreenEdge::bottom,
          "Cartesian speaker locks use X and Z and preserve the authored coordinates");
    for (const auto* bad : {"<position coordinate='Y' screenEdgeLock='top'>1</position>",
                            "<position coordinate='Y'>1</position>"
                            "<position coordinate='Z' screenEdgeLock='right'>0</position>",
                            "<position coordinate='Y'>1</position>"
                            "<position coordinate='Z' bound='max' screenEdgeLock='top'>1</position>"}) {
        try {
            direct(std::string("<position coordinate='X'>0</position>") + bad);
            throw std::runtime_error("accepted misplaced Cartesian screen edge lock");
        } catch (const XmlError& e) {
            check(e.kind == XmlErrorKind::invalid, "Cartesian lock axis diagnostic");
        }
    }

    auto invalid = [&](std::string reference) {
        return rejects(Kind::invalid, [&] { in_programme(block({}), reference); });
    };
    invalid("<audioProgrammeReferenceScreen aspectRatio='1.78'><screenCentrePosition azimuth='0' elevation='0'/>"
            "</audioProgrammeReferenceScreen>");
    invalid(screen_of("azimuth='0' elevation='0'", "X='0.5'"));
    invalid(screen_of("azimuth='180' elevation='0'", "azimuth='58'"));
    invalid(screen_of("azimuth='0' elevation='0'", "azimuth='58'", "wide"));
    invalid(screen_of("azimuth='0' elevation='0' X='1'", "azimuth='58'"));
    invalid(screen_of("X='0' Y='1'", "X='0.5'"));
    bool duplicate = false;
    try {
        in_programme(block({}), narrow + narrow);
    } catch (const std::exception&) {
        duplicate = true;
    }
    check(duplicate, "document parsing rejects a second reference screen");
}
void diffuse() {
    // diffuse reaches both endpoints of a ramp, polar and Cartesian, and marks
    // the presentation.
    auto scene = compile_timeline(source(block("<diffuse>0</diffuse>", times(0, 2)) +
                                         block("<diffuse>0.75</diffuse>", times(2, 4))),
                                  limits);
    auto plan = scene.plan_frame(2, 1);
    const auto ramp = std::get<AdmPolarRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial);
    check(ramp.first.diffuse == 0 && ramp.last.diffuse == 0.75 && ramp.begin_sample == 2 && ramp.end_sample == 6 &&
              scene.diffuse(),
          "diffuse ramp");
    scene = compile_timeline(source(cblock(xyz("0.5", "1"), "<diffuse>0.25</diffuse>")), limits);
    plan = scene.plan_frame(0, 1);
    check(std::get<AdmCartesianRamp>(std::get<MonoObject>(plan.elements.at(0).content).initial).last.diffuse == .25,
          "Cartesian diffuse");
    check(!compile_timeline(source(block("<diffuse>0</diffuse>")), limits).diffuse(), "zero diffuse");
}
void parent_gain() {
    // A parent's gain and mute apply to the PCM of the child below it, once.
    auto nested = [&](std::string parent_controls) {
        return compile_timeline(bind_source(defs(ac, pack, block(gain(2))) +
                                            object("AO_1001", ref("audioObjectIDRef", "AO_1002") + parent_controls) +
                                            object("AO_1002", track_refs() + "<gain>1.5</gain>")),
                                limits);
    };
    expect(render(nested("<gain>0.25</gain>"), 0, {2})[2], {.75f, .75f});
    expect(render(nested("<gain>0.25</gain><mute>1</mute>"), 0, {2})[2], {0, 0});
    expect(render(nested({}), 0, {2})[2], {3, 3});
}
void direct_gain_ramp() {
    const std::string ds = "AC_00011001", ap = "AP_00011001";
    auto speakers = [&](std::string blocks) {
        return compile_timeline(bind_source(defs(ds, ap, blocks) + object("AO_1001", track_refs(ap, uid)),
                                            {{1, uid, ds + "_00", ap, 0}}),
                                limits);
    };
    // jumpPosition 0: the gain moves over the whole block from its predecessor's.
    auto whole = speakers(block(gain(1), times(0, 2)) + block(gain(0) + "<jumpPosition>0</jumpPosition>", times(2, 4)));
    auto pcm = render(whole, 0, {6});
    expect(pcm[2], {1, 1, 1, .75f, .5f, .25f});
    check(render(whole, 0, {1, 2, 3}) == pcm, "ramp segmentation");
    expect(render(whole, 3, {3})[2], {.75f, .5f, .25f}); // Reading from inside the ramp.
    auto plan = whole.plan_frame(3, 3);
    const auto& ramp = std::get<AdmDirectSpeaker>(plan.elements.at(0).content).gain_ramp;
    check(ramp && ramp->begin_sample == 2 && ramp->end_sample == 6 && ramp->first == 1 && ramp->last == 0,
          "ramp keeps its original endpoints");
    // jumpPosition 1 with interpolationLength: over that length, then held.
    auto short_ramp = speakers(block(gain(2), times(0, 1)) +
                               block("<jumpPosition interpolationLength='2S48000'>1</jumpPosition>", times(1, 4)));
    expect(render(short_ramp, 0, {5})[2], {2, 2, 1.5f, 1, 1});
    // Endpoints between samples: the ramp runs from 1.5 to 4 samples.
    auto between = speakers(block(gain(1), times(0, 6, 192000)) +
                            block(gain(0) + "<jumpPosition>0</jumpPosition>", times(6, 10, 192000)));
    expect(render(between, 0, {4})[2], {1, 1, .8f, .4f});
    // Without jumpPosition, or with a bare jump, the gain switches at the block start.
    expect(render(speakers(block(gain(1), times(0, 2)) + block(gain(0), times(2, 2))), 0, {4})[2], {1, 1, 0, 0});
    expect(render(speakers(block(gain(1), times(0, 2)) + block(gain(0) + "<jumpPosition>1</jumpPosition>", times(2, 2))),
                  0, {4})[2],
           {1, 1, 0, 0});
    // A ramp may not change the loudspeaker routing.
    auto e = rejects(Kind::unsupported, [&] {
        speakers(block(gain(1), times(0, 2)) + block("<jumpPosition>0</jumpPosition>", times(2, 2), 30));
    });
    check(e.path.ends_with("/jumpPosition"), "routing change in a gain ramp " + e.path);
    rejects(Kind::invalid, [&] {
        speakers(block(gain(1), times(0, 2)) +
                 block("<jumpPosition interpolationLength='3S48000'>1</jumpPosition>", times(2, 2)));
    });
}
void frame_label_budget() {
    const std::string label = "private:monitor-alternate-for-main";
    const std::string ch = "AC_00011001", ap = "AP_00011001";
    auto definitions =
        defs(ch, ap,
             block(ref("speakerLabel", label) + ref("speakerLabel", "M+030") + ref("speakerLabel", label)));
    auto test_source = [&](int second_start) {
        return bind_source(
            definitions + object("AO_1001", track_refs(ap, uid), attr("duration", timecode(2, 48000))) +
                object("AO_1002", track_refs(ap, "ATU_00000002"),
                       attr("start", timecode(second_start, 48000)) + attr("duration", timecode(2, 48000))),
            {{1, uid, ch + "_00", ap, 0}, {2, "ATU_00000002", ch + "_00", ap, 1}});
    };
    const auto one =
        sizeof(std::vector<std::string>) + 3 * sizeof(std::string) + 2 * (label.size() + 1) + 6;
    auto budget = limits;
    budget.max_frame_metadata_bytes = one * 2;
    auto both = compile_timeline(test_source(1), budget);
    expect(render(both, 0, {4})[0], {1, 3, 2, 0});
    auto held = frame(both.plan_frame(1, 1), 1, 48000);
    auto labels = std::get<AdmDirectSpeaker>(held->data().elements.at(1).content).speaker_labels;
    check(labels == std::vector<std::string>{label, "M+030", label},
          "frame byte accounting preserves label occurrences");
    --budget.max_frame_metadata_bytes;
    auto short_budget = compile_timeline(test_source(1), budget);
    auto error = rejects(Kind::resource_limit, [&] { short_budget.plan_frame(1, 1); });
    check(error.path.find("AO_1002") != error.path.npos && error.where.line == 1,
          "budget error source occurrence");
    expect(render(short_budget, 2, {1})[0], {2});
    budget.max_frame_metadata_bytes = one;
    auto separate = compile_timeline(test_source(2), budget);
    expect(render(separate, 0, {1, 2, 1})[0], {1, 1, 2, 2});

    const std::vector<ChnaEntry> common_mono{{1, uid, "AC_00010003_00", "AP_00010001", 0}};
    budget.max_frame_metadata_bytes = sizeof(std::vector<std::string>) + sizeof(std::string) +
                                      sizeof("urn:itu:bs:2051:0:speaker:M+000") +
                                      sizeof(std::optional<std::string>) + sizeof("AP_00010001");
    auto common = compile_timeline(bind_source({}, common_mono), budget);
    expect(render(common, 0, {1})[2], {1});
    --budget.max_frame_metadata_bytes;
    auto too_small = compile_timeline(bind_source({}, common_mono), budget);
    rejects(Kind::resource_limit, [&] { too_small.plan_frame(0, 1); });
}
void shared_hoa_channel() {
    const std::string ch = "AC_00041001", first = "AP_00041001", second = "AP_00041002";
    const auto bind = [&](const std::string& blocks) {
        return bind_source(
            defs(ch, first, blocks) +
                "<audioPackFormat audioPackFormatID='" + second + "' audioPackFormatName='N3D'>" +
                ref("audioChannelFormatIDRef", ch) + ref("normalization", "N3D") + "</audioPackFormat>" +
                object("AO_1001", track_refs(first, uid)) +
                object("AO_1002", track_refs(second, "ATU_00000002"), attr("start", timecode(1, 48000))),
            {{1, uid, ch + "_00", first, 0}, {2, "ATU_00000002", ch + "_00", second, 1}});
    };
    const std::string harmonic = "<order>2</order><degree>-2</degree>";
    auto bound = bind("<audioBlockFormat>" + harmonic + "</audioBlockFormat>");
    constexpr auto one = sizeof(std::vector<HoaComponent>) + sizeof(HoaComponent);
    TimelineLimits budget{1, 2, 0, 2 * one};
    auto copy = bound;
    const auto plan = compile_timeline(std::move(copy), budget).plan_frame(1, 7);
    check(plan.elements.size() == 2 && plan.elements[0].id != plan.elements[1].id, "distinct HOA instances");
    const auto& a = std::get<HoaScene>(plan.elements[0].content);
    const auto& b = std::get<HoaScene>(plan.elements[1].content);
    check(a.normalization == HoaNormalization::sn3d && a.components.at(0).signal == SignalId(1) &&
              b.normalization == HoaNormalization::n3d && b.components.at(0).signal == SignalId(2),
          "shared HOA channel inherits normalization per pack");
    --budget.max_frame_metadata_bytes;
    const auto limited = compile_timeline(std::move(bound), budget);
    check(limited.plan_frame(0, 8).sample_count == 1, "only active HOA components consume frame metadata");
    rejects(Kind::resource_limit, [&] { limited.plan_frame(1, 1); });

    // The second instance starts one sample later, so its first gain
    // still applies when the first instance has switched to the next block.
    auto timed = bind("<audioBlockFormat" + times(0, 4) + ">" + harmonic + gain(1) + "</audioBlockFormat>" +
                      "<audioBlockFormat" + times(4, 4) + ">" + harmonic + gain(2) + "</audioBlockFormat>");
    budget = {2, 2, 2, 2 * one};
    const auto split = compile_timeline(BoundPresentation(timed), budget).plan_frame(4, 4);
    check(split.sample_count == 1 &&
              std::get<HoaScene>(split.elements.at(0).content).components.at(0).gain == 2 &&
              std::get<HoaScene>(split.elements.at(1).content).components.at(0).gain == 1,
          "shared HOA gains follow individual object clocks");
    --budget.max_endpoint_checks;
    rejects(Kind::resource_limit, [&] { compile_timeline(std::move(timed), budget); });
}
void gain_domain() {
    for (const auto* value : {"<gain>-1</gain>", "<gain gainUnit='dB'>6200</gain>"}) {
        auto e = rejects(Kind::unsupported, [&] { compile_timeline(source(block(value)), limits); });
        check(e.path.find("AC_00031001/audioBlockFormat[0]/gain") != e.path.npos && e.where.line == 1,
              "gain exceeds profile with source provenance");
    }
    try {
        source(block("<gain>1a</gain>"));
    } catch (const XmlError& e) {
        check(e.kind == XmlErrorKind::invalid, "malformed gain remains XML invalid");
        return;
    }
    throw std::runtime_error("malformed gain accepted");
}
void frame_lifetime() {
    auto held = [] {
        auto scene = compile_timeline(source(block(gain(2))), limits);
        return frame(scene.plan_frame(0, 2), 0, scene.presentation().source.sample_rate);
    }();
    auto renderer = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 7);
    auto out = renderer.renderer->process(*held);
    check(bool(out.audio), "owned frame after timeline destruction");
    expect(out.audio->planes[2], {2, 2});
}
void wide_and_capacity() {
    const std::string denominator = "18446744073709551617";
    const std::string one = "00:00:00.00000000000000000001S" + denominator;
    const std::string complement = "00:00:00.18446744073709551616S" + denominator;
    auto good = source(block({}, attr("rtime", complement) + attr("duration", timecode(2, 48000))),
                       attr("start", one), {}, 1);
    auto accepted = compile_timeline(std::move(good), limits);
    auto p = accepted.plan_frame(1, 1);
    auto r = std::get<AdmPolarRamp>(std::get<MonoObject>(p.elements.at(0).content).initial);
    check(r.begin_sample == 1 && r.begin_fraction.numerator == 0 && r.begin_fraction.denominator == 1,
          "wide cancellation");
    rejects(Kind::unsupported, [&] { compile_timeline(source(block({}), attr("start", one)), limits); });
    auto invisible = block(gain(7), attr("rtime", one) +
                                        attr("duration", "00:00:00.00000000000000000000S" + denominator)) +
                     block(gain(1), attr("rtime", one) + attr("duration", timecode(3, 48000)));
    // An unrepresentable visible ramp start must still fail.
    rejects(Kind::unsupported, [&] { compile_timeline(source(invisible), limits); });
    // This zero-duration event participates in the source timeline, but
    // needs no SceneFrame fraction because its interval contains no sample.
    auto clipped =
        compile_timeline(source(block({}, attr("rtime", one) + attr("duration", timecode(0, 48000))) +
                                block(gain(5), times(2, 1))),
                         limits);
    expect(render(clipped, 0, {3})[2], {0, 0, 5});
    std::string blocks;
    for (int i = 0; i < 16000; ++i)
        blocks += block({}, times(i, 1));
    auto dense =
        bind_source(defs(ac, pack, blocks) + object("AO_1001", track_refs()), mono, {48000, 1, 24, 16000});
    for (auto budget : std::array<TimelineLimits, 3>{
             {{15999, 1, 16000, 0}, {16000, 0, 16000, 0}, {16000, 1, 15999, 0}}}) {
        auto copy = dense;
        rejects(Kind::resource_limit, [&] { compile_timeline(std::move(copy), budget); });
    }
    auto timeline = compile_timeline(std::move(dense), {16000, 1, 16000, 0});
    expect(render(timeline, 15999, {1})[2], {1});
}
} // namespace
int main() {
    try {
        fractional();
        motion_and_gain();
        validation();
        containment();
        shared_channel();
        direct();
        cartesian();
        position_offsets();
        extent();
        distance();
        channel_lock();
        divergence();
        zone_exclusion();
        screen();
        diffuse();
        parent_gain();
        direct_gain_ramp();
        coordinate_jumps();
        frame_label_budget();
        shared_hoa_channel();
        gain_domain();
        frame_lifetime();
        wide_and_capacity();
        std::cout
            << "ADM timeline: exact PCM, seek, bounds, controls, DirectSpeakers, Cartesian, extent, distance, channel lock, divergence, zone exclusion, parent gain, DirectSpeakers gain ramps, 16000 blocks passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
