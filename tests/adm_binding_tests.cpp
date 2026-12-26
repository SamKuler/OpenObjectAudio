// SPDX-License-Identifier: Apache-2.0
#include "binding.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <sstream>

using namespace ooa::adm_detail;
namespace {
constexpr XmlLimits xml_limits{8u << 20, 64, 100000, 64, 200000, 128, 16u << 20};
constexpr PcmFormat pcm{48000, 8, 24, 8};
constexpr auto left = "AC_00031001", right = "AC_00031002", mono = "AP_00031001", stereo = "AP_00031002";
constexpr auto nested = "AP_00031003";
const std::string u1 = "ATU_00000001", u2 = "ATU_00000002", u3 = "ATU_00000003", u4 = "ATU_00000004",
                  zero = "ATU_00000000";
std::size_t largest{};
void check(bool ok, const std::string& reason) {
    if (!ok)
        throw std::runtime_error(reason);
}
std::string ref(std::string field, const std::string& id) {
    return "<" + field + ">" + id + "</" + field + ">";
}
std::string channel(std::string id) {
    return "<audioChannelFormat audioChannelFormatID='" + id +
           "' audioChannelFormatName='Test'>"
           "<audioBlockFormat><position coordinate='azimuth'>0</position><position "
           "coordinate='elevation'>0</position>"
           "</audioBlockFormat></audioChannelFormat>";
}
std::string pack(std::string id, std::string body, std::string attrs = {}) {
    return "<audioPackFormat audioPackFormatID='" + id + "' audioPackFormatName='Pack' " + attrs + ">" +
           body + "</audioPackFormat>";
}
std::string object(std::string id, std::string body, std::string attrs = {}) {
    return "<audioObject audioObjectID='" + id + "' audioObjectName='Object' " + attrs + ">" + body +
           "</audioObject>";
}
std::string program(std::string id, std::string body, std::string attrs = {}) {
    return "<audioProgramme audioProgrammeID='" + id + "' audioProgrammeName='Programme' " + attrs + ">" +
           body + "</audioProgramme>";
}
std::string content(std::string id, std::string body) {
    return "<audioContent audioContentID='" + id + "' audioContentName='Content'>" + body + "</audioContent>";
}
std::string allocation(std::vector<std::string> packs, std::vector<std::string> uids) {
    std::string body;
    for (auto& p : packs)
        body += ref("audioPackFormatIDRef", p);
    for (auto& u : uids)
        body += ref("audioTrackUIDRef", u);
    return body;
}
ChnaEntry row(std::string uid, std::string channel, std::string pack, std::uint32_t track,
              std::uint32_t slot) {
    return {track, std::move(uid), std::move(channel) + "_00", std::move(pack), slot};
}
const std::string defs =
    channel(left) + channel(right) + pack(mono, ref("audioChannelFormatIDRef", left)) +
    pack(stereo, ref("audioChannelFormatIDRef", left) + ref("audioChannelFormatIDRef", right)) +
    pack(nested, ref("audioChannelFormatIDRef", right) + ref("audioPackFormatIDRef", mono));
const auto rows = std::vector{row(u1, left, mono, 1, 6), row(u2, left, mono, 2, 3)};
BoundPresentation compile_xml(std::string body, std::vector<ChnaEntry> tracks = {},
                              std::optional<std::string> requested = {}, PcmFormat format = pcm,
                              std::size_t limit = 1000000, std::vector<std::string> complementary = {}) {
    std::string xml =
        body.empty() ? ""
                     : "<audioFormatExtended version='ITU-R_BS.2076-3'>" + body + "</audioFormatExtended>";
    auto document =
        std::make_shared<const ParsedDocument>(parse_document(std::move(xml), tracks, xml_limits));
    auto out = compile_presentation(std::move(document), format, std::move(requested), {limit}, complementary);
    largest = std::max(largest, out.work);
    return out;
}
template <class F> BindingError rejects(BindingErrorKind kind, F f) {
    try {
        f();
    } catch (const BindingError& e) {
        check(e.kind == kind, "unexpected diagnostic " + std::string(e.what()));
        return e;
    }
    throw std::runtime_error("expected binding diagnostic");
}
void allocation_vectors() {
    using K = BindingErrorKind;
    std::size_t permutations = 0;
    auto run = [&](std::vector<std::string> roots, std::vector<std::string> uids,
                   std::vector<ChnaEntry> tracks, std::optional<K> failure, auto assertion,
                   bool fixed = true) {
        std::sort(uids.begin(), uids.end());
        do {
            auto compile = [&] {
                return compile_xml(defs + (fixed ? object("AO_1001", allocation(roots, uids)) : ""), tracks);
            };
            if (failure)
                rejects(*failure, compile);
            else
                assertion(compile());
            ++permutations;
        } while (std::next_permutation(uids.begin(), uids.end()));
    };
    auto none = [](auto&&) {};
    run({mono, mono}, {u1, u2}, rows, {}, [](const auto& p) {
        check(p.items.size() == 2 && p.channels.size() == 1, "two mono roots share channel");
        for (std::size_t i = 0; i < 2; ++i) {
            auto& item = p.items[i];
            check(item.uid == (i ? u2 : u1) && item.pack_instance == i && item.slot == 0 &&
                      item.signal == ooa::SignalId(i + 1) && item.element == ooa::ElementId(i + 1),
                  "canonical mono grouping");
        }
    });
    run({stereo, stereo}, {u1, u2, u3, u4},
        {row(u1, left, stereo, 1, 0), row(u2, right, stereo, 1, 1), row(u3, left, stereo, 1, 2),
         row(u4, right, stereo, 1, 3)},
        K::ambiguous, none);
    run({stereo}, {zero, zero}, {}, {}, [](const auto& p) {
        check(p.items.size() == 2 && p.items[0].element != p.items[1].element && !p.items[0].track &&
                  !p.items[1].uid && p.items[0].signal == p.items[1].signal &&
                  p.items[0].signal == ooa::SignalId(UINT64_MAX),
              "two explicit silent slots");
    });
    run({stereo}, {u1}, {row(u1, left, stereo, 1, 0)}, K::contradictory, none);
    run({nested}, {u1, u2}, {row(u1, left, mono, 1, 0), row(u2, right, nested, 2, 1)}, {}, [](const auto& p) {
        check(p.items.size() == 2 && p.items[0].uid == u2 && p.items[1].uid == u1 &&
                  p.items[1].pack_path == std::vector<std::string>{nested, mono},
              "nested ancestor constraints");
    });
    run({nested}, {u1, u2}, {row(u1, left, mono, 1, 0), row(u2, right, mono, 2, 1)}, K::contradictory, none);
    run(
        {}, {u1}, {row(u1, left, mono, 1, 0)}, {},
        [](const auto& p) {
            check(!p.programme && p.items.size() == 1 && p.items[0].objects.empty() &&
                      p.items[0].pack_path.front() == mono,
                  "unconstrained CHNA mono");
        },
        false);
    run({}, {u1}, {row(u1, left, mono, 1, 0)}, K::contradictory, none);
    check(permutations == 34, "EAR allocation vector count");
    auto infer = compile_xml(defs, {row(u1, left, mono, 1, 0), row(u2, right, nested, 2, 1)});
    check(infer.items[1].pack_path.front() == nested && infer.items[1].uid == u1, "inferred ancestor root");
}

void numeric_attributes() {
    check(xml_number(" \t+1.25e-2\r\n") == .0125, "signed XML decimal with whitespace");
    check(xml_number("-.5") == -.5, "decimal without integer digits");
    for (auto invalid : {"", "+", "+-2", "1,5", "12dB", "1e", "NaN", "-INF", "1e999", "1e-999"})
        check(!xml_number(invalid), std::string("invalid XML number: ") + invalid);
}

void selection() {
    const auto a = ref("audioObjectIDRef", "AO_1001"), b = ref("audioObjectIDRef", "AO_1002");
    auto base =
        defs +
        object("AO_1001", allocation({mono}, {u1}) + b + ref("audioComplementaryObjectIDRef", "AO_1003")) +
        object("AO_1002", allocation({mono}, {u2})) + object("AO_1003", b + "<futureProcessing/>") +
        object("AO_1004", allocation({mono}, {u3})) +
        content("ACO_1001", a + ref("audioObjectIDRef", "AO_1003")) + content("ACO_1002", a) +
        content("ACO_1003", ref("audioObjectIDRef", "AO_1004")) +
        program("APR_1002", ref("audioContentIDRef", "ACO_1003")) +
        program("APR_1001", ref("audioContentIDRef", "ACO_1002") + ref("audioContentIDRef", "ACO_1001"));
    auto tracks = rows;
    tracks.push_back(row(u3, left, mono, 5, 4));
    auto p = compile_xml(base, tracks);
    check(p.programme == "APR_1001" && p.items.size() == 4, "default and complementary-path pruning");
    for (std::size_t i = 0; i < 4; ++i) {
        const auto& it = p.items[i];
        check(it.content->id == (i < 2 ? "ACO_1001" : "ACO_1002") && it.objects.size() == 1 + i % 2 &&
                  it.track->track_index == 1 + i % 2 && it.element == ooa::ElementId(i + 1),
              "shared parent and child per content");
    }
    auto high = compile_xml(base, tracks, "APR_1002");
    check(high.items.size() == 1 && high.items.front().signal == ooa::SignalId(5),
          "explicit higher programme");
    rejects(BindingErrorKind::missing_programme, [&] { compile_xml(base, tracks, "APR_1fff"); });
    auto no = compile_xml(defs + object("AO_1001", b + allocation({mono}, {u1})) +
                              object("AO_1002", allocation({mono}, {u2})),
                          tracks);
    check(!no.programme && no.items.size() == 2 && no.items[0].uid == u1 && no.items[1].uid == u2,
          "root object selection");
    auto dup =
        compile_xml(defs + object("AO_1001", b + b) + object("AO_1002", allocation({mono}, {u1})), tracks);
    check(dup.items.size() == 2 && dup.items[1].objects.back().occurrence == 1 &&
              dup.items[0].element != dup.items[1].element,
          "duplicate AO path");
    rejects(BindingErrorKind::invalid, [&] {
        compile_xml(object("AO_1001", ref("audioComplementaryObjectIDRef", "AO_1002")) +
                    object("AO_1002", ref("audioComplementaryObjectIDRef", "AO_1003")) +
                    object("AO_1003", ""));
    });
}
void processing() {
    using K = BindingErrorKind;
    auto own = allocation({mono}, {u1}), child = ref("audioObjectIDRef", "AO_1002");
    auto leaf = object("AO_1002", own);
    auto parent = [&](std::string control, bool has_source) {
        return compile_xml(defs + object("AO_1001", child + control + (has_source ? own : "")) + leaf, rows);
    };
    // A parent's gain and mute reach every item below it, its own sources included, once.
    const auto gains = [](const BoundPresentation& b) {
        std::vector<double> out;
        for (const auto& item : b.items) out.push_back(item.gain);
        return out;
    };
    for (bool own_source : {false, true}) {
        const std::vector<double> half(1 + own_source, .5), silent(1 + own_source, 0.), unity(1 + own_source, 1.);
        check(gains(parent("<gain>0.5</gain>", own_source)) == half, "parent gain");
        check(gains(parent("<mute>1</mute>", own_source)) == silent, "parent mute");
        check(gains(parent("<gain gainUnit='dB'>0</gain><mute>0</mute>", own_source)) == unity, "neutral parent");
    }
    // Gains multiply along each actual path: AO_1004 below AO_1002 below AO_1001,
    // and again directly below AO_1003, takes each path's gains once.
    auto nested = compile_xml(defs + object("AO_1001", ref("audioObjectIDRef", "AO_1002") + "<gain>0.5</gain>") +
                                  object("AO_1002", ref("audioObjectIDRef", "AO_1004") + "<gain>0.25</gain>") +
                                  object("AO_1003", ref("audioObjectIDRef", "AO_1004") + "<gain>4</gain>") +
                                  object("AO_1004", own + "<gain>2</gain>"),
                              rows);
    std::vector<std::pair<std::string, double>> paths;
    for (const auto& item : nested.items) paths.emplace_back(item.objects.front().id, item.gain);
    std::sort(paths.begin(), paths.end());
    check(paths == std::vector<std::pair<std::string, double>>{{"AO_1001", .25}, {"AO_1003", 8.}},
          "nested and shared object gains");
    auto huge = rejects(K::unsupported, [&] {
        compile_xml(defs + object("AO_1001", child + "<gain>1e300</gain>") + object("AO_1002", own + "<gain>1e300</gain>"),
                    rows);
    });
    check(huge.path.ends_with("AO_1002.gain"), "effective gain overflow");
    auto render = [&](std::string body, std::string attrs = {}) {
        return compile_xml(defs + object("AO_1001", own + body, attrs), rows);
    };
    auto gain = render("<gain>0.125</gain><positionOffset coordinate='azimuth'>0</positionOffset>");
    check(gain.items.front().gain == 0.125, "leaf gain and neutral offset");
    check(render("<gain>0.4</gain><mute>1</mute>").items.front().gain == 0, "leaf mute");
    std::string bounded =
        "<audioObjectInteraction onOffInteract='0' gainInteract='1'>"
        "<gainInteractionRange bound='min'>0.5</gainInteractionRange></audioObjectInteraction>";
    check(render(bounded + "<gain>0.25</gain>", "interact='1'").items.front().gain == 0.5,
          "initial gain clamp");
    auto posrange = [&](std::string min, std::string max, bool enabled) {
        return render("<audioObjectInteraction onOffInteract='0' positionInteract='" +
                          std::to_string(enabled) +
                          "'>"
                          "<positionInteractionRange coordinate='azimuth' bound='min'>" +
                          min +
                          "</positionInteractionRange>"
                          "<positionInteractionRange coordinate='azimuth' bound='max'>" +
                          max +
                          "</positionInteractionRange>"
                          "</audioObjectInteraction>",
                      "interact='1'");
    };
    check(posrange("-10", "10", true).items.front().offset.azimuth == 0 &&
              posrange("5", "10", false).items.front().offset.azimuth == 0 &&
              posrange("5", "10", true).items.front().offset.azimuth == 5 &&
              posrange("-10", "-5", true).items.front().offset.azimuth == -5,
          "only an enabled pair of bounds clamps a missing offset");
    const auto partial = render(
        "<positionOffset coordinate='azimuth'>5</positionOffset>"
        "<audioObjectInteraction onOffInteract='0' positionInteract='1'>"
        "<positionInteractionRange coordinate='azimuth' bound='min'>10</positionInteractionRange>"
        "</audioObjectInteraction>", "interact='1'");
    check(partial.items.front().offset.azimuth == 5, "a single position bound leaves the offset unchanged");
    rejects(K::unsupported,
            [&] { render("<future><positionOffset coordinate='azimuth'>0</positionOffset></future>"); });
    auto avs =
        "<alternativeValueSet alternativeValueSetID='AVS_1002_0001'><gain>0.5</gain></alternativeValueSet>";
    auto ar = ref("alternativeValueSetIDRef", "AVS_1002_0001");
    auto contentref = ref("audioContentIDRef", "ACO_1001");
    auto graph = defs + object("AO_1002", own + avs);
    auto avsdoc = [&](std::string cref, std::string pref) {
        return graph + content("ACO_1001", child + cref) + program("APR_1001", contentref + pref);
    };
    check(compile_xml(avsdoc("", ""), rows).items.front().gain == 1, "unreferenced AVS");
    for (const auto& [cref, pref] : {std::pair{ar, std::string{}}, std::pair{std::string{}, ar}}) {
        const auto active = compile_xml(avsdoc(cref, pref), rows).items.front();
        check(active.gain == .5 && active.objects.back().alternative == "AVS_1002_0001",
              "content or programme AVS replaces the object gain");
    }
    rejects(K::invalid, [&] { compile_xml(avsdoc(ar, ar), rows); });
    rejects(K::invalid, [&] { compile_xml(avsdoc(ar + ar, ""), rows); });
    rejects(K::invalid, [&] {
        compile_xml(graph + object("AO_1001", "") +
                        content("ACO_1001", ref("audioObjectIDRef", "AO_1001") + ar) +
                        program("APR_1001", contentref),
                    rows);
    });
    auto skipped = graph + object("AO_1001", own + ref("audioComplementaryObjectIDRef", "AO_1002")) +
                   content("ACO_1001", ref("audioObjectIDRef", "AO_1001") + child + ar) +
                   program("APR_1001", contentref);
    check(compile_xml(skipped, rows).items.size() == 1, "AVS on pruned complementary branch");
}
void alternative_values() {
    // An active alternativeValueSet replaces the values it states and inherits
    // the others; only the path whose programme or content activates it uses it.
    using K = BindingErrorKind;
    const auto child = ref("audioObjectIDRef", "AO_1002");
    const auto ar = ref("alternativeValueSetIDRef", "AVS_1002_0001");
    const auto doc = [&](std::string object_body, std::string set, std::string attrs = {}) {
        return defs + object("AO_1001", child + "<gain>0.5</gain>") +
               object("AO_1002", allocation({mono}, {u1}) + object_body +
                                     "<alternativeValueSet alternativeValueSetID='AVS_1002_0001'>" + set +
                                     "</alternativeValueSet>",
                      attrs) +
               content("ACO_1001", ref("audioObjectIDRef", "AO_1001") + ar) +
               content("ACO_1002", ref("audioObjectIDRef", "AO_1001")) +
               program("APR_1001", ref("audioContentIDRef", "ACO_1001") + ref("audioContentIDRef", "ACO_1002")) +
               program("APR_1002", ref("audioContentIDRef", "ACO_1001"));
    };
    auto p = compile_xml(doc("<gain>2</gain>", "<gain gainUnit='dB'>-6</gain>"), rows);
    check(p.items.size() == 2 && std::abs(p.items[0].gain - .5 * std::pow(10.0, -6.0 / 20)) < 1e-12 &&
              p.items[0].objects.back().alternative == "AVS_1002_0001" && p.items[1].gain == 1 &&
              p.items[1].objects.back().alternative.empty(),
          "AVS gain in dB on its content's path, the object's own elsewhere");
    p = compile_xml(doc("<gain>2</gain>", "<mute>1</mute><audioObjectLabel>Muted</audioObjectLabel>"), rows);
    check(p.items[0].gain == 0 && p.items[1].gain == 1, "AVS mute keeps the inherited gain elsewhere");
    p = compile_xml(doc("<mute>1</mute>", "<mute>0</mute>"), rows);
    check(p.items[0].gain == .5 && p.items[1].gain == 0, "AVS unmutes");
    p = compile_xml(doc("", "<positionOffset coordinate='azimuth'>0</positionOffset><headLocked>0</headLocked>"),
                    rows);
    check(p.items[0].gain == .5, "neutral AVS position offset and head lock");
    const std::string interaction = "<audioObjectInteraction onOffInteract='0' gainInteract='1'>"
                                    "<gainInteractionRange bound='max'>0.25</gainInteractionRange>"
                                    "</audioObjectInteraction>";
    p = compile_xml(doc("", "<gain>0.5</gain>" + interaction, " interact='1'"), rows);
    check(p.items[0].gain == .5 * .25, "AVS interaction clamps the AVS gain");
    for (const auto* at : {"min", "max"}) {
        std::string field = std::string("<gainInteractionRange bound='") + at + "'>";
        auto invalid = "<audioObjectInteraction onOffInteract='0' gainInteract='1'>" + field +
                       "0.25</gainInteractionRange>" + field + "4</gainInteractionRange></audioObjectInteraction>";
        rejects(K::invalid, [&] { compile_xml(doc("", invalid, "interact='1'"), rows, "APR_1002"); });
    }
    rejects(K::unsupported, [&] {
        compile_xml(doc("", "<audioObjectInteraction onOffInteract='0' gainInteract='1'>"
                            "<gainInteractionRange bound='max' gainUnits='dB'>6</gainInteractionRange>"
                            "</audioObjectInteraction>", "interact='1'"), rows, "APR_1002");
    });
    rejects(K::unsupported, [&] { compile_xml(doc("<gain>-1</gain>", "", "interact='1'"), rows); });
    const std::string spatial_defaults =
        "<headLocked>1</headLocked><positionOffset coordinate='azimuth'>15</positionOffset>"
        "<audioObjectInteraction onOffInteract='0' positionInteract='1'>"
        "<positionInteractionRange coordinate='azimuth' bound='min'>5</positionInteractionRange>"
        "<positionInteractionRange coordinate='azimuth' bound='max'>15</positionInteractionRange>"
        "</audioObjectInteraction>";
    const std::string neutral =
        "<headLocked>0</headLocked><positionOffset coordinate='azimuth'>0</positionOffset>";
    const auto shared = doc(spatial_defaults + "<mute>1</mute>", neutral + interaction +
                            "<gain>0.5</gain><mute>0</mute>", "interact='1'");
    p = compile_xml(shared, rows, "APR_1002");
    check(p.items.size() == 1 && p.items.front().gain == .5 * .25 &&
              p.items.front().objects.back().alternative == "AVS_1002_0001",
          "selected path replaces nonneutral object defaults before binding and applies parent gain once");
    const auto inherited = rejects(K::unsupported, [&] { compile_xml(shared, rows, "APR_1001"); });
    check(inherited.path.starts_with("APR_1001/ACO_1002/"), "shared object inherits its defaults on the other path");
    p = compile_xml(doc(spatial_defaults, neutral, "interact='1'"), rows, "APR_1002");
    check(p.items[0].offset.azimuth == 5, "inherited interaction limits the AVS offset");
    p = compile_xml(doc("<positionOffset coordinate='elevation'>10</positionOffset>", neutral), rows, "APR_1002");
    check(p.items[0].offset.elevation == 10, "AVS inherits undeclared axes");
    const auto reversed = doc(
        "<audioObjectInteraction onOffInteract='0' positionInteract='1'>"
        "<positionInteractionRange coordinate='azimuth' bound='min'>15</positionInteractionRange>"
        "<positionInteractionRange coordinate='azimuth' bound='max'>5</positionInteractionRange>"
        "</audioObjectInteraction>", interaction, "interact='1'");
    rejects(K::invalid, [&] { compile_xml(reversed, rows, "APR_1002"); });
    rejects(K::invalid, [&] { compile_xml(doc("", interaction), rows); });
    const std::string range = "<positionInteractionRange coordinate='azimuth' bound='min'>7</positionInteractionRange>";
    const auto avs_range = [&](std::string limits) {
        return compile_xml(doc("<positionOffset coordinate='azimuth'>-3</positionOffset>",
                               "<audioObjectInteraction onOffInteract='0' positionInteract='1'>" + limits +
                                   "</audioObjectInteraction>", "interact='1'"), rows);
    };
    p = avs_range(range + "<positionInteractionRange coordinate='azimuth' bound='max'>15</positionInteractionRange>");
    check(p.items[0].offset.azimuth == 7 && p.items[1].offset.azimuth == -3, "AVS limits the inherited offset");
    rejects(K::invalid, [&] { avs_range(range + range); });
    rejects(K::invalid, [&] {
        avs_range(range + "<positionInteractionRange coordinate='azimuth' bound='max'>4</positionInteractionRange>");
    });
    rejects(K::invalid, [&] { compile_xml(doc("", "<positionOffset coordinate='X'>NaN</positionOffset>"), rows); });
    rejects(K::invalid, [&] {
        compile_xml(doc("", "<audioObjectInteraction onOffInteract='0' positionInteract='2'/>", "interact='1'"), rows);
    });
    rejects(K::unsupported, [&] {
        avs_range("<positionInteractionRange coordinate='azimuth' bound='min' unit='rad'>"
                  "0.5</positionInteractionRange>");
    });
    p = compile_xml(doc("<positionOffset coordinate='azimuth'>15</positionOffset>",
                        "<ext:positionOffset xmlns:ext='urn:other' coordinate='azimuth'>30</ext:positionOffset>"),
                    rows);
    check(p.items[0].offset.azimuth == 15, "foreign AVS properties leave the object position intact");
    rejects(K::unsupported, [&] { compile_xml(doc("", "<headLocked>1</headLocked>"), rows); });
    rejects(K::unsupported, [&] { compile_xml(doc("", "<future/>"), rows); });
    rejects(K::invalid, [&] { compile_xml(doc("", "<gain>0.5</gain><gain>1</gain>"), rows); });
    rejects(K::invalid, [&] { compile_xml(doc("", "<mute>2</mute>"), rows); });
    rejects(K::invalid, [&] { compile_xml(doc("", "<gain gainUnit='bel'>1</gain>"), rows); });
}
void complementary_choice() {
    // Dialogue in three languages: AO_1001 by default, AO_1002 or AO_1003 on request.
    using K = BindingErrorKind;
    const auto dialogue = ref("audioObjectIDRef", "AO_1001") + ref("audioObjectIDRef", "AO_1002") +
                          ref("audioObjectIDRef", "AO_1003");
    const auto doc = defs +
                     object("AO_1001", allocation({mono}, {u1}) + ref("audioComplementaryObjectIDRef", "AO_1002") +
                                           ref("audioComplementaryObjectIDRef", "AO_1003")) +
                     object("AO_1002", allocation({mono}, {u2})) + object("AO_1003", allocation({mono}, {u3})) +
                     object("AO_1004", allocation({mono}, {u4})) + content("ACO_1001", dialogue) +
                     content("ACO_1002", ref("audioObjectIDRef", "AO_1004")) +
                     program("APR_1001", ref("audioContentIDRef", "ACO_1001")) +
                     program("APR_1002", ref("audioContentIDRef", "ACO_1002"));
    auto tracks = rows;
    tracks.push_back(row(u3, left, mono, 3, 7));
    tracks.push_back(row(u4, left, mono, 4, 8));
    const auto group = std::vector<std::string>{"AO_1001", "AO_1002", "AO_1003"};
    auto p = compile_xml(doc, tracks);
    check(p.items.size() == 1 && p.items[0].objects[0].id == "AO_1001" && p.complementary_groups.size() == 1 &&
              p.complementary_groups[0].members == group && p.complementary_groups[0].chosen == "AO_1001",
          "default member without a request");
    p = compile_xml(doc, tracks, {}, pcm, 1000000, {"AO_1003"});
    check(p.items.size() == 1 && p.items[0].objects[0].id == "AO_1003" && p.items[0].uid == u3 &&
              p.complementary_groups[0].chosen == "AO_1003",
          "requested member replaces the default");
    p = compile_xml(doc, tracks, {}, pcm, 1000000, {"AO_1001"});
    check(p.items[0].objects[0].id == "AO_1001", "requesting the default");
    check(compile_xml(doc, tracks, "APR_1002").complementary_groups.empty(), "groups the presentation reaches");
    auto e = rejects(K::invalid_request, [&] { compile_xml(doc, tracks, {}, pcm, 1000000, {"AO_1002", "AO_1003"}); });
    check(e.path == "AO_1003", "conflicting choices name the second " + e.path);
    rejects(K::invalid_request, [&] { compile_xml(doc, tracks, {}, pcm, 1000000, {"AO_1004"}); });
    rejects(K::invalid_request, [&] { compile_xml(doc, tracks, {}, pcm, 1000000, {"dialogue"}); });
    rejects(K::invalid_request, [&] { compile_xml(doc, tracks, "APR_1002", pcm, 1000000, {"AO_1002"}); });
    // An AVS on the chosen member is active; one on a pruned member is inert.
    const auto with_avs =
        defs +
        object("AO_1001", allocation({mono}, {u1}) + ref("audioComplementaryObjectIDRef", "AO_1003")) +
        object("AO_1003", allocation({mono}, {u3}) +
                              "<alternativeValueSet alternativeValueSetID='AVS_1003_0001'><gain>0.25</gain>"
                              "</alternativeValueSet>") +
        content("ACO_1001", ref("audioObjectIDRef", "AO_1001") + ref("audioObjectIDRef", "AO_1003") +
                                ref("alternativeValueSetIDRef", "AVS_1003_0001")) +
        program("APR_1001", ref("audioContentIDRef", "ACO_1001"));
    check(compile_xml(with_avs, tracks).items[0].gain == 1, "AVS of a pruned member");
    p = compile_xml(with_avs, tracks, {}, pcm, 1000000, {"AO_1003"});
    check(p.items[0].gain == .25 && p.items[0].objects[0].alternative == "AVS_1003_0001", "AVS of the chosen member");
}
void routing_and_work() {
    using K = BindingErrorKind;
    auto common = object("AO_1001", allocation({"AP_00010001", "AP_00010001"}, {u1, u2}));
    std::vector<ChnaEntry> tracks{{1, u1, "AT_00010003_01", "AP_00010001", 4},
                                  {1, u2, "AC_00010003_00", "AP_00010001", 8}};
    auto a = compile_xml(common, tracks);
    std::reverse(tracks.begin(), tracks.end());
    tracks[0].row = 0;
    tracks[1].row = 1;
    auto b = compile_xml(object("AO_1001", allocation({"AP_00010001", "AP_00010001"}, {u2, u1})), tracks);
    check(a.channels.size() == 1 && a.channels[0].id == "AC_00010003" && a.items[0].track->row == 4 &&
              b.items[0].track->row == 1 && a.items[0].common_pack_id == "AP_00010001",
          "CHNA, common speaker and row provenance");
    for (std::size_t i = 0; i < 2; ++i)
        check(a.items[i].element == b.items[i].element && a.items[i].signal == b.items[i].signal &&
                  a.items[i].uid == b.items[i].uid && a.items[i].signal == ooa::SignalId(1),
              "swapped UID/rows with shared track");
    check(a.items[0].element != a.items[1].element, "shared track distinct elements");
    auto uid = "<audioTrackUID UID='ATU_00000001' sampleRate='44100' bitDepth='16'/>";
    auto mismatch = rejects(K::invalid, [&] { compile_xml(common + uid, tracks); });
    check(mismatch.where.chna_row == 1, "UID/PCM mismatch location");
    tracks.front().track_index = 9;
    rejects(K::invalid, [&] { compile_xml(common, tracks); });
    const auto missing = rejects(K::missing_track, [&] {
        compile_xml(defs + object("AO_1001", allocation({mono}, {u1})) +
                    "<audioTrackUID UID='ATU_00000001'/>");
    });
    check(missing.path == "AO_1001/ATU_00000001" && !missing.where.chna_row, "unmapped object UID");

    // Two authored AS definitions claim the same AT. libadm's reciprocal setter
    // updates its existing backlink, while the source retains both origins.
    std::string at = "AT_00031001_01", as = "AS_00031001";
    auto at_xml = "<audioTrackFormat audioTrackFormatID='" + at +
                  "' audioTrackFormatName='T' formatLabel='0001'>" + ref("audioStreamFormatIDRef", as) +
                  "</audioTrackFormat>";
    auto stream = [&](std::string id, std::string ac) {
        return "<audioStreamFormat audioStreamFormatID='" + id +
               "' audioStreamFormatName='S' formatLabel='0001'>" + ref("audioChannelFormatIDRef", ac) +
               ref("audioTrackFormatIDRef", at) + "</audioStreamFormat>";
    };
    auto chain = defs + object("AO_1001", allocation({mono}, {u1})) + at_xml + stream(as, left);
    auto classic_tracks = std::vector<ChnaEntry>{{1, u1, at, mono, 0}};
    check(compile_xml(chain, classic_tracks).channels.at(0).id == left, "authored PCM stream chain");
    auto stream_error =
        rejects(K::invalid, [&] { compile_xml(chain + stream("AS_00031002", right), classic_tracks); });
    check(stream_error.path.ends_with(at) && stream_error.where.line, "conflicting authored stream claims");
    for (const std::string bad_id : {"AT_00031002_01", "AT_00011001_01", "AT_00031001_00", "AT_00031001_02"}) {
        auto bad_chain = chain;
        for (auto pos = bad_chain.find(at); pos != std::string::npos; pos = bad_chain.find(at, pos + bad_id.size()))
            bad_chain.replace(pos, at.size(), bad_id);
        auto bad_rows = classic_tracks;
        bad_rows.front().track_ref = bad_id;
        auto error = rejects(K::invalid, [&] { compile_xml(bad_chain, bad_rows); });
        check(error.where.line && error.path.ends_with("/" + bad_id + "/" + as),
              "selected PCM enforces encoded stream identity and first track counter");
    }
    const auto extra_track = "<audioTrackFormat audioTrackFormatID='AT_00031001_02' audioTrackFormatName='T2' "
                             "formatLabel='0001'>" + ref("audioStreamFormatIDRef", as) + "</audioTrackFormat>";
    auto multiple = rejects(K::invalid, [&] { compile_xml(chain + extra_track, classic_tracks); });
    check(multiple.where.line && multiple.path.ends_with(at + "/" + as), "PCM stream has a single track format");

    auto root = std::string("AP_00031004");
    auto member = ref("audioPackFormatIDRef", mono);
    auto graph = [&](std::string body) {
        return defs + pack(root, body) + object("AO_1001", allocation({root}, {u1, u2}));
    };
    rejects(K::invalid, [&] { compile_xml(graph(member + member), rows); });
    rejects(K::invalid, [&] { compile_xml(graph(member + ref("audioPackFormatIDRef", nested)), rows); });
    rejects(K::invalid, [&] { compile_xml(graph(member + ref("audioChannelFormatIDRef", left)), rows); });
    rejects(K::invalid, [&] { compile_xml(graph(ref("audioPackFormatIDRef", "AP_00010001")), rows); });
    auto share =
        compile_xml(defs + pack(root, member) + object("AO_1001", allocation({mono, root}, {u1, zero})),
                    {row(u1, left, root, 1, 0)});
    check(share.items.size() == 2 && !share.items[0].uid && share.items[1].uid == u1,
          "different roots share a channel");
    auto mute = compile_xml(defs + object("AO_1001", allocation({mono, mono, mono}, {zero, zero, zero})));
    check(mute.items.size() == 3 && mute.items[2].pack_instance == 2 &&
              mute.items[2].element != mute.items[1].element,
          "all silent repeated instances");
    auto repeat = compile_xml(defs + object("AO_1001", allocation({mono, mono}, {u1, u1})), rows);
    check(repeat.items.size() == 2 && repeat.items[0].uid == repeat.items[1].uid,
          "same UID occurrence multiplicity");
    auto uncontrolled =
        defs + pack(root, member + "<unimplemented/>") + object("AO_1001", allocation({root}, {u1}));
    auto pk = rejects(K::unsupported, [&] { compile_xml(uncontrolled, rows); });
    check(pk.path.find(root) != std::string::npos && pk.where.line, "selected pack diagnostic");

    std::vector<ChnaEntry> many_tracks;
    std::vector<std::string> pack_refs, uid_refs;
    for (unsigned i = 1; i <= 128; ++i) {
        std::ostringstream uid;
        uid << "ATU_" << std::setfill('0') << std::setw(8) << std::hex << i;
        many_tracks.push_back(row(uid.str(), left, mono, 1, i - 1));
        pack_refs.push_back(mono);
        uid_refs.push_back(uid.str());
    }
    auto many_source = defs + object("AO_1001", allocation(pack_refs, uid_refs));
    auto many = compile_xml(many_source, many_tracks, {}, pcm, 5000);
    check(many.items.size() == 128 && many.work < 5000, "128 interchangeable mono roots");
    auto constrained =
        rejects(K::resource_limit, [&] { compile_xml(many_source, many_tracks, {}, pcm, many.work - 1); });
    check(!constrained.path.empty(), "budget diagnostic");
    check(compile_xml(many_source, many_tracks, {}, pcm, many.work).work == many.work,
          "exact charged-work limit");
    std::cout << "128 mono instances: " << many.work << " work units\n";
}
void matrix_cascade() {
    using K = BindingErrorKind;
    const std::string enc = "AP_00021001", dec = "AP_00021002", centre = "AC_00010003";
    const std::string used = "AC_00021001", other = "AC_00021002", out = "AC_00021003";
    auto matrix_row = [](const std::string& id, const std::string& blocks) {
        return "<audioChannelFormat audioChannelFormatID='" + id + "' audioChannelFormatName='Row'>" +
               blocks + "</audioChannelFormat>";
    };
    auto block = [](const std::string& terms, std::string attributes = {}, std::string fields = {}) {
        return "<audioBlockFormat " + attributes + ">" + fields + "<matrix>" + terms +
               "</matrix></audioBlockFormat>";
    };
    const auto encoder = pack(enc, ref("inputPackFormatIDRef", "AP_00010001") +
                                       ref("audioChannelFormatIDRef", other) +
                                       ref("audioChannelFormatIDRef", used));
    const auto decoder = pack(dec, ref("encodePackFormatIDRef", enc) +
                                       ref("outputPackFormatIDRef", "AP_00010001") +
                                       ref("audioChannelFormatIDRef", out));
    auto chain = [&](const std::string& blocks, const std::string& encoded) {
        return encoder + decoder + matrix_row(other, block(ref("coefficient", centre))) + matrix_row(used, blocks) +
               matrix_row(out, block(encoded, {}, ref("outputChannelFormatIDRef", centre))) +
               object("AO_1001", allocation({dec}, {u1}));
    };
    const auto scene = [&](const std::string& raw, const std::string& encoded) {
        return chain(block(raw), encoded);
    };
    const auto tracks = std::vector{row(u1, centre, enc, 4, 2)};
    auto tap = [](const std::string& channel, const std::string& attributes) {
        return "<coefficient " + attributes + ">" + channel + "</coefficient>";
    };
    // Two paths use the same bus. Its sibling is present in the encoder only.
    const auto pair = scene(tap(centre, "gain='-0.5' delay='0.03125'"),
                            tap(used, "gain='0.5' delay='0.03125'") + tap(used, "delay='0.125'"));
    const auto bound = compile_xml(pair, tracks);
    const auto& terms = bound.items.at(0).matrix_terms;
    check(terms.size() == 2 && terms[0].channel_id == centre && terms[0].uid == u1 &&
              terms[0].encoding.value().channel_id == used && terms[1].encoding.value().decode_term_index == 1 &&
              terms[0].delay_samples == 2 && terms[1].delay_samples == 7 &&
              terms[0].gain == -.25 && terms[1].gain == -.5,
          "a repeated encoding bus keeps each tap and each stage rounds its own delay");
    rejects(K::unsupported, [&] {
        compile_xml(pair + object("AO_1002", allocation({enc}, {u1})), tracks);
    });
    rejects(K::unsupported, [&] {
        const auto second =
            pack("AP_00021003", ref("inputPackFormatIDRef", "AP_00010001") +
                                    ref("decodePackFormatIDRef", dec) + ref("audioChannelFormatIDRef", used));
        compile_xml(pair + second, tracks);
    });

    // Each independent delay fits the sample counter. Their sum exceeds it.
    auto overflow = scene(tap(centre, "delay='2e17'"), tap(used, "delay='2e17'"));
    rejects(K::resource_limit, [&] { compile_xml(overflow, tracks); });
    auto gain = scene(tap(centre, "gain='1e200'"), tap(used, "gain='1e200'"));
    rejects(K::invalid, [&] { compile_xml(gain, tracks); });
    // Two short rows can produce a quadratic number of contributions.
    std::string raw, encoded;
    for (int i = 0; i < 64; ++i) {
        auto delay = "delay='" + std::to_string(i) + "'";
        raw += tap(centre, delay);
        encoded += tap(used, delay);
    }
    auto expanded = scene(raw, encoded);
    const auto full = compile_xml(expanded, tracks);
    check(full.items[0].matrix_terms.size() == 4096, "all cascaded delay taps");
    rejects(K::resource_limit, [&] { compile_xml(expanded, tracks, {}, pcm, 4095); });
    check(compile_xml(expanded, tracks, {}, pcm, full.work).work == full.work,
          "exact matrix expansion budget");

    const std::string first = "rtime='00:00:00.00000S96000' duration='00:00:00.00003S96000'";
    const std::string next = "rtime='00:00:00.00003S96000' duration='00:00:00.00010S96000'";
    const auto a = block(tap(centre, "gain='-0.5' delay='0.03125'"), first, "<gain>0.25</gain>");
    const auto b = block(tap(centre, "gain='1.5' delay='0.125'"), next,
                         "<gain>2</gain><jumpPosition interpolationLength='5S96000'>1</jumpPosition>");
    const auto via = tap(used, "gain='0.5' delay='0.03125'") + tap(other, "gain='-1'") + tap(used, "delay='0.125'");
    const auto timed = compile_xml(chain(a + b, via), tracks);
    const auto& mixed = timed.items.at(0);
    const auto& buses = mixed.matrix_buses;
    const auto& decode = mixed.matrix_terms;
    check(buses.size() == 2 && decode.size() == 3 && decode[0].bus_index == 0 &&
              decode[1].bus_index == 1 && decode[2].bus_index == 0 && !decode[0].physical_track &&
              !decode[0].encoding && decode[0].gain == .5 && decode[0].delay_samples == 1 &&
              decode[2].delay_samples == 6,
          "decode taps share a bus and keep separate gains and delays");
    const auto& taps = buses[0].matrix_terms;
    check(buses[0].channel_id == used && taps.size() == 2 && taps[0].uid == u1 &&
              taps[1].physical_track == 4 && taps[1].chna_row == 2 && taps[0].delay_samples == 1 &&
              taps[1].delay_samples == 6 && taps[1].start_coefficient_gain == -.5 &&
              taps[1].coefficient_gain == 1.5 && taps[1].gain == 3 && buses[1].channel_id == other &&
              buses[1].matrix_terms.at(0).uid == u1,
          "only the encoder terms bind to PCM in a mixed static and timed pack");
    const auto& times = timed.matrix_timing.at({used, std::nullopt});
    check(timed.matrix_timing.size() == 1 && times.size() == 2 && times[1].start_gain == .25 &&
              times[1].gain == 2 && times[1].interpolation == ExactSeconds(5, 96000) &&
              mixed.matrix_end == ExactSeconds(13, 96000),
          "independent encoder row ramp and authored end under an untimed decoder");

    // The overflow occurs on the second block and only on the repeated tap.
    rejects(K::resource_limit, [&] {
        compile_xml(chain(a + block(tap(centre, "delay='2e17'"), next),
                          ref("coefficient", used) + tap(used, "delay='2e17'")), tracks);
    });
    // Each tap can select a different source instant. Charge the active
    // fan-out even though only one physical copy of the bus is stored.
    const auto fan_out = chain(block(raw, first), encoded);
    const auto shared = compile_xml(fan_out, tracks);
    check(shared.items[0].matrix_buses.size() == 1 && shared.items[0].matrix_terms.size() == 64 &&
              shared.items[0].matrix_buses[0].matrix_terms.size() == 64,
          "timed encoder storage follows the authored graph");
    rejects(K::resource_limit, [&] { compile_xml(fan_out, tracks, {}, pcm, 4095); });
}
void pruned_selection_work() {
    const auto content_ref = ref("audioContentIDRef", "ACO_1001");
    const auto member = ref("audioObjectIDRef", "AO_1002");
    const auto groups =
        object("AO_1001", ref("audioComplementaryObjectIDRef", "AO_1002")) + object("AO_1002", "");
    auto fixture = [&](unsigned uses) {
        std::string refs;
        for (unsigned i = 0; i < uses; ++i)
            refs += content_ref;
        return groups + program("APR_1001", refs) + content("ACO_1001", member + member);
    };
    auto twice = fixture(2);
    auto result = compile_xml(twice);
    check(result.items.empty() && result.work >= 6,
          "each content occurrence and pruned object visit is charged");
    auto insufficient =
        rejects(BindingErrorKind::resource_limit, [&] { compile_xml(twice, {}, {}, pcm, result.work - 1); });
    check(insufficient.where.line == 1 && compile_xml(twice, {}, {}, pcm, result.work).items.empty(),
          "pruned paths exact budget");
    // An additional occurrence traverses the content and both discarded children.
    check(compile_xml(fixture(3)).work >= result.work + 3, "repeated content accounts for its pruned fanout");
    std::cout << "Two content occurrences, four pruned object visits: " << result.work << " work units\n";
}

void carrier_version() {
    using K = BindingErrorKind;
    const std::string cp = "AP_00010001", ch = "AC_00010003", at = "AT_00010003_01";
    auto ao = object("AO_1001", allocation({cp}, {u1}));
    auto labels =
        "<tagList><tagGroup><tag>Speech</tag>" + ref("audioObjectIDRef", "AO_1001") + "</tagGroup></tagList>";
    auto authored = "<audioTrackUID UID='" + u1 + "'>\n" + ref("audioChannelFormatIDRef", ch) +
                    ref("audioPackFormatIDRef", cp) + "</audioTrackUID>";
    ChnaEntry direct{1, u1, ch + "_00", cp, 7}, classic{1, u1, at, cp, 8};
    auto compile = [&](std::string body, std::optional<unsigned> version, std::vector<ChnaEntry> rows) {
        auto attr = version ? " version='ITU-R_BS.2076-" + std::to_string(*version) + "'" : "";
        auto parsed = std::make_shared<const ParsedDocument>(parse_document(
            "<audioFormatExtended" + attr + ">" + body + "</audioFormatExtended>", rows, xml_limits));
        return compile_presentation(std::move(parsed), pcm, {}, {100000});
    };
    for (auto v : {std::optional<unsigned>{}, std::optional<unsigned>{0}, std::optional<unsigned>{1}}) {
        auto error = rejects(K::invalid, [&] { compile(ao, v, {direct}); });
        check(error.path.ends_with(u1) && error.where.chna_row == 7, "selected pre-2076-2 CHNA direct AC");
        try {
            compile(ao + authored, v, {direct});
            throw std::runtime_error("pre-2076-2 authored direct AC accepted");
        } catch (const XmlError& e) {
            check(e.kind == XmlErrorKind::invalid && e.where.line == 2,
                  "pre-2076-2 authored direct AC reports its XML source");
        }
        auto old = compile(ao, v, {classic, {2, u2, ch + "_00", cp, 9}});
        check(old.items.size() == 1 && old.items.front().uid == u1 && old.channels.front().id == ch,
              "old AXML selects classic track with an unrelated direct UID");
    }
    for (unsigned v : {2u, 3u})
        for (bool from_xml : {false, true}) {
            auto supported = compile(ao + (from_xml ? authored : "") + (v == 3 ? labels : ""), v, {direct});
            check(supported.items.size() == 1 && supported.items.front().uid == u1 &&
                      supported.channels.front().id == ch && supported.items.front().track->row == 7,
                  "selected direct AC and descriptive tagList");
        }
    auto inferred = rejects(K::invalid, [&] { compile("", 1, {direct}); });
    check(inferred.where.chna_row == 7 && inferred.path.ends_with(u1),
          "pack inference with authored AXML keeps the declared version");
    auto raw = compile_xml("", {direct});
    check(raw.items.size() == 1 && raw.items.front().uid == u1 && raw.channels.front().id == ch,
          "CHNA-only direct reference has no authored AXML version");
}
void time_bounds() {
    using K = BindingErrorKind;
    auto c = ref("audioContentIDRef", "ACO_1001"), o = ref("audioObjectIDRef", "AO_1001");
    auto content_xml = content("ACO_1001", o);
    auto own = allocation({mono}, {u1});
    auto time = [](int samples) {
        std::ostringstream t;
        t << "00:00:00." << std::setw(5) << std::setfill('0') << samples << "S48000";
        return t.str();
    };
    auto attrs = [&](int start, int duration) {
        return "start='" + time(start) + "'" +
               (duration < 0 ? std::string{} : " duration='" + time(duration) + "'");
    };
    auto programme = [&](int start, int end) {
        return program("APR_1001", c,
                       "start='" + time(start) + "'" +
                           (end < 0 ? std::string{} : " end='" + time(end) + "'"));
    };
    auto nested_doc = [&](int start, int duration, int parent_duration = 7) {
        return defs + programme(5, 17) + content_xml +
               object("AO_1001", ref("audioObjectIDRef", "AO_1002"), attrs(2, parent_duration)) +
               object("AO_1002", own, attrs(start, duration));
    };
    auto p = compile_xml(nested_doc(3, 5), rows);
    auto& item = p.items.at(0);
    check(p.declared_duration == ExactSeconds(12, 48000) && p.declared_frames == 12 &&
              p.source.frame_count == 8 && p.readable_frames == 8 && item.start == ExactSeconds(3, 48000) &&
              item.duration == ExactSeconds(5, 48000) && item.ancestors.size() == 1 &&
              item.ancestors[0].end == ExactSeconds(9, 48000) && !p.implicit_containment,
          "declared/readable and authored containment");
    rejects(K::invalid, [&] { compile_xml(nested_doc(3, 7), rows); });
    rejects(K::invalid, [&] { compile_xml(nested_doc(1, 2), rows); });
    rejects(K::invalid, [&] { compile_xml(nested_doc(10, -1), rows); });
    auto implicit = compile_xml(nested_doc(3, -1), rows);
    check(!implicit.items[0].duration && implicit.implicit_containment &&
              implicit.implicit_containment->kind == K::unsupported &&
              implicit.implicit_containment->path.ends_with("AO_1002"),
          "deferred implicit containment preserves authored open bound");
    check(!compile_xml(nested_doc(3, -1, 16), rows).implicit_containment, "implicit duration fits ancestor");
    auto late = compile_xml(nested_doc(5, -1, -1), rows);
    check(!late.implicit_containment && late.items[0].ancestors.empty(), "late start with open ancestors");
    auto group = defs + programme(0, 12) + content_xml +
                 object("AO_1001", ref("audioObjectIDRef", "AO_1002"), attrs(2, 7)) +
                 object("AO_1002", ref("audioObjectIDRef", "AO_1003"), attrs(3, -1)) +
                 object("AO_1003", own, attrs(4, 6));
    rejects(K::invalid, [&] { compile_xml(group, rows); });
    auto single = content_xml + defs + object("AO_1001", own);
    check(compile_xml(single + programme(3, -1), rows).readable_frames == 8 &&
              !compile_xml(single + programme(3, -1), rows).declared_duration,
          "nonzero programme start and absent end");
    check(compile_xml(single + programme(3, 3), rows).readable_frames == 0, "empty programme");
    rejects(K::invalid, [&] { compile_xml(single + programme(3, 2), rows); });
    for (auto [end, expected] : std::vector<std::pair<std::string, unsigned>>{
             {"00:00:00.00013S96000", 7}, {"00:00:00.000033S192000", 9}, {"00:00:00.00008S48000", 8}}) {
        auto fraction = compile_xml(single + program("APR_1001", c, "end='" + end + "'"), rows);
        check(fraction.declared_frames == expected && fraction.readable_frames == std::min(8u, expected),
              "fractional EOF");
    }
}
} // namespace
int main() {
    try {
        allocation_vectors();
        numeric_attributes();
        selection();
        processing();
        alternative_values();
        complementary_choice();
        routing_and_work();
        matrix_cascade();
        pruned_selection_work();
        carrier_version();
        time_bounds();
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
    std::cout << "34 EAR permutations; maximum successful presentation work " << largest << "\n";
}
