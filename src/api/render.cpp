// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include "../renderers/hoa_nfc.hpp"
#include <ooa/oamd_renderer.hpp>
#ifdef OOA_HAVE_RENDERER
#include "dts_playback.hpp"
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
#include "../renderers/scene_binaural.hpp"
#endif
#ifdef OOA_ISF_HEADER
#include OOA_ISF_HEADER
#endif

struct ooa_renderer {
    ooa::SpeakerLayout layout;
    uint32_t profile{};
    uint64_t epoch{};
    bool failed{}, drained{};
    ooa_diagnostic diagnostic{};
#ifdef OOA_HAVE_IAMF
    std::unique_ptr<ooa::OarRenderer> oar;
    std::shared_ptr<const std::vector<ooa::IamfElementInfo>> iamf_elements;
    std::optional<int64_t> next_sample;
#endif
#ifdef OOA_HAVE_RENDERER
    std::unique_ptr<ooa::EarRenderer> scene;
    std::optional<host::DtsPlayback> playback;
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::unique_ptr<ooa::SceneBinauralRenderer> binaural;
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
    std::unique_ptr<ooa::OamdRenderer> native;
#endif
};

struct ooa_render_plan {
#ifdef OOA_HAVE_OAMD_RENDERER
    std::shared_ptr<const ooa::JocBoundFrame> frame;
    ooa::OamdRenderPlan native;
    ooa_render_result result{};
    // libear writes planar floats. Allocate the interleaving workspace on
    // the worker; planar destinations bypass it.
    std::vector<float> scratch;
    std::vector<float*> planes;
#endif
};

namespace host {
using namespace ooa;
ooa_status render_target(const ooa_render_config& c, SpeakerLayout& result) {
    if (c.layout == OOA_LAYOUT_CUSTOM) {
        if (c.profile == OOA_OAMD_PROFILE && c.speakers.count > OamdRenderer::max_outputs)
            return OOA_INVALID_ARGUMENT;
        return speakers(c.speakers, result);
    }
    if (c.speakers.count)
        return OOA_INVALID_ARGUMENT;
    switch (c.layout) {
    case OOA_STEREO:
        result = make_layout(LayoutPreset::stereo);
        break;
    case OOA_5_1:
        result = make_layout(LayoutPreset::surround_5_1);
        break;
    case OOA_5_1_2_TOP_FRONT:
        result = make_layout(LayoutPreset::itu_2_5_0);
        break;
    case OOA_5_1_2_TOP_SIDE:
        result = make_layout(LayoutPreset::surround_5_1_2_top_side);
        break;
    case OOA_7_1_2_TOP_SIDE:
        result = make_layout(LayoutPreset::surround_7_1_2_top_side);
        break;
    case OOA_7_1:
        result = make_oamd_layout(OamdLayout::surround_7_1);
        break;
    case OOA_5_1_4:
        result = make_oamd_layout(OamdLayout::surround_5_1_4);
        break;
    case OOA_7_1_4:
        result = make_oamd_layout(OamdLayout::surround_7_1_4);
        break;
    case OOA_7_1_6:
        result = make_oamd_layout(OamdLayout::surround_7_1_6);
        break;
    case OOA_9_1_4:
        result = make_oamd_layout(OamdLayout::surround_9_1_4);
        break;
    case OOA_9_1:
        result = make_oamd_layout(OamdLayout::surround_9_1);
        break;
    case OOA_9_1_2_TOP_SIDE:
        result = make_oamd_layout(OamdLayout::surround_9_1_2_top_side);
        break;
    case OOA_5_1_6:
        result = make_oamd_layout(OamdLayout::surround_5_1_6);
        break;
    case OOA_9_1_6:
        result = make_oamd_layout(OamdLayout::surround_9_1_6);
        break;
    default:
        return OOA_UNSUPPORTED;
    }
    return OOA_OK;
}
namespace {
ooa_status map(RenderError e) {
    switch (e) {
    case RenderError::none:
        return OOA_OK;
    case RenderError::invalid_layout:
    case RenderError::invalid_block_length:
    case RenderError::unknown_binaural_filters:
    case RenderError::invalid_head_pose:
    case RenderError::invalid_screen:
    case RenderError::invalid_sample_rate:
    case RenderError::sample_rate_mismatch:
    case RenderError::epoch_mismatch:
        return OOA_INVALID_ARGUMENT;
    case RenderError::discontinuity:
    case RenderError::drained:
        return OOA_INVALID_STATE;
    case RenderError::backend_failure:
    case RenderError::numeric_overflow:
        return OOA_DEPENDENCY_ERROR;
    default:
        return OOA_UNSUPPORTED;
    }
}
ooa_status map(OamdRenderError e) {
    switch (e) {
    case OamdRenderError::none:
        return OOA_OK;
    case OamdRenderError::invalid_sample_rate:
    case OamdRenderError::invalid_screen:
    case OamdRenderError::epoch_mismatch:
    case OamdRenderError::sample_rate_mismatch:
    case OamdRenderError::invalid_bound_frame:
    case OamdRenderError::invalid_isf_matrix:
        return OOA_INVALID_ARGUMENT;
    case OamdRenderError::drained:
    case OamdRenderError::discontinuity:
        return OOA_INVALID_STATE;
    case OamdRenderError::numeric_overflow:
        return OOA_DEPENDENCY_ERROR;
    default:
        return OOA_UNSUPPORTED;
    }
}
void native_detail(ooa_diagnostic& out, const OamdRenderDiagnostic& g) {
    out.element_known = g.element_index.has_value();
    out.element_index = g.element_index.value_or(0);
    out.slot_known = g.slot_index.has_value();
    out.slot_index = g.slot_index.value_or(0);
    out.origin_known = g.property_origin.has_value();
    out.property_origin = uint32_t(g.property_origin.value_or(OamdOrigin::signalled));
    if (g.source) {
        const auto& origin = g.source->origin;
        out.byte_known = out.au_known = out.bit_known = 1;
        out.access_unit = origin.access_unit;
        out.source_byte_offset = origin.source_byte_offset;
        out.source_bit_offset = origin.source_bit_offset;
    }
    if (g.native_issue) {
        out.issue_known = 1;
        out.native_issue = uint32_t(g.native_issue->issue);
        out.issue_bit = g.native_issue->bit;
    }
}
ooa_render_result render_result(const ooa_renderer* r) {
    ooa_render_result result{};
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r && r->native) {
        result.native_profile_known = 1;
        result.native_profile = static_cast<uint32_t>(r->native->render_profile());
    }
#endif
    return result;
}
void frame_interval(ooa_render_result& result, const ooa_frame_info& info) {
    result.required_frames = info.sample_count;
    result.start_sample = info.start_sample;
    result.epoch = info.epoch;
    result.codec_valid = info.codec_valid;
    result.filter_tail = info.filter_tail;
}
void audio_source(ooa_diagnostic& d, const ooa_frame_info& info) {
    // A native control may later identify a different source than the audio.
    d.au_known = d.byte_known = info.source_known;
    d.access_unit = info.access_unit;
    d.source_byte_offset = info.source_byte_offset;
}
ooa_diagnostic render_diagnostic(const ooa_renderer& r, const ooa_frame_info& info) {
    ooa_diagnostic d{};
    d.stage = r.profile == OOA_SCENE_PROFILE ? OOA_STAGE_SCENE_RENDER : OOA_STAGE_OAMD_RENDER;
    d.epoch = r.epoch;
    d.sample_known = 1;
    d.sample = info.start_sample;
    audio_source(d, info);
    return d;
}
ooa_status audio_destination(const ooa_audio_buffer* buffer, size_t channels, uint32_t frames, ooa_audio_buffer& b) {
    auto s = input(buffer, b, OOA_END_FIELD(ooa_audio_buffer, planes));
    if (s != OOA_OK)
        return s;
    if (b.channel_count != channels)
        return OOA_INVALID_ARGUMENT;
    if (b.frame_capacity < frames) return OOA_BUFFER_TOO_SMALL;
    if (!b.planes)
        return OOA_INVALID_ARGUMENT;
    for (uint32_t ch = 0; ch < b.channel_count; ++ch) {
        const auto stride = b.sample_strides ? b.sample_strides[ch] : 1;
        if (!b.planes[ch] || !stride || frames > PTRDIFF_MAX / sizeof(float) / stride)
            return OOA_INVALID_ARGUMENT;
    }
    return OOA_OK;
}
void copy_audio(const std::vector<std::vector<float>>& planes, const ooa_audio_buffer& b) {
    for (size_t ch = 0; ch < planes.size(); ++ch) {
        const auto stride = b.sample_strides ? b.sample_strides[ch] : 1;
        const auto& pcm = planes[ch];
        if (stride == 1)
            std::copy(pcm.begin(), pcm.end(), b.planes[ch]);
        else
            for (size_t i = 0; i < pcm.size(); ++i)
                b.planes[ch][i * stride] = pcm[i];
    }
}
// Calls f with the scene profile's renderer, for loudspeakers or the ears;
// false when the renderer has neither.
template <class F> bool visit_scene(ooa_renderer& r, F&& f) {
#ifdef OOA_HAVE_RENDERER
    if (r.scene) {
        f(*r.scene);
        return true;
    }
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (r.binaural) {
        f(*r.binaural);
        return true;
    }
#endif
    (void)r;
    (void)f;
    return false;
}
void update_failure(ooa_renderer& r, ooa_status status) noexcept {
    r.failed = status == OOA_DEPENDENCY_ERROR || status == OOA_OUT_OF_MEMORY;
    // A failed scene needs a reset before it can use any of its buffers again.
    if (r.failed && r.profile == OOA_SCENE_PROFILE)
        visit_scene(r, [](auto& scene) { scene.drain(); });
}
ooa_status record_render(ooa_renderer& r, ooa_diagnostic d, ooa_status status) {
    d.status = status;
    d.message = status == OOA_OK ? "OK" : "Renderer could not process this frame";
    r.diagnostic = d;
    update_failure(r, status);
    return status;
}
// Output channels: the target's speakers, or the two ears.
size_t output_channels(const ooa_renderer& r) {
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (r.binaural) return 2;
#endif
    return r.layout.size();
}
} // namespace

#ifdef OOA_HAVE_IAMF
namespace {
std::optional<OarTarget> oar_target(uint32_t layout) {
    switch (layout) {
    case OOA_STEREO: return OarTarget::stereo;
    case OOA_5_1: return OarTarget::surround_5_1;
    case OOA_7_1: return OarTarget::surround_7_1;
    case OOA_5_1_4: return OarTarget::surround_5_1_4;
    case OOA_7_1_4: return OarTarget::surround_7_1_4;
    case OOA_9_1_6: return OarTarget::surround_9_1_6;
    case OOA_BINAURAL: return OarTarget::binaural;
    case OOA_OAR_MONO: return OarTarget::mono;
    case OOA_OAR_3_1_2: return OarTarget::surround_3_1_2;
    case OOA_5_1_2_TOP_FRONT: return OarTarget::surround_5_1_2;
    case OOA_OAR_7_1_2: return OarTarget::surround_7_1_2;
    case OOA_OAR_7_1_5_4: return OarTarget::surround_7_1_5_4;
    case OOA_OAR_10_2_9_3: return OarTarget::surround_10_2_9_3;
    case OOA_OAR_SYSTEM_E: return OarTarget::system_e;
    case OOA_OAR_SYSTEM_F: return OarTarget::system_f;
    case OOA_OAR_SYSTEM_G: return OarTarget::system_g;
    default: return {};
    }
}
ooa_status oar_status(OarStatus s) {
    switch (s) {
    case OarStatus::ok: return OOA_OK;
    case OarStatus::invalid_argument: return OOA_INVALID_ARGUMENT;
    case OarStatus::unsupported: return OOA_UNSUPPORTED;
    case OarStatus::renderer_failure: return OOA_DEPENDENCY_ERROR;
    case OarStatus::invalid_state: return OOA_INVALID_STATE;
    }
    return OOA_DEPENDENCY_ERROR;
}
ooa_diagnostic oar_diagnostic(const OarDiagnostic& d, uint64_t epoch, const char* message) {
    ooa_diagnostic out{};
    out.status = oar_status(d.status);
    out.stage = OOA_STAGE_OAR_RENDER;
    out.detail = d.oar_error;
    out.backend_known = 1;
    out.backend_status = static_cast<uint32_t>(d.status);
    out.backend_detail = d.oar_error;
    out.epoch = epoch;
    out.element_known = d.element_id.has_value();
    out.element_index = d.element_id.value_or(0);
    out.message = message;
    return out;
}
ooa_status oar_audio(ooa_renderer& r, const ooa_frame* frame, const ooa_audio_buffer* buffer,
                     ooa_render_result* out, bool discard) {
    ooa_render_result result{};
    result.epoch = r.epoch;
    result.delay_samples = r.oar->delay_samples();
    if (r.failed || (frame && r.drained)) return OOA_INVALID_STATE;
    if (frame) {
        if (!frame->iamf || frame->iamf_elements != r.iamf_elements || frame->info.epoch != r.epoch)
            return OOA_INVALID_ARGUMENT;
        if (r.next_sample && *r.next_sample != frame->info.start_sample) return OOA_INVALID_STATE;
        result.start_sample = frame->info.start_sample;
        result.codec_valid = frame->info.codec_valid;
        result.required_frames = frame->info.sample_count;
    } else {
        if (r.drained || !r.next_sample || !r.oar->tail_samples()) {
            r.drained = true;
            r.diagnostic = {};
            output(out, result);
            return OOA_END;
        }
        result.start_sample = *r.next_sample;
        result.required_frames = r.oar->tail_samples();
        result.filter_tail = 1;
        result.codec_valid = {1, 1, 0, result.required_frames};
    }
    auto s = output(out, result);
    if (s != OOA_OK) return s;
    ooa_audio_buffer b{};
    if (!discard) {
        s = audio_destination(buffer, r.oar->channels().size(), result.required_frames, b);
        if (s != OOA_OK) return s;
    }
    r.diagnostic = {};
    s = guarded([&]() -> ooa_status {
        std::vector<std::vector<float>> audio;
        const auto native = frame ? r.oar->render(*frame->iamf, audio) : r.oar->drain(audio);
        if (native != OarStatus::ok) {
            const auto& d = r.oar->diagnostic();
            r.diagnostic = oar_diagnostic(d, r.epoch, d.message.c_str());
            return r.diagnostic.status;
        }
        if (!discard) copy_audio(audio, b);
        return OOA_OK;
    });
    r.diagnostic.stage = OOA_STAGE_OAR_RENDER;
    r.diagnostic.epoch = r.epoch;
    r.diagnostic.status = s;
    r.diagnostic.sample_known = 1;
    r.diagnostic.sample = result.start_sample;
    if (frame) audio_source(r.diagnostic, frame->info);
    update_failure(r, s);
    if (s != OOA_OK) return s;
    if (frame)
        r.next_sample = result.start_sample + result.required_frames;
    else
        r.drained = true;
    result.committed_frames = result.output_frames = result.required_frames;
    return output(out, result);
}
} // namespace
#endif

ooa_status OOA_CALL oar_create(const ooa_oar_config* config, const ooa_frame* frame, ooa_renderer** out,
                               ooa_diagnostic* diagnostic) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_diagnostic d{};
    d.stage = OOA_STAGE_OAR_RENDER;
    if (diagnostic) {
        const auto s = output(diagnostic, d);
        if (s != OOA_OK) return s;
    }
#ifdef OOA_HAVE_IAMF
    const auto s = guarded([&]() -> ooa_status {
        if (!frame) return OOA_INVALID_ARGUMENT;
        if (!frame->iamf) return OOA_UNSUPPORTED;
        d.epoch = frame->info.epoch;
        ooa_oar_config c{};
        auto status = input(config, c, OOA_END_FIELD(ooa_oar_config, target));
        if (status != OOA_OK) return status;
        const auto target = oar_target(c.target);
        if (!target || (c.required_flags && c.required_flags != OOA_OAR_EXTERNAL_FILTERS)) return OOA_UNSUPPORTED;
        const bool external = c.required_flags == OOA_OAR_EXTERNAL_FILTERS;
        if (external) {
            if (c.struct_size < OOA_END_FIELD(ooa_oar_config, binaural_values_per_ear)) return OOA_ABI_MISMATCH;
            if (!c.binaural_left_acn || !c.binaural_right_acn || c.binaural_filters) return OOA_INVALID_ARGUMENT;
        } else if (c.binaural_left_acn || c.binaural_right_acn || c.binaural_values_per_ear ||
                   (c.binaural_filters && !*c.binaural_filters)) {
            return OOA_INVALID_ARGUMENT;
        }
        auto r = std::make_unique<ooa_renderer>();
        r->profile = OOA_IAMF_PROFILE;
        r->epoch = frame->info.epoch;
        r->iamf_elements = frame->iamf_elements;
        OarDiagnostic native;
        const OarRendererConfig setup{*target, frame->info.sample_rate, frame->info.sample_count, c.position_unit_samples};
        if (external) {
            r->oar = OarRenderer::create(setup, *r->iamf_elements, native,
                                         {c.binaural_left_acn, c.binaural_values_per_ear},
                                         {c.binaural_right_acn, c.binaural_values_per_ear});
        } else {
            r->oar = OarRenderer::create(setup, *r->iamf_elements, native, c.binaural_filters ? c.binaural_filters : "");
        }
        if (!r->oar) {
            d = oar_diagnostic(native, r->epoch, "OAR rejected renderer setup");
            return d.status;
        }
        *out = r.release();
        return OOA_OK;
    });
#else
    const ooa_status s = OOA_UNSUPPORTED;
    d.message = "OAR backend unavailable";
#endif
    d.status = s;
    if (diagnostic) output(diagnostic, d);
    return s;
}
ooa_status OOA_CALL oar_set_speaker_target(ooa_renderer* r, uint32_t target, const ooa_frame* previous) noexcept {
    if (!r || !previous) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_IAMF
    if (!r->oar) return OOA_UNSUPPORTED;
    if (r->failed) return OOA_INVALID_STATE;
    r->diagnostic = {};
    auto& d = r->diagnostic;
    d.stage = OOA_STAGE_OAR_RENDER;
    d.epoch = r->epoch;
    const auto result = guarded([&]() -> ooa_status {
        if (r->drained) return OOA_INVALID_STATE;
        if (!previous->iamf || previous->iamf_elements != r->iamf_elements) return OOA_INVALID_ARGUMENT;
        const auto output_target = oar_target(target);
        if (!output_target) return OOA_UNSUPPORTED;
        const auto status = r->oar->set_speaker_target(*output_target, *previous->iamf);
        if (status != OarStatus::ok) {
            const auto& diag = r->oar->diagnostic();
            d = oar_diagnostic(diag, r->epoch, diag.message.c_str());
        }
        return oar_status(status);
    });
    d.status = result;
    return result;
#else
    (void)target;
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL oar_info(const ooa_renderer* r, ooa_oar_info* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!r) return OOA_INVALID_ARGUMENT;
    if (r->oar)
        return output(out, ooa_oar_info{0, 0, 0, uint32_t(r->oar->channels().size()), r->oar->delay_samples(),
                                       r->oar->tail_samples(), r->oar->position_update_samples()});
#endif
    return OOA_UNSUPPORTED;
}
ooa_status OOA_CALL oar_channel(const ooa_renderer* r, uint32_t i, ooa_oar_channel_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!r) return OOA_INVALID_ARGUMENT;
    if (r->oar) {
        if (i >= r->oar->channels().size()) return OOA_INVALID_ARGUMENT;
        const auto& ch = r->oar->channels()[i];
        return output(out, ooa_oar_channel_view{0, 0, 0, ch.name.c_str(), ch.speaker.has_value(),
                                               ch.speaker ? speaker(*ch.speaker) : ooa_speaker{}});
    }
#endif
    return OOA_UNSUPPORTED;
}
ooa_status OOA_CALL renderer_drain_audio(ooa_renderer* r, const ooa_audio_buffer* buffer, ooa_render_result* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (r && r->oar) {
        auto s = output(out, ooa_render_result{});
        if (s != OOA_OK) return s;
        return oar_audio(*r, nullptr, buffer, out, false);
    }
#endif
    // The scene renderer's tail follows its last frame: the decorrelators' of
    // the loudspeaker renderer, or the binaural filters'.
    std::optional<ooa_status> tail;
    if (r && !r->failed && !r->drained) visit_scene(*r, [&](auto& scene) {
        if (!scene.pending_tail_samples()) return;
        auto result = render_result(r);
        auto s = output(out, result);
        if (s != OOA_OK) {
            tail = s;
            return;
        }
        result.required_frames = scene.pending_tail_samples();
        result.delay_samples = scene.delay_samples();
        result.epoch = r->epoch;
        ooa_audio_buffer b{};
        s = audio_destination(buffer, output_channels(*r), result.required_frames, b);
        if (s != OOA_OK) {
            if (s == OOA_BUFFER_TOO_SMALL) output(out, result);
            tail = s;
            return;
        }
        ooa_diagnostic diagnostic{};
        diagnostic.stage = OOA_STAGE_SCENE_RENDER;
        diagnostic.epoch = r->epoch;
        diagnostic.message = "Renderer could not flush the scene tail";
        s = guarded([&]() -> ooa_status {
            auto v = scene.flush();
            diagnostic.detail = int32_t(v.error);
            if (!v.audio) {
                if (v.error == RenderError::numeric_overflow)
                    diagnostic.message = "Scene renderer tail sample overflow";
                return map(v.error);
            }
            copy_audio(v.audio->planes, b);
            result.start_sample = v.audio->info.start_sample;
            result.committed_frames = result.output_frames = result.required_frames;
            result.filter_tail = 1;
            result.codec_valid = {1, 1, 0, result.required_frames};
            diagnostic.sample_known = 1;
            diagnostic.sample = result.start_sample;
            diagnostic.message = "OK";
            return OOA_OK;
        });
        diagnostic.status = s;
        if (s == OOA_OUT_OF_MEMORY)
            diagnostic.message = "Scene renderer tail allocation failed";
        r->diagnostic = diagnostic;
        update_failure(*r, s);
        if (s != OOA_OK) {
            tail = s;
            return;
        }
        r->drained = true;
        tail = output(out, result);
    });
    if (tail) return *tail;
    return renderer_drain(r, out);
}

#ifdef OOA_HAVE_RENDERER
namespace {
// Shared by physical and virtual scene loudspeakers.
ooa_status scene_options(const ooa_render_config& c, EarRendererOptions& options) {
    if (c.adm_screen_mode > OOA_ADM_SCREEN_NONE || c.adm_screen_reserved ||
        (c.adm_screen != nullptr) != (c.adm_screen_mode == OOA_ADM_SCREEN_GIVEN))
        return OOA_INVALID_ARGUMENT;
    if (c.adm_screen_mode == OOA_ADM_SCREEN_NONE)
        options.screen.reset();
    if (c.decorrelation > 1 || c.decorrelation_reserved)
        return OOA_INVALID_ARGUMENT;
    options.decorrelate = c.decorrelation == 1;
    options.adm_allocentric = (c.required_flags & OOA_RENDER_ADM_ALLOCENTRIC) != 0;
    options.adm_allocentric_direct = (c.required_flags & OOA_RENDER_ADM_ALLOCENTRIC_DIRECT) != 0;
    options.hoa_playback_distance_m = c.hoa_playback_distance_m;
    if (c.adm_screen_mode == OOA_ADM_SCREEN_GIVEN) {
        AdmScreen screen;
        if (auto st = adm_screen(c.adm_screen, screen); st != OOA_OK)
            return st;
        options.screen = screen;
    }
    return OOA_OK;
}
} // namespace
#endif
ooa_status OOA_CALL renderer_create(const ooa_render_config* cfg, ooa_renderer** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    return guarded([&]() -> ooa_status {
        ooa_render_config c{};
        auto s = input(cfg, c, OOA_END_FIELD(ooa_render_config, layout));
        if (s != OOA_OK)
            return s;
        const bool binaural = c.layout == OOA_BINAURAL;
        uint32_t allowed_flags = 0;
        if (c.profile == OOA_SCENE_PROFILE) {
            allowed_flags = OOA_SCENE_CLONEABLE | OOA_RENDER_HOA_NFC | OOA_RENDER_ADM_ALLOCENTRIC |
                            OOA_RENDER_ADM_ALLOCENTRIC_DIRECT;
            if (c.layout == OOA_5_1) allowed_flags |= OOA_RENDER_PSR_5_1;
            if (c.layout == OOA_7_1 || c.layout == OOA_5_1_4 || c.layout == OOA_7_1_4)
                allowed_flags |= OOA_RENDER_PSR_AUTO;
#if defined(OOA_HAVE_RENDERER) && defined(OOA_HAVE_DTS_STREAMS)
            allowed_flags |= OOA_RENDER_DTS_UHD_V1;
#endif
            allowed_flags |= binaural ? OOA_RENDER_CLONE_HEAD_POSES : OOA_SCENE_ADAPT_BED;
        }
        if (c.profile > OOA_OAMD_PROFILE || (c.required_flags & ~allowed_flags))
            return OOA_UNSUPPORTED;
        s = validate_native_selection(c, c.profile == OOA_OAMD_PROFILE);
        if (s != OOA_OK)
            return s;
        if (!c.sample_rate || c.screen_known > 1 || c.cold_start_first_target > 1)
            return OOA_INVALID_ARGUMENT;
        if (c.screen_known && c.struct_size < OOA_END_FIELD(ooa_render_config, screen_height))
            return OOA_ABI_MISMATCH;
        if (c.required_flags & OOA_RENDER_HOA_NFC) {
            if (c.struct_size < OOA_END_FIELD(ooa_render_config, hoa_playback_distance_m))
                return OOA_ABI_MISMATCH;
            if (!detail::HoaNfcFilter::valid_radius(c.hoa_playback_distance_m))
                return OOA_INVALID_ARGUMENT;
        } else if (c.hoa_playback_distance_m != 0) {
            return OOA_INVALID_ARGUMENT;
        }
        auto r = std::make_unique<ooa_renderer>();
        r->epoch = c.epoch;
        r->profile = c.profile;
        const auto& playback = c.dts_playback;
        if (c.required_flags & OOA_RENDER_DTS_UHD_V1) {
            if (c.struct_size < OOA_END_FIELD(ooa_render_config, dts_playback)) return OOA_ABI_MISMATCH;
            if (playback.target_known > 1 || playback.drc > OOA_DTS_DRC_HIGH ||
                (!playback.target_known && (!playback.drc || playback.target_loudness != 0)) ||
                !(playback.target_loudness >= -40 && playback.target_loudness <= 0)) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_RENDERER
            r->playback.emplace().config = playback;
#endif
        } else if (playback.target_known || playback.drc || playback.target_loudness != 0) {
            return OOA_INVALID_ARGUMENT;
        }
        if (c.binaural_reserved || ((c.binaural_block_samples || c.binaural_filters) && !binaural))
            return OOA_INVALID_ARGUMENT;
        if (binaural) {
#ifdef OOA_HAVE_SCENE_BINAURAL
            if (c.speakers.count)
                return OOA_INVALID_ARGUMENT;
            if (c.sample_rate != 48000)
                return OOA_UNSUPPORTED;
            SceneBinauralConfig config;
            config.rendered_bed = c.profile == OOA_OAMD_PROFILE;
            config.retain_bed_history = (c.required_flags & OOA_SCENE_CLONEABLE) != 0;
            config.retain_head_poses = (c.required_flags & OOA_RENDER_CLONE_HEAD_POSES) != 0;
            if (config.rendered_bed) {
                if (c.adm_screen_mode || c.adm_screen || c.decorrelation || c.adm_screen_reserved ||
                    c.decorrelation_reserved)
                    return OOA_INVALID_ARGUMENT;
            } else {
                if (c.screen_known || c.cold_start_first_target)
                    return OOA_UNSUPPORTED;
                if (auto st = scene_options(c, config.options); st != OOA_OK)
                    return st;
            }
            config.sample_rate = c.sample_rate;
            if (c.binaural_block_samples)
                config.block_samples = c.binaural_block_samples;
            config.epoch = c.epoch;
            if (c.binaural_filters)
                config.filters = c.binaural_filters;
            auto setup = SceneBinauralRenderer::create(config);
            if (!setup.renderer)
                return map(setup.error);
            r->binaural = std::move(setup.renderer);
#else
            return OOA_UNSUPPORTED;
#endif
        } else {
            s = render_target(c, r->layout);
            if (s != OOA_OK)
                return s;
            if (!validate_layout(r->layout))
                return OOA_INVALID_ARGUMENT;
        }
        if (c.profile == OOA_SCENE_PROFILE && !binaural) {
#ifdef OOA_HAVE_RENDERER
            if (c.screen_known || c.cold_start_first_target)
                return OOA_UNSUPPORTED;
            EarRendererOptions options;
            options.adapt_bed = (c.required_flags & OOA_SCENE_ADAPT_BED) != 0;
            options.psr_5_1 = (c.required_flags & OOA_RENDER_PSR_5_1) != 0;
            options.psr_auto = (c.required_flags & OOA_RENDER_PSR_AUTO) != 0;
            if (auto st = scene_options(c, options); st != OOA_OK)
                return st;
            auto setup = EarRenderer::create(r->layout, c.sample_rate, c.epoch, options);
            if (!setup.renderer)
                return map(setup.error);
            r->scene = std::move(setup.renderer);
#else
            return OOA_UNSUPPORTED;
#endif
        } else if (c.profile == OOA_OAMD_PROFILE) {
#ifdef OOA_HAVE_OAMD_RENDERER
            // 7.1.4 has a defined ISF matrix. Keep the virtual layout
            // private: the two output channels have no speaker identity.
            OamdRenderConfig config{binaural ? make_oamd_layout(OamdLayout::surround_7_1_4) : r->layout,
                                    c.sample_rate, c.epoch};
            if (c.native_profile_known)
                config.profile = static_cast<OamdRenderProfile>(c.native_profile);
            if (c.screen_known)
                config.screen =
                    OamdTargetScreen{{c.screen_bottom_left.x, c.screen_bottom_left.y, c.screen_bottom_left.z},
                                     c.screen_width,
                                     c.screen_height};
            if (c.cold_start_first_target)
                config.cold_start = OamdColdStart::first_target;
#ifdef OOA_ISF_HEADER
            config.isf_matrices = etsi_ts103190::isf_matrices;
#endif
            auto setup = OamdRenderer::create(config);
            if (!setup.renderer)
                return map(setup.error);
            r->native = std::move(setup.renderer);
#else
            return OOA_UNSUPPORTED;
#endif
        }
        *out = r.release();
        return OOA_OK;
    });
}
ooa_status OOA_CALL renderer_clone(const ooa_renderer* source, uint64_t epoch, ooa_renderer** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    if (!source) return OOA_INVALID_ARGUMENT;
    if (source->failed || source->drained) return OOA_INVALID_STATE;
    if (source->profile != OOA_SCENE_PROFILE) return OOA_UNSUPPORTED;
    return guarded([&]() -> ooa_status {
        auto copy = std::make_unique<ooa_renderer>();
        copy->epoch = epoch;
        copy->profile = source->profile;
        copy->layout = source->layout;
#ifdef OOA_HAVE_RENDERER
        copy->playback = source->playback;
        if (source->scene) {
            copy->scene = source->scene->clone(epoch);
            if (!copy->scene) return OOA_UNSUPPORTED;
        }
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
        if (source->binaural) {
            copy->binaural = source->binaural->clone(epoch);
            if (!copy->binaural) return OOA_UNSUPPORTED;
        }
#endif
        *out = copy.release();
        return OOA_OK;
    });
}

void OOA_CALL renderer_destroy(ooa_renderer* r) noexcept { delete r; }
ooa_status OOA_CALL renderer_speaker(const ooa_renderer* r, uint32_t i, ooa_speaker_view* out) noexcept {
    if (!r) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_IAMF
    if (r->oar) {
        const auto& channels = r->oar->channels();
        if (i >= channels.size()) return OOA_INVALID_ARGUMENT;
        if (!channels[i].speaker) return OOA_UNSUPPORTED;
        return output(out, ooa_speaker_view{0, 0, 0, speaker(*channels[i].speaker)});
    }
#endif
    if (i >= output_channels(*r)) return OOA_INVALID_ARGUMENT;
    if (i >= r->layout.size()) return OOA_UNSUPPORTED; // An ear.
    return output(out, ooa_speaker_view{0, 0, 0, speaker(r->layout[i])});
}
static ooa_status process_frame(ooa_renderer* r, const ooa_frame* f, const ooa_audio_buffer* buffer,
                                ooa_render_result* out, bool discard) noexcept {
    auto result = render_result(r);
    auto s = output(out, result);
    if (s != OOA_OK)
        return s;
    if (!r || !f)
        return OOA_INVALID_ARGUMENT;
    if (r->failed || r->drained)
        return OOA_INVALID_STATE;
    if (f->info.profile != r->profile)
        return OOA_UNSUPPORTED;
    if (f->ace && !f->info.scene_bound) {
        auto diagnostic = render_diagnostic(*r, f->info);
        diagnostic.stage = OOA_STAGE_BINDING;
        return record_render(*r, diagnostic, OOA_BINDING_UNRESOLVED);
    }
#ifdef OOA_HAVE_IAMF
    if (r->oar) return oar_audio(*r, f, buffer, out, discard);
#endif
    ooa_audio_buffer b{};
    result.required_frames = f->info.sample_count;
    if (!discard) {
        s = audio_destination(buffer, output_channels(*r), result.required_frames, b);
        if (s != OOA_OK) {
            if (s == OOA_BUFFER_TOO_SMALL) output(out, result);
            return s;
        }
    }
    auto diagnostic = render_diagnostic(*r, f->info);
    s = guarded([&]() -> ooa_status {
        std::optional<RenderedAudio> audio;
        ooa_status scene_status = OOA_OK;
        if (r->profile == OOA_SCENE_PROFILE) visit_scene(*r, [&](auto& scene) {
#ifdef OOA_HAVE_RENDERER
            if (r->playback && !DtsPlayback::accepts(*f)) {
                scene_status = OOA_UNSUPPORTED;
                return;
            }
            auto v = r->playback ? r->playback->process(scene, *f, result.dts_playback) : scene.process(*f->scene);
#else
            auto v = scene.process(*f->scene);
#endif
            diagnostic.detail = int32_t(v.error);
            if (!v.audio) {
                if (v.element) {
                    diagnostic.element_known = 1;
                    diagnostic.element_index = static_cast<uint64_t>(*v.element);
                }
                scene_status = map(v.error);
                return;
            }
            audio = std::move(v.audio);
            result.delay_samples = scene.delay_samples();
        });
        if (scene_status != OOA_OK)
            return scene_status;
#ifdef OOA_HAVE_OAMD_RENDERER
        if (r->native) {
#ifdef OOA_HAVE_SCENE_BINAURAL
            FrameInfo interval{f->info.epoch, f->info.sample_rate, f->info.start_sample, f->info.sample_count, {}};
            if (r->binaural) {
                // Use the reconstructed clock, including negative preroll and
                // decoder tail. The base scene has a different time origin.
                if (f->info.codec_valid.begin_known) interval.codec_valid.begin = f->info.codec_valid.begin;
                if (f->info.codec_valid.end_known) interval.codec_valid.end = f->info.codec_valid.end;
                if (const auto e = r->binaural->check_frame(interval); e != RenderError::none) {
                    diagnostic.stage = OOA_STAGE_SCENE_RENDER;
                    diagnostic.detail = int32_t(e);
                    return map(e);
                }
            }
#endif
            auto v = r->native->process(*f->bound);
            diagnostic.detail = int32_t(v.error);
            if (v.diagnostic)
                native_detail(diagnostic, *v.diagnostic);
            if (!v.audio)
                return map(v.error);
            audio = std::move(v.audio);
#ifdef OOA_HAVE_SCENE_BINAURAL
            if (r->binaural) {
                audio->info = interval;
                diagnostic.stage = OOA_STAGE_SCENE_RENDER;
                auto ears = r->binaural->process_bed(std::move(*audio));
                diagnostic.detail = int32_t(ears.error);
                if (!ears.audio) return OOA_DEPENDENCY_ERROR; // Native time already advanced.
                audio = std::move(ears.audio);
                result.delay_samples = r->binaural->delay_samples();
            }
#endif
        }
#endif
        if (!audio)
            return OOA_UNSUPPORTED;
        if (!discard) copy_audio(audio->planes, b);
#ifdef OOA_HAVE_RENDERER
        if (r->scene) recycle_output(*r->scene, std::move(*audio));
#endif
        result.committed_frames = result.output_frames = result.required_frames;
        frame_interval(result, f->info);
        return output(out, result);
    });
    return record_render(*r, diagnostic, s);
}
ooa_status OOA_CALL renderer_process(ooa_renderer* r, const ooa_frame* f, const ooa_audio_buffer* buffer,
                                     ooa_render_result* out) noexcept {
    return process_frame(r, f, buffer, out, false);
}

ooa_status OOA_CALL query_frame_render(const ooa_frame* frame, const ooa_frame_render_query* query,
                                       ooa_frame_render_info* out) noexcept {
    ooa_frame_render_info info{};
    auto s = output(out, info);
    if (s != OOA_OK) return s;
    ooa_frame_render_query q{};
    s = input(query, q, OOA_END_FIELD(ooa_frame_render_query, render));
    if (s != OOA_OK) return s;
    if (!frame || (q.render == nullptr) == (q.oar == nullptr)) return OOA_INVALID_ARGUMENT;
    if (q.mode != OOA_TRY_PROCESS && q.mode != OOA_TRY_PREPARE) return OOA_UNSUPPORTED;

    ooa_diagnostic d{};
    d.struct_size = sizeof(d);
    ooa_renderer* raw{};
    s = q.oar ? oar_create(q.oar, frame, &raw, &d) : renderer_create(q.render, &raw);
    std::unique_ptr<ooa_renderer> renderer(raw);
    if (s == OOA_OK) {
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        if (q.mode == OOA_TRY_PREPARE) {
            ooa_render_plan* plan{};
            s = render_plan_create(&plan);
            if (s == OOA_OK) {
                s = renderer_prepare(raw, frame, plan, &result);
                render_plan_destroy(plan);
            }
        } else {
            // Run the actual DSP, skipping only validation and copying of the caller's output.
            s = process_frame(raw, frame, nullptr, &result, true);
        }
        d = renderer->diagnostic;
        if (s == OOA_OK) {
            info.channel_count = static_cast<uint32_t>(output_channels(*renderer));
#ifdef OOA_HAVE_IAMF
            if (renderer->oar) info.channel_count = static_cast<uint32_t>(renderer->oar->channels().size());
#endif
            info.delay_samples = result.delay_samples;
            info.native_profile_known = result.native_profile_known;
            info.native_profile = result.native_profile;
        }
    }
    switch (s) {
    case OOA_OK: info.support = OOA_SUPPORT_YES; break;
    case OOA_BINDING_UNRESOLVED:
    case OOA_INVALID_STATE: info.support = OOA_SUPPORT_UNKNOWN; break;
    case OOA_UNSUPPORTED:
    case OOA_INVALID_ARGUMENT: info.support = OOA_SUPPORT_NO; break;
    default: return s;
    }
    info.status = s;
    // Configuration and profile checks may return before recording a diagnostic.
    info.stage = d.stage;
    if (info.stage == OOA_STAGE_INPUT) {
        // A shorter render configuration already returned OOA_ABI_MISMATCH.
        if (q.oar) info.stage = OOA_STAGE_OAR_RENDER;
        else if (q.render->profile == OOA_OAMD_PROFILE) info.stage = OOA_STAGE_OAMD_RENDER;
        else if (q.render->profile == OOA_SCENE_PROFILE) info.stage = OOA_STAGE_SCENE_RENDER;
    }
    info.detail = d.detail;
    info.element_known = d.element_known;
    info.element_index = d.element_index;
    info.slot_known = d.slot_known;
    info.slot_index = d.slot_index;
    info.issue_known = d.issue_known;
    info.native_issue = d.native_issue;
    return output(out, info);
}

ooa_status OOA_CALL render_plan_create(ooa_render_plan** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_OAMD_RENDERER
    return guarded([&]() -> ooa_status {
        *out = new ooa_render_plan;
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
void OOA_CALL render_plan_destroy(ooa_render_plan* plan) noexcept { delete plan; }

ooa_status OOA_CALL renderer_prepare(ooa_renderer* r, const ooa_frame* f, ooa_render_plan* plan,
                                     ooa_render_result* out) noexcept {
    auto result = render_result(r);
#ifdef OOA_HAVE_OAMD_RENDERER
    if (plan) plan->frame.reset();
#endif
    if (auto s = output(out, result); s != OOA_OK) return s;
    if (!r || !f || !plan) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r->drained || r->failed) return OOA_INVALID_STATE;
    if (!r->native || r->layout.empty() || !f->bound) return OOA_UNSUPPORTED;
    auto diagnostic = render_diagnostic(*r, f->info);
    auto status = guarded([&]() -> ooa_status {
        // Reserve all output storage before prepare commits the renderer clock.
        const auto count = f->info.sample_count;
        plan->scratch.resize(r->layout.size() * count);
        plan->planes.resize(r->layout.size());
        for (size_t ch = 0; ch < plan->planes.size(); ++ch)
            plan->planes[ch] = plan->scratch.data() + ch * count;
        auto v = r->native->prepare(*f->bound, plan->native);
        diagnostic.detail = int32_t(v.error);
        if (v.diagnostic) native_detail(diagnostic, *v.diagnostic);
        if (v.error != OamdRenderError::none) return map(v.error);
        frame_interval(result, f->info);
        plan->result = result;
        plan->frame = f->bound;
        return output(out, result);
    });
    return record_render(*r, diagnostic, status);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL render_plan_execute(const ooa_render_plan* plan, const ooa_audio_buffer* buffer,
                                       ooa_render_result* out) noexcept {
    if (auto s = output(out, ooa_render_result{}); s != OOA_OK) return s;
    if (!plan) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_OAMD_RENDERER
    if (!plan->frame) return OOA_INVALID_STATE;
    auto result = plan->result;
    ooa_audio_buffer b{};
    const size_t channels = plan->native.channels();
    auto s = audio_destination(buffer, channels, result.required_frames, b);
    if (s != OOA_OK) {
        if (s == OOA_BUFFER_TOO_SMALL) output(out, result);
        return s;
    }
    const bool strided = b.sample_strides &&
        std::any_of(b.sample_strides, b.sample_strides + channels, [](uint32_t stride) { return stride != 1; });
    const auto error = plan->native.execute({strided ? plan->planes.data() : b.planes, channels});
    if (error != OamdRenderError::none) return map(error);
    if (strided) {
        for (size_t ch = 0; ch < channels; ++ch)
            for (size_t i = 0; i < result.required_frames; ++i)
                b.planes[ch][i * b.sample_strides[ch]] = plan->planes[ch][i];
    }
    result.committed_frames = result.output_frames = result.required_frames;
    return output(out, result);
#else
    (void)buffer;
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL renderer_drain(ooa_renderer* r, ooa_render_result* out) noexcept {
    auto result = render_result(r);
    auto s = output(out, result);
    if (s != OOA_OK)
        return s;
    if (!r)
        return OOA_INVALID_ARGUMENT;
    if (r->failed)
        return OOA_INVALID_STATE;
#ifdef OOA_HAVE_IAMF
    if (r->oar && !r->drained && r->next_sample && r->oar->tail_samples()) {
        result.required_frames = r->oar->tail_samples();
        result.epoch = r->epoch;
        output(out, result);
        return OOA_NEED_OUTPUT;
    }
#endif
    bool tail = false;
    visit_scene(*r, [&](auto& scene) {
        if (!r->drained && scene.pending_tail_samples()) {
            result.required_frames = scene.pending_tail_samples();
            result.delay_samples = scene.delay_samples();
            tail = true;
        } else {
            scene.drain();
        }
    });
    if (tail) {
        result.epoch = r->epoch;
        output(out, result);
        return OOA_NEED_OUTPUT;
    }
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r->native)
        r->native->drain();
#endif
    r->drained = true;
    result.epoch = r->epoch;
    output(out, result);
    return OOA_END;
}
ooa_status OOA_CALL renderer_reset(ooa_renderer* r, uint64_t epoch) noexcept {
    if (!r)
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_IAMF
    if (r->oar) {
        if (epoch != r->epoch) return OOA_INVALID_ARGUMENT;
        auto s = guarded([&]() { return oar_status(r->oar->reset()); });
        if (s != OOA_OK) {
            r->failed = true;
            const auto& d = r->oar->diagnostic();
            r->diagnostic = oar_diagnostic(d, r->epoch, d.message.c_str());
            r->diagnostic.status = s;
            return s;
        }
        r->next_sample.reset();
    }
#endif
    visit_scene(*r, [&](auto& scene) { scene.reset(epoch); });
#ifdef OOA_HAVE_RENDERER
    if (r->playback) r->playback->power.reset();
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
    if (r->native)
        r->native->reset(epoch);
#endif
    r->epoch = epoch;
    r->failed = r->drained = false;
    r->diagnostic = {};
    return OOA_OK;
}
ooa_status OOA_CALL binaural_filters(uint32_t index, ooa_binaural_filters_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto sets = binaural_filter_sets();
    if (index >= sets.size()) return OOA_INVALID_ARGUMENT;
    const auto& set = sets[index];
    ooa_binaural_filters_view v{};
    // The registry's strings are literals.
    v.name = set.name.data();
    v.description = set.description.data();
    v.source = set.source.data();
    v.sha256 = set.sha256.data();
    v.sample_rate = set.sample_rate;
    v.length = set.length;
    v.ambisonic_order = set.ambisonic_order;
    v.iamf_profile = set.iamf_profile;
    v.count = static_cast<uint32_t>(sets.size());
    return output(out, v);
#else
    (void)index;
    (void)out;
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL renderer_set_binaural_filters(ooa_renderer* r, const char* name) noexcept {
    if (!r || !name) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (r->binaural) return guarded([&]() { return map(r->binaural->select_filters(name)); });
#endif
    return OOA_UNSUPPORTED;
}
ooa_status OOA_CALL renderer_add_head_pose(ooa_renderer* r, const ooa_head_pose* pose) noexcept {
    ooa_head_pose p{};
    const auto s = input(pose, p, OOA_END_FIELD(ooa_head_pose, z));
    if (s != OOA_OK) return s;
    if (!r || p.reserved) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (r->binaural) {
        if (r->failed || r->drained) return OOA_INVALID_STATE;
        return guarded([&]() { return map(r->binaural->add_head_pose(p.sample, {p.w, p.x, p.y, p.z})); });
    }
#endif
#ifdef OOA_HAVE_IAMF
    if (r->oar) {
        if (r->failed) return OOA_INVALID_STATE;
        // add_head_pose may replace the string backing the previous diagnostic.
        r->diagnostic = {};
        const auto status = guarded([&]() -> ooa_status {
            if (r->drained) return OOA_INVALID_STATE;
            const auto result = r->oar->add_head_pose(p.sample, {p.w, p.x, p.y, p.z});
            if (result != OarStatus::ok) {
                const auto& d = r->oar->diagnostic();
                r->diagnostic = oar_diagnostic(d, r->epoch, d.message.c_str());
            }
            return oar_status(result);
        });
        r->diagnostic.status = status;
        r->diagnostic.stage = OOA_STAGE_OAR_RENDER;
        r->diagnostic.epoch = r->epoch;
        r->diagnostic.sample_known = 1;
        r->diagnostic.sample = p.sample;
        return status;
    }
#endif
    return OOA_UNSUPPORTED;
}
ooa_status OOA_CALL renderer_diagnostic(const ooa_renderer* r, ooa_diagnostic* out) noexcept {
    return r ? output(out, r->diagnostic) : OOA_INVALID_ARGUMENT;
}
} // namespace host
