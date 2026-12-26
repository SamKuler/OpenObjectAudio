// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>
#include <ooa/mpegh_stream.hpp>
#include "../src/ac4/frame_clock.hpp"

#include <iostream>

namespace ooa::streams {

inline void list(const auto& values, auto emit) {
    std::cout << '[';
    bool first = true;
    for (const auto& value : values) {
        if (!first) std::cout << ',';
        emit(value);
        first = false;
    }
    std::cout << ']';
}

inline void numbers(const auto& values) {
    list(values, [](auto n) { std::cout << n; });
}

template<class T>
void field(std::string_view name, const std::optional<T>& value) {
    if (value) std::cout << ",\"" << name << "\":" << *value;
}

inline unsigned ac4_header(const Ac4Frame& f, ac4::FrameClock& clock) {
    const auto interval = clock.advance(f);
    std::cout << R"(,"version":)" << f.bitstream_version << R"(,"sequence":)" << f.sequence_counter
              << R"(,"sample_rate":)" << f.sample_rate << R"(,"rate_num":)" << f.frame_rate_num
              << R"(,"rate_den":)" << f.frame_rate_den << R"(,"presentations":)" << f.presentations
              << R"(,"crc":)" << f.crc_present << R"(,"base_samples":)" << interval.samples
              << R"(,"resampler_phase":)" << interval.phase;
    return interval.samples;
}

inline void directory(const Ac4Inspection& info, const std::vector<Ac4Assembled>& completed) {
    std::cout << R"(,"toc_bytes":)" << info.toc_bytes << R"(,"payload_base":)" << info.frame.payload_base
              << R"(,"iframe_global":)" << info.frame.iframe_global << R"(,"programs":)";
    list(info.programs, [](const auto& p) {
        std::cout << R"({"version":)" << p.version << R"(,"enabled":)" << p.enabled
                  << R"(,"pre_virtualized":)" << p.pre_virtualized << R"(,"rate_factor":)" << p.rate_factor
                  << R"(,"rate_fraction":)" << p.rate_fraction;
        field("id", p.id);
        field("config", p.config);
        field("md_compat", p.md_compat);
        std::cout << R"(,"multi_pid":)" << p.multi_pid << R"(,"alternative":)" << p.alternative;
        field("presentation_substream", p.presentation_substream);
        if (p.presentation_substream) std::cout << R"(,"independent":)" << p.independent;
        std::cout << R"(,"groups":)";
        numbers(p.groups);
        std::cout << R"(,"emdf_substreams":)";
        numbers(p.emdf_substreams);
        std::cout << '}';
    });
    std::cout << R"(,"groups":)";
    list(info.groups, [](const auto& g) {
        std::cout << R"({"audio":)";
        list(g.audio, [](const auto& a) {
            std::cout << R"({"sample_rate":)" << a.sample_rate << R"(,"substream_version":)" << a.substream_version
                      << R"(,"independent_mask":)" << a.independent_mask << R"(,"ajoc":)" << a.ajoc;
            field("substream_index", a.substream_index);
            field("hsf_substream", a.hsf_substream);
            if (a.channel_mode) {
                field("channel_mode", a.channel_mode);
                std::cout << R"(,"channel_count":)" << a.channel_count
                          << R"(,"original_channel_count":)" << a.original_channel_count;
            } else {
                std::cout << R"(,"object_count":)" << a.object_count << R"(,"lfe":)" << a.lfe;
                if (a.ajoc) std::cout << R"(,"ajoc_downmix_count":)" << a.ajoc_downmix_count
                                      << R"(,"ajoc_static_downmix":)" << a.ajoc_static_downmix;
                else std::cout << R"(,"dynamic_objects":)" << a.dynamic_objects;
            }
            std::cout << '}';
        });
        field("oamd_substream", g.oamd_substream);
        if (g.oamd_substream) std::cout << R"(,"oamd_independent":)" << g.oamd_independent;
        field("content_classifier", g.content_classifier);
        std::cout << '}';
    });
    std::cout << R"(,"substreams":)";
    list(info.substreams, [](const auto& sub) {
        std::cout << R"({"byte_offset":)" << sub.byte_offset << R"(,"byte_count":)" << sub.byte_count
                  << R"(,"size_present":)" << sub.size_present;
        field("audio_offset", sub.audio_offset);
        field("audio_bytes", sub.audio_bytes);
        std::cout << '}';
    });
    if (completed.empty()) return;
    std::cout << R"(,"assembled":)";
    list(completed, [](const auto& unit) {
        std::cout << R"({"substream_index":)" << unit.substream_index << R"(,"rate_fraction":)" << unit.rate_fraction
                  << R"(,"byte_count":)" << unit.bytes.size() << R"(,"audio_offset":)" << unit.audio_offset
                  << R"(,"audio_bytes":)" << unit.audio_bytes << R"(,"fragments":)";
        list(unit.fragments, [](const auto& part) {
            std::cout << R"({"sequence":)" << part.sequence << R"(,"frame_offset":)" << part.frame_offset
                      << R"(,"byte_offset":)" << part.byte_offset << R"(,"byte_count":)" << part.byte_count << '}';
        });
        std::cout << '}';
    });
}

inline void layout(const MpeghLayout& l) {
    std::cout << R"({"type":)" << l.type << R"(,"speaker_count":)" << l.speaker_count;
    field("cicp", l.cicp);
    if (!l.speakers.empty()) {
        std::cout << R"(,"speakers":)";
        numbers(l.speakers);
    }
    if (!l.positions.empty()) {
        std::cout << R"(,"positions":)";
        list(l.positions, [](const auto& p) {
            std::cout << R"({"symmetric":)" << p.symmetric;
            if (p.cicp) field("cicp", p.cicp);
            else std::cout << R"(,"azimuth":)" << p.azimuth << R"(,"elevation":)" << p.elevation << R"(,"lfe":)" << p.lfe;
            std::cout << '}';
        });
    }
    std::cout << '}';
}

inline void condition(const MpeghCondition& c) {
    std::cout << R"({"reference_id":)" << c.reference_id << R"(,"on":)" << c.on;
    if (c.switch_group) std::cout << R"(,"switch_group":true)";
    if (c.on) {
        std::cout << R"(,"disable_gain":)" << c.disable_gain << R"(,"disable_position":)" << c.disable_position;
        field("gain", c.gain);
        field("position", c.position);
    }
    std::cout << '}';
}

inline void scene(const MpeghScene& s) {
    std::cout << R"(,"scene":{"main_stream":)" << s.main_stream << R"(,"element_offset":)" << s.element_offset
              << R"(,"max_element_id":)" << s.max_element_id;
    field("id", s.id);
    std::cout << R"(,"groups":)";
    list(s.groups, [](const auto& g) {
        std::cout << R"({"id":)" << g.id << R"(,"allow_on_off":)" << g.allow_on_off << R"(,"default_on":)" << g.default_on
                  << R"(,"allow_position":)" << g.allow_position << R"(,"allow_gain":)" << g.allow_gain;
        if (g.allow_position) std::cout << R"(,"position_limits":)" << g.position_limits;
        if (g.allow_gain) std::cout << R"(,"gain_limits":)" << g.gain_limits;
        std::cout << R"(,"members":)";
        numbers(g.members);
        std::cout << '}';
    });
    std::cout << R"(,"switch_groups":)";
    list(s.switch_groups, [](const auto& g) {
        std::cout << R"({"id":)" << g.id << R"(,"default_group":)" << g.default_group
                  << R"(,"allow_on_off":)" << g.allow_on_off << R"(,"default_on":)" << g.default_on << R"(,"members":)";
        numbers(g.members);
        std::cout << '}';
    });
    std::cout << R"(,"presets":)";
    list(s.presets, [](const auto& p) {
        std::cout << R"({"id":)" << p.id << R"(,"kind":)" << p.kind << R"(,"conditions":)";
        list(p.conditions, condition);
        if (!p.downmixes.empty()) {
            std::cout << R"(,"downmixes":)";
            list(p.downmixes, [](const auto& mix) {
                std::cout << R"({"id":)" << mix.id << R"(,"conditions":)";
                list(mix.conditions, condition);
                std::cout << '}';
            });
        }
        std::cout << '}';
    });
    std::cout << R"(,"data_types":)";
    numbers(s.data_types);
    std::cout << '}';
}

inline void metadata(const std::optional<MpeghMetadataResult>& result) {
    if (!result) return;
    std::cout << R"(,"metadata_au":)" << result->au << R"(,"metadata_fragments":)";
    list(result->fragments, [](const auto& part) {
        std::cout << R"({"type":)" << part.type << R"(,"index":)" << part.index
                  << R"(,"bit_offset":)" << part.bit_offset << R"(,"bytes":)" << part.bytes
                  << R"(,"start":)" << part.start << R"(,"end":)" << part.end << '}';
    });
    std::cout << R"(,"metadata_payloads":)";
    list(result->payloads, [](const auto& block) {
        std::cout << R"({"type":)" << block.type << R"(,"index":)" << block.index
                  << R"(,"first_au":)" << block.first_au << R"(,"last_au":)" << block.last_au
                  << R"(,"segments":)" << block.segments << R"(,"hex":")";
        constexpr char digits[] = "0123456789abcdef";
        for (const auto byte : block.bytes) std::cout << digits[byte >> 4] << digits[byte & 15];
        std::cout << R"("})";
    });
}

inline void describe(const MpeghEvent& e, bool frame) {
    if (frame) std::cout << R"(,"independent":)" << e.independent;
    if (const auto& t = e.timing)
        std::cout << R"(,"timing":{"sample_rate":)" << t->sample_rate << R"(,"frame_samples":)" << t->frame_samples
                  << R"(,"first_sample":)" << t->first_sample << R"(,"samples":)" << t->samples << '}';
    if (const auto& roll = e.preroll) {
        std::cout << R"(,"preroll":{"config_bit_offset":)" << roll->config_bit_offset
                  << R"(,"config_bytes":)" << roll->config_bytes << R"(,"apply_crossfade":)" << roll->apply_crossfade
                  << R"(,"frames":)";
        list(roll->frames, [](const auto& frame) {
            std::cout << R"({"bit_offset":)" << frame.bit_offset << R"(,"bytes":)" << frame.bytes
                      << R"(,"independent":)" << frame.independent << '}';
        });
        std::cout << '}';
    }
    field("scene_offset", e.scene_offset);
    if (e.config) {
        const auto& c = *e.config;
        std::cout << R"(,"config":{"profile_level":)" << c.profile_level << R"(,"sample_rate":)" << c.sample_rate
                  << R"(,"frame_length_index":)" << c.frame_length_index << R"(,"elements":)" << c.elements
                  << R"(,"receiver_delay_compensation":)" << c.receiver_delay_compensation << R"(,"reference_layout":)";
        layout(c.reference_layout);
        std::cout << R"(,"groups":)";
        list(c.groups, [](const auto& g) {
            std::cout << R"({"type":)" << g.type << R"(,"signals":)" << g.signals;
            if (g.layout) {
                std::cout << R"(,"layout":)";
                layout(*g.layout);
            }
            std::cout << '}';
        });
        std::cout << R"(,"element_extensions":)";
        numbers(c.element_extensions);
        std::cout << R"(,"config_extensions":)";
        numbers(c.config_extensions);
        std::cout << '}';
    }
    if (e.scene) scene(*e.scene);
    if (const auto& t = e.truncation)
        std::cout << R"(,"truncation":{"active":)" << t->active << R"(,"from_begin":)" << t->from_begin
                  << R"(,"samples":)" << t->samples << '}';
}

inline void describe(const MhasPacket& packet, const MpeghEvent& e) {
    if (packet.type == 1 || packet.type == 2 || packet.type == 3 || (packet.type == 17 && packet.label <= 2048))
        std::cout << R"(,"config_offset":)" << e.config_offset;
    describe(e, packet.type == 2);
}

} // namespace ooa::streams
