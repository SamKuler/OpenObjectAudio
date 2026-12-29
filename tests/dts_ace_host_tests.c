// SPDX-License-Identifier: Apache-2.0
// C11 client. The reference PCM uses coded order even for the external-map cases.
#include <ooa/ooa.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

enum { samples = 1024, max_units = 256 };
enum { ace_legacy_size = offsetof(ooa_dts_ace_info, max_deficit_bits) + sizeof(uint32_t) };
#if OOA_ABI_MINOR >= 98
_Static_assert(OOA_DTS_ACE_ENVELOPE_V1 == 4096u, "ABI 1.98 ACE envelope flag");
_Static_assert(offsetof(ooa_dts_ace_info, spectral_profile) == ace_legacy_size, "ABI 1.97 ACE prefix");
#endif
static ooa_api_v1 api;
static uint32_t channels, rate, units, offsets[max_units + 1];
static int static_ld, split_pair, object_gain, rem;
static uint8_t bytes[2048 * max_units];
static float* reference;

// The generator's signalling uses mask order. For externally bound mixes
// it emits LFE first, then singletons and pairs in reverse group order.
static const uint32_t layouts[11][10] = {
    [1] = {OOA_CENTRE},
    [2] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT},
    [6] = {OOA_CENTRE, OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_LFE},
    [8] = {OOA_CENTRE, OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_LFE, OOA_REAR_LEFT, OOA_REAR_RIGHT,
           OOA_SIDE_LEFT, OOA_SIDE_RIGHT},
    [9] = {OOA_CENTRE, OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_LFE,
           OOA_BACK_CENTRE, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT},
    [10] = {OOA_CENTRE, OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_LFE,
            OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}
};

static void read_file(const char* path, void* buffer, size_t size) {
    FILE* f = fopen(path, "rb");
    CHECK(f && fread(buffer, 1, size, f) == size && fgetc(f) == EOF && !ferror(f));
    CHECK(fclose(f) == 0);
}

static ooa_dts_reader* create(const ooa_dts_config* config) {
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(config, &reader) == OOA_OK && reader);
    return reader;
}

static ooa_dts_reader* clone_reader(const ooa_dts_reader* reader, uint64_t epoch) {
    ooa_dts_reader* copy = NULL;
    CHECK(api.dts_clone(reader, epoch, &copy) == OOA_OK && copy && copy != reader);
    return copy;
}

static uint32_t length(unsigned i) {
    return offsets[i + 1] - offsets[i];
}

/* Q15 codes 0 and 54, each followed by one prediction, then a
   final sync with the gain absent. The source planes stay unscaled. */
static double playback_gain(unsigned i) {
    if (rem && i < 4) return 23170.0 / 32768;
    if (!object_gain || i >= 4) return 1;
    return i < 2 ? 0 : 23170.0 / 32768;
}

static void short_view(const ooa_frame* frame) {
    ooa_dts_ace_info view = {.struct_size = offsetof(ooa_dts_ace_info, required_size)};
    CHECK(api.dts_ace_frame_info(frame, &view) == OOA_ABI_MISMATCH);
    // A capacity ending inside the role array exposes only the mask.
    view.struct_size = offsetof(ooa_dts_ace_info, coded_roles) + sizeof(uint32_t);
    view.coded_roles[0] = UINT32_MAX;
    CHECK(api.dts_ace_frame_info(frame, &view) == OOA_OK);
    CHECK(view.written_size == offsetof(ooa_dts_ace_info, coded_roles) && view.required_size >= ace_legacy_size);
    CHECK(view.channel_count == channels && view.coded_roles[0] == UINT32_MAX);
#if OOA_ABI_MINOR >= 98
    // A 1.97 client receives all statistics. A partial extension is untouched.
    for (unsigned extra = 0; extra < sizeof(uint32_t); ++extra) {
        view.struct_size = ace_legacy_size + extra;
        view.max_deficit_bits = view.spectral_profile = UINT32_MAX;
        CHECK(api.dts_ace_frame_info(frame, &view) == OOA_OK && view.written_size == ace_legacy_size);
        CHECK(view.max_deficit_bits != UINT32_MAX && view.spectral_profile == UINT32_MAX);
    }
#endif
}

#if OOA_ABI_MINOR >= 37
static void verify_static(const ooa_dts_info* dts, unsigned i) {
    CHECK(dts->written_size >= offsetof(ooa_dts_info, uhd_static_metadata) + sizeof(ooa_array));
    const ooa_array rows = dts->uhd_static_metadata;
    if (i == 4) {
        CHECK(!rows.count); /* Final sync clears the previous measurement. */
        return;
    }
    const ooa_dts_uhd_static_metadata* md = rows.data;
    CHECK(rows.count == 1 && md && md->struct_size >= sizeof(*md) && md->struct_size <= rows.stride);
    CHECK(!md->presentation_index && md->packet_count == 1 && !md->packet_bytes && md->packets_received == 1);
    CHECK(md->update && !md->reused && md->complete && md->nominal && !md->offline_present);
    CHECK(md->measurement_count == 1 && md->available_measurements == 1);
    const ooa_dts_uhd_measurement* m = md->measurements;
    const int second = i >= 2;
    CHECK(m->asset_type == 1 && m->measurement_type == (second ? 1u : 3u));
    CHECK(m->loudness_code == (second ? 41u : 28u) && m->integrated_loudness == (second ? -20.5 : -24));
    const ooa_dts_uhd_drc_profile* p = md->profiles;
    CHECK(p[0].curve_present == (unsigned)second && p[0].smoothing_present == (unsigned)second);
    if (second) {
        CHECK(p[0].curve_index == 15 && p[0].curve_code == 11482 && p[0].curve_parameters[6] == -25);
        CHECK(p[0].smoothing_codes[3] == 63 && p[0].smoothing_parameters[3] == 2000);
    }
    CHECK(p[1].curve_present && p[1].curve_index == (second ? 0u : 5u) && !p[1].smoothing_present);
    CHECK(!p[2].curve_present && !p[2].smoothing_present);
}
#endif

#if OOA_ABI_MINOR >= 38
static void verify_levels(const ooa_frame* frame, uint64_t epoch, unsigned i) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_SCENE_RENDER};
    ooa_capability_info cap = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &cap) == OOA_OK);
    if (!cap.supported) return;
    const ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE, .epoch = epoch,
        .sample_rate = rate, .layout = OOA_STEREO, .required_flags = OOA_RENDER_DTS_UHD_V1,
        .dts_playback = {.target_known = 1, .target_loudness = -27, .drc = OOA_DTS_DRC_MEDIUM}};
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
    float pcm[2][samples];
    float* planes[] = {pcm[0], pcm[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
    ooa_render_result out = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, frame, &buffer, &out) == OOA_OK && out.output_frames == samples);
    const ooa_dts_playback_info* p = &out.dts_playback;
    CHECK(p->active && !p->presentation_index && p->drc == OOA_DTS_DRC_MEDIUM);
    CHECK(p->loudness_known == (i < 4) && !p->drc_min_db && !p->drc_max_db);
    if (i < 4) {
        CHECK(p->measured_loudness == (i < 2 ? -24 : -20.5));
        CHECK(p->drc_status == (i < 2 ? OOA_DTS_DRC_PRESET : OOA_DTS_DRC_NONE));
        CHECK(p->curve_index == (i < 2 ? 5u : 0u));
    } else CHECK(p->drc_status == OOA_DTS_DRC_MISSING);
    const double gain_db = i < 2 ? -3.0 : i < 4 ? -6.5 : 0;
    CHECK(p->normalization_db == gain_db);
    /* 10^(-3/20), 10^(-6.5/20), then unity after the clear. */
    const double multiplier = playback_gain(i) * (i < 2 ? 0.7079457843841379 : i < 4 ? 0.47315125896148047 : 1);
    for (unsigned n = 0; n < samples; ++n)
        for (unsigned c = 0; c < 2; ++c) {
            const double diff = pcm[c][n] - multiplier * reference[(i * samples + n) * 2 + c];
            CHECK(-1e-7 < diff && diff < 1e-7);
        }
    api.renderer_destroy(renderer);
}
#endif

/* Fixture expectations in coded order. With no external hint the split
   pairs have no fixed mono order, and the nine-channel mix has two centres. */
static uint32_t expected_role(const ooa_dts_config* cfg, unsigned c) {
    if (cfg->ace.source_count) return cfg->ace.source_roles[c];
    if (channels <= 2) return split_pair ? UINT32_MAX : layouts[channels][c];
    if (!c) return OOA_LFE;
    if (c == 1 && !split_pair && channels != 9) return OOA_CENTRE;
    return UINT32_MAX;
}

static uint32_t expected_mask(const ooa_dts_config* cfg) {
    uint32_t mask = 0;
    for (unsigned c = 0; c < channels; ++c)
        if (expected_role(cfg, c) != UINT32_MAX) mask |= 1u << c;
    return mask;
}

static void verify(const ooa_frame* frame, const ooa_dts_config* cfg, unsigned i, unsigned cut) {
    const unsigned known = expected_mask(cfg);
    const unsigned bound = known == (1u << channels) - 1;
    const unsigned external = bound && cfg->ace.source_count;
    const uint32_t* declared = layouts[channels];
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    CHECK(info.epoch == cfg->epoch && info.access_unit == i - cut && info.sequence == i - cut);
    CHECK(info.source_known && info.source_byte_offset == cfg->source_byte_offset + offsets[i] - offsets[cut]);
    CHECK(info.start_sample == cfg->start_sample + (int64_t)(i - cut) * samples);
    CHECK(info.sample_count == samples && info.sample_rate == rate && !info.delay_samples);
    CHECK(info.base_decoded && info.profile == OOA_SCENE_PROFILE && info.intent == OOA_BASE_AUDIO);
    CHECK(info.scene_bound == bound && info.element_count == bound && info.signal_count == channels);
#if OOA_ABI_MINOR >= 27
    if (playback_gain(i) != 1) {
        const ooa_output_gain* level = info.output_gains.data;
        CHECK(info.output_gains.count == 1 && level && level->struct_size <= info.output_gains.stride);
        CHECK(level->full_band_channels == UINT32_MAX && level->gain == playback_gain(i));
        info.struct_size = offsetof(ooa_frame_info, output_gains);
        CHECK(api.frame_info(frame, &info) == OOA_ABI_MISMATCH);
    } else CHECK(!info.output_gains.count);
#endif
    ooa_dts_info dts = INIT(ooa_dts_info);
    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.profile == OOA_DTS_UHD_ACE);
    CHECK(dts.access_unit_bytes == length(i) && !dts.compatibility_fallback);
#if OOA_ABI_MINOR >= 37
    if (static_ld) verify_static(&dts, i);
#endif
#if OOA_ABI_MINOR >= 38
    if (static_ld && api.abi_minor >= 38) verify_levels(frame, cfg->epoch, i);
#endif
    ooa_dts_ace_info ace = INIT(ooa_dts_ace_info);
#if OOA_ABI_MINOR >= 98
    ace.spectral_profile = UINT32_MAX;
#endif
    CHECK(api.dts_ace_frame_info(frame, &ace) == OOA_OK);
#if OOA_ABI_MINOR >= 98
    if (api.abi_minor < 98) {
        CHECK(ace.written_size == ace_legacy_size && ace.required_size == ace_legacy_size);
        CHECK(ace.spectral_profile == UINT32_MAX);
    } else {
        CHECK(ace.written_size == sizeof(ace) && ace.required_size >= sizeof(ace));
        CHECK(ace.spectral_profile == (cfg->required_flags & OOA_DTS_ACE_ENVELOPE_V1));
    }
#else
    CHECK(ace.written_size == sizeof(ace));
#endif
    CHECK(ace.lookahead_samples == samples && ace.channel_count == channels && ace.prediction == cfg->ace.prediction);
    CHECK(ace.sync_frame == (bytes[offsets[i]] == 0x40));
    CHECK(ace.binding == (external ? OOA_DTS_ACE_EXTERNAL : bound ? OOA_DTS_ACE_UNIQUE : OOA_DTS_ACE_PARTIAL));
    CHECK(ace.coded_known_mask == known);
    if (channels == 9) {
        const unsigned model[] = {5, 3, 4, 5};
        CHECK(i < sizeof(model) / sizeof(*model));
        CHECK(ace.allocation_models[model[i]] == 1 && ace.allocation_models[1] == (i < 2 ? 4u : 0u));
        CHECK(ace.over_budget_streams == (i == 1 || i == 2) && ace.max_deficit_bits == ace.over_budget_streams);
    }
    if (channels == 1) {
        CHECK(ace.allocation_models[1] == (i != 3));
        CHECK(ace.streams_with_spare_bytes == (i == 0) && ace.nonzero_spare_streams == (i == 0));
        CHECK((ace.max_spare_bits >= 8) == (i == 0));
    }
    ooa_element_view bed = INIT(ooa_element_view);
    if (bound) {
        CHECK(api.frame_element(frame, 0, &bed) == OOA_OK && bed.kind == OOA_DIRECT_SPEAKERS);
        CHECK(bed.signal_count == channels && bed.signal_ids && bed.speakers.count == channels);
        CHECK(bed.speakers.data && bed.speakers.stride >= sizeof(ooa_speaker));
#if OOA_ABI_MINOR >= 67
        if (rem && i < 4) {
            CHECK(bed.layout_mixes.count == (i < 2 ? 2u : 1u));
            CHECK(bed.gain_smoothing == (i < 2 ? .9978 : 0));
            const ooa_layout_mix* mix = bed.layout_mixes.data;
            CHECK(mix && mix->begin == 0 && mix->end == samples && mix->speakers.count == 2);
            CHECK(!mix->extend && !mix->fallback && mix->terms.count == 4);
            const ooa_mix_term* right = (const void*)((const uint8_t*)mix->terms.data + mix->terms.stride);
            CHECK(right->signal_id == bed.signal_ids[0] && right->output == 1 && right->gain == -23170.0 / 32768);
        } else CHECK(!bed.layout_mixes.count && !bed.gain_smoothing);
#endif
    } else CHECK(api.frame_element(frame, 0, &bed) == OOA_INVALID_ARGUMENT);

    for (unsigned c = 0; c < channels; ++c) {
        const ooa_speaker* speaker = &ace.declared[c];
        CHECK(speaker->struct_size >= sizeof(*speaker) && speaker->role == declared[c]);
        CHECK(speaker->position_known == (declared[c] != OOA_LFE));
        if (channels == 10 && c >= 6) CHECK(speaker->elevation == 45);
        ooa_signal_view signal = INIT(ooa_signal_view);
        CHECK(api.frame_signal(frame, c, &signal) == OOA_OK && signal.samples);
        CHECK(signal.sample_count == samples && signal.sample_stride == 1);
        if (known & (1u << c)) CHECK(ace.coded_roles[c] == expected_role(cfg, c));
        if (bound) {
            const ooa_speaker* out = (const void*)((const uint8_t*)bed.speakers.data + c * bed.speakers.stride);
            CHECK(out->role == declared[c] && bed.signal_ids[c] == signal.signal_id);
        } else CHECK(signal.signal_id == c + 1);
        unsigned source = c;
        if (external) {
            for (source = 0; source < channels && cfg->ace.source_roles[source] != declared[c]; ++source) {}
            CHECK(source < channels);
        }
        const float* pcm = reference + i * samples * channels + source;
        for (unsigned n = 0; n < samples; ++n)
            CHECK(!memcmp(signal.samples + n, pcm + n * channels, sizeof(float)));
    }
}

static void drain(ooa_dts_reader* reader, const ooa_dts_config* cfg, unsigned cut) {
    ooa_frame* last = NULL;
    CHECK(api.dts_finish(reader, &last) == OOA_OK && last);
    verify(last, cfg, units - 1, cut);
    ooa_frame* out = last;
    CHECK(api.dts_finish(reader, &out) == OOA_END && !out);
    ooa_dts_reader* copy = reader;
    CHECK(api.dts_clone(reader, cfg->epoch + 1, &copy) == OOA_INVALID_STATE && !copy);
    api.frame_release(last);
}

static void render_surround(const ooa_frame* frame, const ooa_dts_config* source, unsigned au, uint32_t flags) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_SCENE_RENDER};
    ooa_capability_info feature = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &feature) == OOA_OK);
    if (!feature.supported) return;
    ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE, .required_flags = flags,
                             .layout = OOA_5_1, .sample_rate = rate, .epoch = source->epoch};
#if OOA_ABI_MINOR >= 38
    if (flags) cfg.dts_playback.drc = OOA_DTS_DRC_LOW;
#endif
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
    float pcm[6][samples];
    float* planes[6];
    for (unsigned c = 0; c < 6; ++c) planes[c] = pcm[c];
    const ooa_audio_buffer buffer = {sizeof(buffer), 6, samples, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    const ooa_status status = api.renderer_process(renderer, frame, &buffer, &result);
    if (expected_mask(source) != (1u << channels) - 1) {
        CHECK(status == OOA_BINDING_UNRESOLVED && !result.output_frames);
#if OOA_ABI_MINOR >= 135
        if (api.abi_minor >= 135) {
            const ooa_frame_render_query q = {sizeof(q), OOA_TRY_PROCESS, &cfg, NULL};
            ooa_frame_render_info a = INIT(ooa_frame_render_info);
            CHECK(api.query_frame_render(frame, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_UNKNOWN &&
                  a.status == OOA_BINDING_UNRESOLVED && a.stage == OOA_STAGE_BINDING);
        }
#endif
        ooa_diagnostic diag = INIT(ooa_diagnostic);
        CHECK(api.renderer_diagnostic(renderer, &diag) == OOA_OK && diag.status == OOA_BINDING_UNRESOLVED);
        CHECK(diag.stage == OOA_STAGE_BINDING && diag.epoch == source->epoch);
        CHECK(diag.au_known && diag.access_unit == au);
        CHECK(diag.sample_known && diag.sample == source->start_sample + (int64_t)au * samples);
        CHECK(diag.byte_known && diag.source_byte_offset == source->source_byte_offset + offsets[au]);
    } else {
        CHECK(status == OOA_OK && result.output_frames == samples);
        for (unsigned c = 0; c < 6; ++c) {
            ooa_speaker_view dst = INIT(ooa_speaker_view);
            CHECK(api.renderer_speaker(renderer, c, &dst) == OOA_OK);
            unsigned slot = 0;
            while (slot < 6 && layouts[6][slot] != dst.speaker.role) ++slot;
            ooa_signal_view signal = INIT(ooa_signal_view);
            CHECK(api.frame_signal(frame, slot, &signal) == OOA_OK);
            if (playback_gain(au) == 1) CHECK(!memcmp(pcm[c], signal.samples, sizeof(pcm[c])));
            else for (unsigned n = 0; n < samples; ++n)
                CHECK(pcm[c][n] == (float)(signal.samples[n] * playback_gain(au)));
        }
    }
    api.renderer_destroy(renderer);
}

static void packets(ooa_dts_config cfg, const uint32_t* resolved_roles) {
    ooa_dts_reader* reader = create(&cfg);
    /* Keep the expected roles separate from the sparse hints passed to the reader. */
    if (resolved_roles) memcpy(cfg.ace.source_roles, resolved_roles, channels * sizeof(uint32_t));
    const unsigned retained = 2; // A nonzero AU, sample clock and byte offset.
    ooa_frame* held = NULL;
    const ooa_dts_config initial = cfg;
    const unsigned cuts[] = {0, 1, units - 1};
    for (unsigned pass = 0; pass < 3; ++pass) {
        const unsigned cut = cuts[pass];
        if (cut) {
            cfg.epoch++;
            cfg.start_sample = 37;
            cfg.source_byte_offset += 900;
            CHECK(api.dts_reset(reader, cfg.epoch, cfg.start_sample, cfg.source_byte_offset) == OOA_OK);
            for (unsigned i = 0; i < cut; ++i)
                CHECK(api.dts_preroll(reader, bytes + offsets[i], length(i)) == OOA_OK);
            ooa_dts_reader* copy = clone_reader(reader, ++cfg.epoch);
            ooa_frame* empty = held;
            CHECK(api.dts_finish(reader, &empty) == OOA_END && !empty);
            api.dts_destroy(reader);
            reader = copy;
        }
        for (unsigned i = cut; i < units; ++i) {
            ooa_frame* out = held;
            uint32_t used;
            const ooa_status status = api.dts_push(reader, bytes + offsets[i], length(i), &used, &out);
            CHECK(used == length(i));
            if (i == cut) {
                CHECK(status == OOA_NEED_INPUT && !out);
                CHECK(api.dts_preroll(reader, bytes, length(0)) == OOA_INVALID_STATE);
                continue;
            }
            CHECK(status == OOA_OK && out);
            verify(out, &cfg, i - 1, cut);
            if (!pass && i - 1 == retained) held = out;
            else api.frame_release(out);
        }
        drain(reader, &cfg, cut);
    }
    api.dts_destroy(reader);
    verify(held, &initial, retained, 0);
    short_view(held);
    if (channels == 6) {
        render_surround(held, &initial, retained, 0);
#if OOA_ABI_MINOR >= 38
        if (api.abi_minor >= 38) render_surround(held, &initial, retained, OOA_RENDER_DTS_UHD_V1);
#endif
    }
    api.frame_release(held);
}

#if OOA_ABI_MINOR >= 95
static void hinted_packets(ooa_dts_config cfg, unsigned supplied, unsigned resolved) {
    uint32_t expected[OOA_DTS_ACE_MAX_CHANNELS];
    for (unsigned c = 0; c < channels; ++c) {
        expected[c] = (resolved & (1u << c)) ? cfg.ace.source_roles[c] : OOA_DTS_ACE_UNKNOWN_ROLE;
        if (!(supplied & (1u << c))) cfg.ace.source_roles[c] = OOA_DTS_ACE_UNKNOWN_ROLE;
    }
    packets(cfg, expected);
}
#endif

static void chunks(ooa_dts_reader* reader, ooa_dts_config cfg, unsigned pos, unsigned cut, int whole) {
    const uint32_t sizes[] = {1, 3, 11, 61, 2048};
    uint32_t i = cut, step = 0;
    while (pos < offsets[units]) {
        const uint32_t left = offsets[units] - pos;
        uint32_t n = whole ? left : sizes[step++ % 5];
        if (n > left) n = left;
        uint32_t used;
        ooa_frame* out = NULL;
        const ooa_status status = api.dts_push(reader, bytes + pos, n, &used, &out);
        CHECK(used > 0 && used <= n);
        pos += used;
        if (status == OOA_NEED_INPUT) {
            CHECK(!out && used == n);
            continue;
        }
        CHECK(status == OOA_OK && out && i + 1 < units);
        verify(out, &cfg, i++, cut);
        api.frame_release(out);
    }
    CHECK(i == units - 1);
    drain(reader, &cfg, cut);
}

static void split_stream(ooa_dts_config cfg) {
    cfg.input_mode = OOA_BYTE_STREAM;
    ooa_dts_reader* reader = create(&cfg);
    const uint32_t split = offsets[1] + length(1) / 2;
    ooa_frame* out = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, bytes, split, &used, &out) == OOA_NEED_INPUT && !out && used == split);
    // The snapshot owns both the first pending PCM and the partial successor.
    ooa_dts_reader* copy = clone_reader(reader, cfg.epoch + 1);
    ooa_dts_reader* cut = clone_reader(copy, cfg.epoch + 2);
    CHECK(api.dts_finish(cut, &out) == OOA_TRUNCATED && !out);
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(cut, &diag) == OOA_OK && diag.status == OOA_TRUNCATED);
    CHECK(diag.epoch == cfg.epoch + 2 && diag.au_known && diag.access_unit == 1);
    CHECK(diag.byte_known && diag.source_byte_offset == cfg.source_byte_offset + length(0));
    CHECK(diag.sample_known && diag.sample == cfg.start_sample + samples);
    CHECK(api.dts_push(cut, bytes, split, &used, &out) == OOA_INVALID_STATE && !out && !used);
    CHECK(api.dts_reset(cut, cfg.epoch, cfg.start_sample, cfg.source_byte_offset) == OOA_OK);
    CHECK(api.dts_preroll(cut, bytes, length(0)) == OOA_OK);
    chunks(cut, cfg, offsets[1], 1, 0);
    api.dts_destroy(cut);
    chunks(reader, cfg, split, 0, 1);
    api.dts_destroy(reader);
    cfg.epoch++;
    chunks(copy, cfg, split, 0, 0);
    api.dts_destroy(copy);
}

static void packet_errors(ooa_dts_config cfg) {
    ooa_dts_reader* reader = create(&cfg);
    uint32_t used;
    ooa_frame* out = NULL;
    CHECK(api.dts_push(reader, bytes, offsets[2], &used, &out) == OOA_CORRUPT && !out && used == offsets[2]);
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.stage == OOA_STAGE_FRAMING);
    CHECK(diag.byte_known && diag.source_byte_offset == cfg.source_byte_offset + offsets[1]);
    CHECK(api.dts_reset(reader, cfg.epoch, cfg.start_sample, cfg.source_byte_offset) == OOA_OK);
    CHECK(api.dts_preroll(reader, bytes, offsets[1] - 1) == OOA_TRUNCATED);
    CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && !diag.au_known && !diag.sample_known && !diag.byte_known);
    CHECK(api.dts_finish(reader, &out) == OOA_INVALID_STATE && !out);
    // The first AU fits exactly. Check the next input's coordinates
    // while that first AU still awaits its lookahead.
    for (int clock = 0; clock < 2; ++clock) {
        const uint64_t origin = clock ? cfg.source_byte_offset : UINT64_MAX - length(0);
        const int64_t start = clock ? INT64_MAX - samples : cfg.start_sample;
        CHECK(api.dts_reset(reader, cfg.epoch, start, origin) == OOA_OK);
        CHECK(api.dts_push(reader, bytes, length(0), &used, &out) == OOA_NEED_INPUT && !out);
        CHECK(api.dts_push(reader, bytes + offsets[1], length(1), &used, &out) == OOA_LIMIT_EXCEEDED && !out);
        CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.au_known && diag.access_unit == 1);
        CHECK(diag.stage == (clock ? OOA_STAGE_TIMELINE : OOA_STAGE_INPUT));
        CHECK(diag.sample_known && diag.sample == start + samples);
        CHECK(diag.byte_known && diag.source_byte_offset == origin + length(0));
    }
    api.dts_destroy(reader);

    // Unique roles but a split pair: the mismatch becomes visible at the first sync AU.
    const uint32_t roles[6] = {OOA_LFE, OOA_CENTRE, OOA_FRONT_LEFT, OOA_SURROUND_RIGHT,
                               OOA_SURROUND_LEFT, OOA_FRONT_RIGHT};
    cfg.ace.source_count = 6;
    memcpy(cfg.ace.source_roles, roles, sizeof(roles));
    reader = create(&cfg);
    CHECK(api.dts_push(reader, bytes, length(0), &used, &out) == OOA_BINDING_UNRESOLVED && !out);
    CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.stage == OOA_STAGE_BINDING);
    api.dts_destroy(reader);
#if OOA_ABI_MINOR >= 95
    if (api.abi_minor >= 95 && split_pair) {
        for (unsigned c = 0; c < channels; ++c) cfg.ace.source_roles[c] = OOA_DTS_ACE_UNKNOWN_ROLE;
        cfg.ace.source_roles[1] = cfg.ace.source_roles[2] = OOA_SURROUND_RIGHT;
        CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
        cfg.ace.source_roles[2] = OOA_DTS_ACE_UNKNOWN_ROLE;
        cfg.ace.source_count = channels - 1;
        reader = create(&cfg);
        CHECK(api.dts_push(reader, bytes, length(0), &used, &out) == OOA_BINDING_UNRESOLVED && !out);
        api.dts_destroy(reader);
        /* A mono Rs and a stereo Ls both claim the same pair. */
        cfg.ace.source_count = channels;
        cfg.ace.source_roles[4] = OOA_SURROUND_LEFT;
        reader = create(&cfg);
        CHECK(api.dts_preroll(reader, bytes, length(0)) == OOA_BINDING_UNRESOLVED);
        CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.stage == OOA_STAGE_BINDING);
        CHECK(!diag.au_known && !diag.sample_known && !diag.byte_known);
        api.dts_destroy(reader);
    }
#endif
}

#if OOA_ABI_MINOR >= 81
_Static_assert(OOA_DTS_ACE_CHANNEL_MASK == 0x01000000u, "ABI 1.81 ACE channel mask flag");

static void mask_contract(ooa_dts_config cfg, unsigned enabled) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_DECODE,
        .required_flags = OOA_DTS_NATIVE_ACE | OOA_DTS_ACE_CHANNEL_MASK};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    ooa_dts_reader* reader = (void*)&api;
    cfg.required_flags = OOA_DTS_ACE_CHANNEL_MASK;
    cfg.ace_channel_mask = 0x0180a03f; // 5.1.4, nine full-band speakers and one LFE.
    if (!enabled) {
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
    cfg.struct_size = offsetof(ooa_dts_config, ace_channel_mask);
    CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
    cfg.struct_size += sizeof(cfg.ace_channel_mask) - 1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
    ++cfg.struct_size;
    api.dts_destroy(create(&cfg));
    cfg.presentation = OOA_DTS_UHD_OBJECTS;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.presentation = OOA_DTS_NATIVE_ACE_V1;
    // Empty, two LFEs, ten full-band, eleven total.
    const uint32_t invalid[] = {0, 0x00010020, 0x0180a05f, 0x0180a07f};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        cfg.ace_channel_mask = invalid[i];
        CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    }
}

static void unresolved_prefix(ooa_dts_config cfg, const uint8_t* unit, uint32_t size) {
    ooa_dts_reader* reader = create(&cfg);
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, unit, size, &used, &frame) == OOA_UNSUPPORTED && !frame && used == size);
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.stage == OOA_STAGE_CARRIER);
    CHECK(diag.message && !strcmp(diag.message, "unsupported_ace_metadata_prefix"));
    api.dts_destroy(reader);
}

static void changed_mask(ooa_dts_reader* reader, const ooa_dts_config* cfg, uint32_t pending_bytes) {
    // A later sync names FL/FR. Its error belongs to AU 1 even
    // though the copied reader still holds the first block.
    ooa_dts_reader* copy = clone_reader(reader, cfg->epoch + 1);
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(copy, bytes, length(0), &used, &frame) == OOA_CORRUPT && !frame && used == length(0));
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(copy, &diag) == OOA_OK && diag.status == OOA_CORRUPT);
    CHECK(diag.stage == OOA_STAGE_CARRIER && diag.message && !strcmp(diag.message, "invalid_ace_channel_mask_mismatch"));
    CHECK(diag.epoch == cfg->epoch + 1 && diag.au_known && diag.access_unit == 1);
    CHECK(diag.sample_known && diag.sample == cfg->start_sample + samples);
    CHECK(diag.byte_known && diag.source_byte_offset == cfg->source_byte_offset + pending_bytes);
    CHECK(api.dts_reset(copy, cfg->epoch, cfg->start_sample, cfg->source_byte_offset) == OOA_OK);
    CHECK(api.dts_preroll(copy, bytes, length(0)) == OOA_CORRUPT);
    CHECK(api.dts_diagnostic(copy, &diag) == OOA_OK && !diag.au_known && !diag.sample_known && !diag.byte_known);
    api.dts_destroy(copy);
}

static void mask_packets(ooa_dts_config cfg) {
    // dts_ace.ambiguous_layouts(): the split-pair fixture's two mono pulses
    // with either a rear height pair or front stereo and inline loudness.
    static const uint8_t pair[] = {
        0x40,0x41,0x1b,0xf2,0x2a,0x18,0x06,0x20,0x90,0x77,0x81, 0x01,0x07,0x40,0x00,0x3f,0x00,
        0xd8,0xfe,0x60,0x08,0x24,0x10, 0x8a,0x17,0xff,0xf8,0xf3,0x0f, 0x8a,0x17,0xff,0xf8,0xf3,0x02};
    // dts_ace_layout_tests.cpp rem_headers(): preset 11 with a signed
    // REM and the longer form with gain 48 both describe C, L, R.
    static const uint8_t same[] = {
        0x40,0x41,0x1b,0xf2,0x2a,0x18,0x06,0x20,0xb0,0x53,0xe3, 0x01,0x05,0xc2,0x00,0x16,0xf0,
        0xd8,0xfe,0x50,0x10,0x48,0x60, 0x8a,0x17,0xff,0xf8,0xf3,0x07,
        0x8a,0xb5,0xff,0xff,0xff,0xfc,0x78,0x2b,0x0a,0xa5};
    cfg.ace_channel_mask = 6;
    unresolved_prefix(cfg, pair, sizeof(pair)); // The field alone is ignored.
    cfg.required_flags = OOA_DTS_ACE_CHANNEL_MASK;
    cfg.ace_channel_mask = 7;
    unresolved_prefix(cfg, same, sizeof(same)); // Both match.
    cfg.ace_channel_mask = 0x18;
    unresolved_prefix(cfg, pair, sizeof(pair)); // Neither matches.
    ooa_dts_config conflict = cfg;
    conflict.ace_channel_mask = 0x01800000;
    conflict.ace.source_count = 2;
    conflict.ace.source_roles[0] = OOA_FRONT_RIGHT;
    conflict.ace.source_roles[1] = OOA_FRONT_LEFT;
    unresolved_prefix(conflict, pair, sizeof(pair)); // The two hints disagree.
    unsigned cases = 2;
#if OOA_ABI_MINOR >= 95
    if (api.abi_minor >= 95) {
        conflict.ace.source_roles[1] = OOA_DTS_ACE_UNKNOWN_ROLE;
        unresolved_prefix(conflict, pair, sizeof(pair));
        cases += 2;
    }
#endif
    /* Compare a mask alone with one right-channel hint alone. Both
       select the header, only the hint resolves coded mono order. */
    for (unsigned i = 0; i < cases; ++i) {
        const unsigned front = i & 1, hinted = i >= 2;
        if (hinted) {
            cfg.required_flags = 0;
            cfg.ace_channel_mask = 0;
            cfg.ace = conflict.ace;
            cfg.ace.source_roles[0] = front ? OOA_FRONT_RIGHT : OOA_TOP_REAR_RIGHT;
        } else cfg.ace_channel_mask = front ? 6 : 0x01800000;
        ooa_dts_reader* reader = create(&cfg);
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, pair, sizeof(pair), &used, &frame) == OOA_NEED_INPUT);
        CHECK(!frame && used == sizeof(pair));
        if (!front && !hinted) changed_mask(reader, &cfg, sizeof(pair));
        CHECK(api.dts_push(reader, bytes + offsets[1], length(1), &used, &frame) == OOA_OK);
        CHECK(frame && used == length(1));
        ooa_dts_ace_info ace = INIT(ooa_dts_ace_info);
        CHECK(api.dts_ace_frame_info(frame, &ace) == OOA_OK && ace.channel_count == 2);
        CHECK(ace.binding == (hinted ? OOA_DTS_ACE_EXTERNAL : OOA_DTS_ACE_PARTIAL));
        CHECK(ace.coded_known_mask == (hinted ? 3u : 0u));
        CHECK(ace.declared[0].role == (front ? OOA_FRONT_LEFT : OOA_TOP_REAR_LEFT));
        CHECK(ace.declared[1].role == (front ? OOA_FRONT_RIGHT : OOA_TOP_REAR_RIGHT));
        ooa_frame_info info = INIT(ooa_frame_info);
        CHECK(api.frame_info(frame, &info) == OOA_OK && info.scene_bound == hinted && info.element_count == hinted);
        CHECK(info.output_gains.count == front);
        ooa_dts_info dts = INIT(ooa_dts_info);
        CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.uhd_static_metadata.count == front);
        if (front) {
            const ooa_output_gain* gain = info.output_gains.data;
            const ooa_dts_uhd_static_metadata* md = dts.uhd_static_metadata.data;
            CHECK(gain && gain->gain == 26029.0 / 32768);
            CHECK(md && md->available_measurements == 1 && md->measurements[0].loudness_code == 52);
        }
        for (unsigned c = 0; c < 2; ++c) {
            ooa_signal_view signal = INIT(ooa_signal_view);
            CHECK(api.frame_signal(frame, c, &signal) == OOA_OK && signal.samples && signal.sample_count == samples);
            const unsigned source = hinted ? 1 - c : c;
            if (hinted) CHECK(ace.coded_roles[source] == ace.declared[c].role);
            for (unsigned n = 0; n < samples; ++n)
                CHECK(signal.samples[n * signal.sample_stride] == reference[2 * n + source]);
        }
        api.frame_release(frame);
        api.dts_destroy(reader);
    }
}
#endif

#if OOA_ABI_MINOR >= 98
static void envelope_contract(ooa_dts_config cfg, unsigned enabled) {
    const uint32_t flag = OOA_DTS_ACE_ENVELOPE_V1;
    const uint32_t options[] = {0, OOA_SCENE_CLONEABLE, OOA_DTS_UHD_REM, OOA_DTS_UHD_REM | OOA_SCENE_CLONEABLE};
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE, .required_flags = flag};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    for (unsigned i = 0; i < sizeof(options) / sizeof(*options); ++i) {
        q.required_flags = OOA_DTS_NATIVE_ACE | flag | options[i];
        if (api.abi_minor < 98) CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        else CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    }
    ooa_dts_reader* reader = (void*)&api;
    cfg.required_flags = flag;
    if (api.abi_minor >= 98 && enabled) api.dts_destroy(create(&cfg));
    else CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.presentation = OOA_DTS_NATIVE_CORE_V1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.presentation = OOA_DTS_NATIVE_ACE_V1;
    cfg.required_flags |= OOA_DTS_NATIVE_ACE; // Query flags do not configure the reader.
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
}
#endif

#if OOA_ABI_MINOR >= 99
static void sync_contract(unsigned ace_enabled) {
    // The raw framing API is independent of the optional ACE tables.
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_UHD_OBJECTS};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&q, &info) == OOA_OK);
    const unsigned streams = info.supported;
    CHECK(!ace_enabled || streams);
    q.feature = OOA_CAP_DTS_UHD_SYNC;
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == streams);
    CHECK(api.written_size >= offsetof(ooa_api_v1, dts_uhd_find_sync) + sizeof(api.dts_uhd_find_sync));
    CHECK(api.dts_uhd_find_sync);
    ooa_dts_uhd_sync sync = INIT(ooa_dts_uhd_sync);
    CHECK(api.dts_uhd_find_sync(NULL, 0, 0, &sync) == (streams ? OOA_NEED_INPUT : OOA_UNSUPPORTED));
#if OOA_ABI_MINOR >= 100
    if (api.abi_minor >= 100) {
        CHECK(api.written_size >= offsetof(ooa_api_v1, dts_uhd_recover_sync) + sizeof(api.dts_uhd_recover_sync));
        CHECK(api.dts_uhd_recover_sync && api.dts_uhd_recover_sync(NULL, 0, 0, 1, &sync) ==
              (streams ? OOA_END : OOA_UNSUPPORTED));
    }
#endif
}
#endif

static void contract(ooa_dts_config cfg, unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                              .required_flags = OOA_DTS_NATIVE_ACE};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags |= OOA_SCENE_CLONEABLE;
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    ooa_dts_reader* reader = (void*)&api;
#if OOA_ABI_MINOR >= 99
    if (api.abi_minor >= 99) sync_contract(enabled);
#endif
#if OOA_ABI_MINOR >= 98
    envelope_contract(cfg, enabled);
#endif
#if OOA_ABI_MINOR >= 81
    if (api.abi_minor >= 81) mask_contract(cfg, enabled);
#endif
#if OOA_ABI_MINOR >= 67
    if (api.abi_minor >= 67) {
        q.required_flags |= OOA_DTS_UHD_REM;
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
        cfg.required_flags = OOA_DTS_UHD_REM;
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        cfg.required_flags = OOA_DTS_UHD_BED_MASK_ORDER;
    }
#endif
    if (!enabled) {
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
    cfg.ace.source_count = OOA_DTS_ACE_MAX_CHANNELS + 1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    cfg.ace.source_count = 0;
    cfg.ace.prediction = UINT32_MAX;
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    // The 1.22 structure could end at object_ids or include four bytes of
    // trailing padding. Neither size makes the next options group available.
    cfg.ace.source_count = OOA_DTS_ACE_MAX_CHANNELS + 1;
    const uint32_t old = offsetof(ooa_dts_config, ace);
    const uint32_t sizes[] = {old, old + 4, old + sizeof(cfg.ace) - 1};
    for (unsigned i = 0; i < 3; ++i) {
        cfg.struct_size = sizes[i];
        api.dts_destroy(create(&cfg));
    }
}

int main(int argc, char** argv) {
    CHECK(ooa_get_api(1, 23, sizeof(api), &api) == OOA_OK && api.dts_ace_frame_info);
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = OOA_DTS_NATIVE_ACE_V1,
                          .epoch = UINT64_C(0x100000001), .source_byte_offset = UINT64_C(0x200000005),
                          .start_sample = -samples};
    contract(cfg, argc > 1);
    if (argc == 1) return 0;
    if (argc == 2 && !strcmp(argv[1], "--enabled")) {
#if OOA_ABI_MINOR >= 98
        if (api.abi_minor >= 98) puts("envelope-v1");
#endif
        return 0;
    }
    CHECK(argc >= 10);
    static_ld = !strcmp(argv[6], "--static-ld");
    split_pair = !strcmp(argv[6], "--split-pair");
    if (static_ld && api.abi_minor < 37) return 0;
    unsigned first_length = 6 + (unsigned)(static_ld || split_pair);
    object_gain = !strcmp(argv[first_length], "--object-gain");
    if (object_gain) ++first_length;
#if OOA_ABI_MINOR >= 67
    rem = !strcmp(argv[first_length], "--rem");
    if (rem) {
        ++first_length;
        cfg.required_flags = OOA_DTS_UHD_BED_MASK_ORDER;
    }
#endif
#if OOA_ABI_MINOR >= 98
    if (!strcmp(argv[first_length], "--envelope-v1")) {
        ++first_length;
        cfg.required_flags |= OOA_DTS_ACE_ENVELOPE_V1;
    }
#endif
    channels = (unsigned)strtoul(argv[3], NULL, 10);
    rate = (unsigned)strtoul(argv[4], NULL, 10);
    CHECK(channels == 1 || channels == 2 || channels == 6 || channels == 8 || channels == 9 || channels == 10);
    if (!strcmp(argv[first_length], "--source-roles")) {
        cfg.ace.source_count = channels;
        read_file(argv[first_length + 1], cfg.ace.source_roles, channels * sizeof(uint32_t));
        first_length += 2;
    }
    units = (unsigned)argc - first_length;
    CHECK(units >= 4 && units <= max_units);
    if (!strcmp(argv[5], "unary21")) cfg.ace.prediction = OOA_DTS_ACE_UNARY21;
    for (unsigned i = 0; i < units; ++i) {
        const unsigned long n = strtoul(argv[first_length + i], NULL, 10);
        CHECK(n && n <= 2048);
        offsets[i + 1] = offsets[i] + (uint32_t)n;
    }
    read_file(argv[1], bytes, offsets[units]);
#if OOA_ABI_MINOR >= 99
    if (api.abi_minor >= 99) {
        ooa_dts_uhd_sync sync = INIT(ooa_dts_uhd_sync);
        CHECK(api.dts_uhd_find_sync(bytes, offsets[units], 0, &sync) == OOA_OK);
        CHECK(!sync.offset && !sync.required_bytes && sync.frame_bytes == length(0));
        CHECK(sync.ftoc_bytes == 11 && sync.full_channel == 1 && sync.sample_rate == rate && sync.sample_count == samples);
    }
#endif
    const size_t size = (size_t)units * samples * channels * sizeof(float);
    reference = malloc(size);
    CHECK(reference);
    read_file(argv[2], reference, size);
    packets(cfg, NULL);
    split_stream(cfg);
    if (cfg.ace.source_count) {
        free(reference);
        return 0;
    }
    if (channels == 6) packet_errors(cfg);
#if OOA_ABI_MINOR >= 81
    if (api.abi_minor >= 81 && split_pair && channels == 2) mask_packets(cfg);
#endif
    if (split_pair) {
        const uint32_t dual[] = {OOA_FRONT_RIGHT, OOA_FRONT_LEFT};
        const uint32_t mix[] = {OOA_LFE, OOA_SURROUND_RIGHT, OOA_CENTRE, OOA_SURROUND_LEFT,
                                OOA_FRONT_LEFT, OOA_FRONT_RIGHT};
        const uint32_t height[] = {OOA_LFE, OOA_TOP_REAR_RIGHT, OOA_CENTRE, OOA_TOP_REAR_LEFT,
                                   OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_TOP_FRONT_LEFT,
                                   OOA_TOP_FRONT_RIGHT, OOA_FRONT_LEFT, OOA_FRONT_RIGHT};
        CHECK(channels == 2 || channels == 6 || channels == 10);
        cfg.ace.source_count = channels;
        const uint32_t* order = channels == 2 ? dual : channels == 6 ? mix : height;
        memcpy(cfg.ace.source_roles, order, channels * sizeof(uint32_t));
    } else if (channels > 2 && (units == 4 || rem)) {
        cfg.ace.source_count = channels;
        cfg.ace.source_roles[0] = OOA_LFE;
        if (channels == 9) cfg.ace.source_roles[1] = OOA_BACK_CENTRE;
        cfg.ace.source_roles[channels == 9 ? 2 : 1] = OOA_CENTRE;
        unsigned slot = channels;
        for (unsigned i = 0; i < channels; ++i) {
            if (layouts[channels][i] == OOA_CENTRE || layouts[channels][i] == OOA_BACK_CENTRE ||
                layouts[channels][i] == OOA_LFE) continue;
            slot -= 2;
            cfg.ace.source_roles[slot] = layouts[channels][i];
            cfg.ace.source_roles[slot + 1] = layouts[channels][++i];
        }
    }
    if (cfg.ace.source_count) {
        packets(cfg, NULL);
        split_stream(cfg);
#if OOA_ABI_MINOR >= 95
        if (api.abi_minor >= 95) {
            if (split_pair && channels == 2) hinted_packets(cfg, 1, 3);
            if (split_pair && channels == 6) {
                /* Rs in a mono slot forces the sole stereo stream to FL/FR.
                   C and Ls can trade places until the second hint arrives. */
                hinted_packets(cfg, 0x02, 0x33);
                hinted_packets(cfg, 0x06, 0x3f);
            }
            if (!split_pair && channels == 6) hinted_packets(cfg, 0x20, 0x3f);
            if (channels == 8) hinted_packets(cfg, 0x08, 0x0f);
            /* BC fixes the other singleton, Rs fixes its stereo partner. */
            if (channels == 9) hinted_packets(cfg, 0x42, 0x67);
            if (split_pair && channels == 10) hinted_packets(cfg, 0x26, 0x3f);
        }
#endif
    }
#if OOA_ABI_MINOR >= 81
    if (api.abi_minor >= 81 && (channels == 1 || rem)) {
        cfg.required_flags |= OOA_DTS_ACE_CHANNEL_MASK;
        cfg.ace_channel_mask = rem ? 0x3f : 1;
        split_stream(cfg);
    }
#endif
    free(reference);
    return 0;
}
