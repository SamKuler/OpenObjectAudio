// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include <ooa/truehd_decoder.hpp>
#include <variant>
#ifdef OOA_HAVE_TRUEHD_RENDERER
#include <ooa/truehd_renderer.hpp>
#ifdef OOA_ISF_HEADER
#include OOA_ISF_HEADER
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
#include "../renderers/scene_binaural.hpp"
#include "../renderers/truehd_bed.hpp"
#endif
#endif

struct ooa_truehd_reader {
    uint64_t epoch{};
    uint32_t layout{}, flags{};
    bool ended{};
    ooa_diagnostic diagnostic{};
    std::unique_ptr<ooa::TruehdDecoder> decoder;
    static constexpr auto max_sources = ooa::TruehdPcmResult::max_channels;
#ifdef OOA_HAVE_TRUEHD_RENDERER
    static constexpr auto max_outputs = ooa::OamdRenderer::max_outputs;
#else
    static constexpr auto max_outputs = max_sources;
#endif
    // Source and speaker planes have disjoint lifetimes. Their storage
    // remains owned by the reader until its next mutating call.
    using Signals = std::array<std::array<float, ooa::TruehdPcmResult::max_frames>, max_sources>;
#ifdef OOA_HAVE_TRUEHD_RENDERER
    std::variant<Signals, ooa::TruehdRenderResult, ooa::TruehdNativeRenderResult> pcm;
#else
    std::variant<Signals> pcm;
#endif
    std::vector<uint8_t> payload;
    std::array<ooa_slot, max_sources> slots{};
    std::array<uint32_t, max_outputs> roles{};
    std::array<const float*, max_outputs> planes{};
#ifdef OOA_HAVE_TRUEHD_RENDERER
    std::unique_ptr<ooa::TruehdRenderer> renderer;
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::unique_ptr<ooa::SceneBinauralRenderer> ears;
    ooa::SpeakerLayout bed;
    std::optional<ooa::RenderedAudio> filtered;
    ooa::detail::TruehdBinauralBed headphone_bed;
#endif
#endif
};

namespace host {
using namespace ooa;
namespace {
ooa_status fail(ooa_truehd_reader& r, ooa_status code, const char* message, uint32_t stage,
                std::optional<uint64_t> offset = {}) {
    auto& d = r.diagnostic;
    d.status = code;
    d.stage = stage;
    d.epoch = r.epoch;
    d.byte_known = offset.has_value();
    d.source_byte_offset = offset.value_or(0);
    d.message = message;
    return code;
}

ooa_status stream_error(ooa_truehd_reader& r, std::string_view reason, uint64_t offset) {
    // The native reader's error names are static, null-terminated literals.
    if (reason == "truncated_unit" || reason == "empty_stream")
        return fail(r, OOA_TRUNCATED, reason.data(), OOA_STAGE_FRAMING, offset);
    if (reason == "unsupported_oamd_duration" || reason == "unsupported_oamd_clock" ||
        reason == "uninterpreted_extra")
        return fail(r, OOA_UNSUPPORTED, reason.data(), OOA_STAGE_CARRIER, offset);
    if (reason.starts_with("unsupported_") || reason == "requires_48khz")
        return fail(r, OOA_UNSUPPORTED, reason.data(), OOA_STAGE_BASE, offset);
    if (reason == "missing_fourth_presentation")
        return fail(r, OOA_NOT_FOUND, reason.data(), OOA_STAGE_CARRIER, offset);
    if (reason == "missing_oamd_offset" || reason == "missing_embedded_oamd" ||
        reason == "missing_oamd_objects" || reason == "ambiguous_oamd_objects" ||
        reason == "conflicting_oamd_time" || reason == "unverified_oamd_slots")
        return fail(r, OOA_BINDING_UNRESOLVED, reason.data(), OOA_STAGE_BINDING, offset);
    return fail(r, OOA_CORRUPT, reason.data(), OOA_STAGE_BASE, offset);
}

void source_au(ooa_truehd_block& block, const auto& au) {
    block.source_byte_offset = au.byte_offset;
    block.substream_mask = au.substream_mask;
    block.source_sample_rate = block.sample_rate;
    block.source_frames = au.frames;
    block.source_sample = static_cast<int64_t>(au.output_sample);
}

#ifdef OOA_HAVE_TRUEHD_RENDERER
ooa_status setup_renderer(ooa_truehd_reader& r, const ooa_truehd_config& c) {
    ooa_render_config selection{};
    selection.profile = OOA_OAMD_PROFILE;
    if (c.layout == OOA_TRUEHD_CUSTOM) {
        selection.layout = OOA_LAYOUT_CUSTOM;
        selection.speakers = c.speakers;
    } else {
        selection.layout = c.layout == OOA_BINAURAL ? OOA_7_1_4 : c.layout;
    }
    OamdRenderConfig config{};
    if (auto status = render_target(selection, config.target); status != OOA_OK) return status;
    config.sample_rate = 48000;
    config.epoch = c.epoch;
    if (c.native_profile_known) config.profile = static_cast<OamdRenderProfile>(c.native_profile);
    if (c.cold_start_first_target) config.cold_start = OamdColdStart::first_target;
    if (c.screen_known) {
        const auto& p = c.screen_bottom_left;
        config.screen = OamdTargetScreen{{p.x, p.y, p.z}, c.screen_width, c.screen_height};
    }
#ifdef OOA_ISF_HEADER
    config.isf_matrices = etsi_ts103190::isf_matrices;
#endif
    for (size_t i = 0; i < config.target.size(); ++i)
        r.roles[i] = static_cast<uint32_t>(config.target[i].role);
    if (c.layout == OOA_BINAURAL) {
#ifdef OOA_HAVE_SCENE_BINAURAL
        SceneBinauralConfig ears;
        ears.rendered_bed = true;
        ears.retain_bed_history = (c.required_flags & OOA_TRUEHD_CLONEABLE) != 0;
        ears.retain_head_poses = (c.required_flags & OOA_TRUEHD_CLONE_HEAD_POSES) != 0;
        ears.epoch = c.epoch;
        if (c.required_flags & OOA_TRUEHD_EXTERNAL_FILTERS) {
            const auto count = c.binaural_values_per_ear;
            const auto length = count / detail::sh_components;
            if (!ExternalBinauralFilters::valid_size(length, count)) return OOA_INVALID_ARGUMENT;
            detail::ShFilterBank bank{length, {c.binaural_left_acn, c.binaural_left_acn + count},
                                             {c.binaural_right_acn, c.binaural_right_acn + count}};
            ears.sample_rate = c.binaural_sample_rate;
            ears.filters = "truehd-external";
            ears.external_filters.push_back(std::make_shared<const ExternalBinauralFilters>(
                ears.filters, std::move(bank), HrtfProvenance{}, 0, 1.0, 0, ears.sample_rate));
        } else if (c.binaural_filters) {
            ears.filters = c.binaural_filters;
        }
        auto setup = SceneBinauralRenderer::create(ears);
        if (setup.error == RenderError::unknown_binaural_filters) return OOA_INVALID_ARGUMENT;
        if (!setup.renderer) return OOA_DEPENDENCY_ERROR;
        r.ears = std::move(setup.renderer);
        r.bed = config.target;
#else
        return OOA_UNSUPPORTED;
#endif
    }
    auto clock = TruehdEvolutionClock::unambiguous;
    if (c.required_flags & OOA_TRUEHD_EVOLUTION_PCM) clock = TruehdEvolutionClock::pcm;
    if (c.required_flags & OOA_TRUEHD_EVOLUTION_48K) clock = TruehdEvolutionClock::metadata_48k;
    auto setup = TruehdRenderer::create_native(std::move(config), c.assume_au_offset != 0, clock);
    if (setup.error == OamdRenderError::invalid_screen || setup.error == OamdRenderError::invalid_layout)
        return OOA_INVALID_ARGUMENT;
    if (!setup.renderer) return OOA_UNSUPPORTED;
    r.renderer = std::move(setup.renderer);
    return OOA_OK;
}

#ifdef OOA_HAVE_SCENE_BINAURAL
ooa_status headphone_block(ooa_truehd_reader& r, RenderResult audio, ooa_truehd_block& block) {
    if (!audio.audio)
        return fail(r, OOA_DEPENDENCY_ERROR, "binaural_render_failed", OOA_STAGE_OAR_RENDER);
    r.filtered = std::move(audio.audio);
    for (unsigned ch = 0; ch < 2; ++ch) r.planes[ch] = r.filtered->planes[ch].data();
    block.sample_rate = r.filtered->info.sample_rate;
    block.output_sample = r.filtered->info.start_sample;
    block.channels = 2;
    block.frames = r.filtered->info.sample_count;
    block.delay_samples = r.headphone_bed.delay_samples(*r.ears);
    return OOA_OK;
}
#endif

ooa_status render_block(ooa_truehd_reader& r, const auto& result, uint32_t* consumed, ooa_truehd_block& block) {
    if (consumed) *consumed = static_cast<uint32_t>(result.consumed_bytes);
    if (result.status == TruehdStatus::error) {
        if (result.render_error == OamdRenderError::none)
            return stream_error(r, result.error, result.byte_offset);
        r.diagnostic.detail = static_cast<int32_t>(result.render_error);
        const auto code = result.render_error == OamdRenderError::numeric_overflow ? OOA_DEPENDENCY_ERROR :
                          result.render_error == OamdRenderError::missing_metadata ? OOA_BINDING_UNRESOLVED :
                          OOA_UNSUPPORTED;
        return fail(r, code, result.error.data(), OOA_STAGE_OAMD_RENDER, result.byte_offset);
    }
    if (result.status == TruehdStatus::need_input) return OOA_NEED_INPUT;
    block.presentation = OOA_TRUEHD_FOURTH;
    if (result.status == TruehdStatus::end) {
#ifdef OOA_HAVE_SCENE_BINAURAL
        if (r.ears) {
            block.filter_tail = 1;
            return headphone_block(r, r.headphone_bed.flush(*r.ears, r.epoch, r.bed), block);
        }
#endif
        return OOA_END;
    }
    source_au(block, result);
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (r.ears) {
        if (!(r.flags & OOA_TRUEHD_BINAURAL_96K) && block.sample_rate != r.ears->filters().sample_rate)
            return fail(r, OOA_UNSUPPORTED, "binaural_sample_rate_mismatch", OOA_STAGE_OAR_RENDER, result.byte_offset);
        return headphone_block(r, r.headphone_bed.process(*r.ears, result, r.bed), block);
    }
#endif
    block.frames = result.frames;
    block.channels = result.channels;
    block.output_sample = block.source_sample;
    for (unsigned ch = 0; ch < block.channels; ++ch) r.planes[ch] = result.planes[ch].data();
    block.speaker_roles = r.roles.data();
    return OOA_OK;
}
#endif

ooa_status decode_block(ooa_truehd_reader& r, std::span<const uint8_t> bytes, uint32_t* consumed,
                        ooa_truehd_block& block) {
    auto au = consumed ? r.decoder->push(bytes) : r.decoder->finish();
    if (consumed) *consumed = static_cast<uint32_t>(au.consumed_bytes);
    if (au.status == TruehdStatus::error) return stream_error(r, au.error, au.byte_offset);
    if (au.status == TruehdStatus::need_input) return OOA_NEED_INPUT;
    if (au.status == TruehdStatus::end) return OOA_END;
    if (!(r.flags & (OOA_TRUEHD_NATIVE_RATES | OOA_TRUEHD_FOURTH_96K)) && au.sample_rate != 48000)
        return stream_error(r, "requires_48khz", au.byte_offset);
    block.sample_rate = au.sample_rate;
    source_au(block, au);
    block.output_sample = block.source_sample;
    block.frames = au.frames;
    block.channels = au.channels;
    block.presentation = au.presentation;
    block.uninterpreted_extra = au.uninterpreted_extra;
    auto& signals = std::get<ooa_truehd_reader::Signals>(r.pcm);
    for (unsigned ch = 0; ch < au.channels; ++ch) {
        if (au.presentation == OOA_TRUEHD_FOURTH) r.slots[ch] = slot_identity(au.fourth_slots[ch]);
        else r.roles[ch] = static_cast<uint32_t>(au.speakers[ch]);
        for (unsigned i = 0; i < au.frames; ++i)
            signals[ch][i] = static_cast<float>(au.pcm[i * au.channels + ch]) * 0x1p-23f;
        r.planes[ch] = signals[ch].data();
    }
    if (au.presentation == OOA_TRUEHD_FOURTH) block.slots = r.slots.data();
    else block.speaker_roles = r.roles.data();
    if (au.oamd) {
        r.payload = std::move(au.oamd->frame.payload);
        block.oamd = r.payload.data();
        block.oamd_bytes = static_cast<uint32_t>(r.payload.size());
        block.offset_known = au.oamd->config.sample_offset.has_value();
        block.sample_offset = au.oamd->config.sample_offset.value_or(0);
    }
    return OOA_OK;
}

ooa_status advance(ooa_truehd_reader* r, std::span<const uint8_t> bytes, uint32_t* consumed,
                   ooa_truehd_block* out) noexcept {
    if (!r || !out) return OOA_INVALID_ARGUMENT;
    if (out->struct_size < OOA_END_FIELD(ooa_truehd_block, planes)) return OOA_ABI_MISMATCH;
    if (r->diagnostic.status != OOA_OK) return r->diagnostic.status;
    if (r->ended) return consumed ? OOA_INVALID_STATE : OOA_END;
    ooa_truehd_block block{};
    block.epoch = r->epoch;
    block.sample_rate = 48000;
    block.layout = r->layout;
    block.planes = r->planes.data();
    const auto status = guarded([&] {
#ifdef OOA_HAVE_TRUEHD_RENDERER
        if (r->renderer) {
            if (r->flags & (OOA_TRUEHD_RENDER_96K | OOA_TRUEHD_BINAURAL_96K | OOA_TRUEHD_EXTERNAL_FILTERS)) {
                const auto& result = r->pcm.emplace<TruehdNativeRenderResult>(
                    consumed ? r->renderer->push_native(bytes) : r->renderer->finish_native());
                block.sample_rate = result.sample_rate;
                return render_block(*r, result, consumed, block);
            }
            const auto& result = r->pcm.emplace<TruehdRenderResult>(
                consumed ? r->renderer->push(bytes) : r->renderer->finish());
            return render_block(*r, result, consumed, block);
        }
#endif
        return decode_block(*r, bytes, consumed, block);
    });
    if (status < OOA_OK && r->diagnostic.status == OOA_OK)
        return fail(*r, status, "truehd_worker_failure", OOA_STAGE_HOST_DELIVERY);
    if (!consumed) r->ended = true;
    return status == OOA_OK ? output(out, block) : status;
}
} // namespace

ooa_status OOA_CALL truehd_create(const ooa_truehd_config* config, ooa_truehd_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_truehd_config c{};
    if (const auto s = input(config, c, OOA_END_FIELD(ooa_truehd_config, layout)); s != OOA_OK) return s;
    constexpr uint32_t clocks = OOA_TRUEHD_EVOLUTION_PCM | OOA_TRUEHD_EVOLUTION_48K;
    constexpr uint32_t rate_flags = OOA_TRUEHD_NATIVE_RATES | OOA_TRUEHD_FOURTH_96K | OOA_TRUEHD_RENDER_96K |
                                    OOA_TRUEHD_BINAURAL_96K | OOA_TRUEHD_EXTERNAL_FILTERS | clocks;
    if (c.required_flags & ~(rate_flags | OOA_TRUEHD_CLONEABLE | OOA_TRUEHD_CLONE_HEAD_POSES))
        return OOA_UNSUPPORTED;
    if (c.required_flags & OOA_TRUEHD_CLONE_HEAD_POSES) c.required_flags |= OOA_TRUEHD_CLONEABLE;
    if ((c.required_flags & OOA_TRUEHD_CLONEABLE) && c.layout != OOA_BINAURAL) return OOA_INVALID_ARGUMENT;
    if (const auto requested = c.required_flags & rate_flags) {
        if (c.layout == OOA_TRUEHD_SIGNALS) {
            const auto flag = c.presentation == OOA_TRUEHD_FOURTH ? OOA_TRUEHD_FOURTH_96K : OOA_TRUEHD_NATIVE_RATES;
            if (requested != flag) return OOA_INVALID_ARGUMENT;
        } else if (c.layout == OOA_BINAURAL) {
            if (!truehd_binaural_flags(requested)) return OOA_INVALID_ARGUMENT;
        } else if (!truehd_speaker_rates(requested)) {
            return OOA_INVALID_ARGUMENT;
        }
    }
    if (c.presentation > OOA_TRUEHD_AUTO || c.screen_known > 1 || c.cold_start_first_target > 1 ||
        c.assume_au_offset > 1 || (c.layout && c.presentation != OOA_TRUEHD_FOURTH) ||
        (c.layout != OOA_BINAURAL && c.binaural_filters)) return OOA_INVALID_ARGUMENT;
    if (c.required_flags & OOA_TRUEHD_EXTERNAL_FILTERS) {
        if (c.struct_size < OOA_END_FIELD(ooa_truehd_config, binaural_sample_rate)) return OOA_ABI_MISMATCH;
        if (!c.binaural_left_acn || !c.binaural_right_acn || c.binaural_filters) return OOA_INVALID_ARGUMENT;
        const bool decimate = (c.required_flags & OOA_TRUEHD_BINAURAL_96K) != 0;
        if (c.binaural_sample_rate == 96000) {
            if (decimate) return OOA_INVALID_ARGUMENT;
        } else if (c.binaural_sample_rate == 48000) {
            if (!decimate && (c.required_flags & clocks)) return OOA_INVALID_ARGUMENT;
        } else {
            return OOA_INVALID_ARGUMENT;
        }
    } else if (c.binaural_left_acn || c.binaural_right_acn || c.binaural_values_per_ear || c.binaural_sample_rate) {
        return OOA_INVALID_ARGUMENT;
    }
    if (const auto s = validate_native_selection(c, c.layout != 0); s != OOA_OK) return s;
    if (c.layout == OOA_TRUEHD_CUSTOM) {
        if (c.struct_size < OOA_END_FIELD(ooa_truehd_config, speakers)) return OOA_ABI_MISMATCH;
        if (!c.native_profile_known || c.native_profile != OOA_NATIVE_RENDER_OOA_POLAR_V1)
            return OOA_UNSUPPORTED;
    } else if (c.speakers.count) {
        return OOA_INVALID_ARGUMENT;
    }
    if (c.screen_known && c.struct_size < OOA_END_FIELD(ooa_truehd_config, screen_height))
        return OOA_ABI_MISMATCH;
    if (!c.layout && (c.screen_known || c.cold_start_first_target || c.assume_au_offset)) return OOA_INVALID_ARGUMENT;
    return guarded([&]() -> ooa_status {
        auto r = std::make_unique<ooa_truehd_reader>();
        r->layout = c.layout;
        r->flags = c.required_flags;
        r->epoch = c.epoch;
        if (!c.layout) {
            r->decoder = std::make_unique<TruehdDecoder>(static_cast<TruehdPresentation>(c.presentation));
        } else {
#ifdef OOA_HAVE_TRUEHD_RENDERER
            if (auto s = setup_renderer(*r, c); s != OOA_OK) return s;
#else
            return OOA_UNSUPPORTED;
#endif
        }
        *out = r.release();
        return OOA_OK;
    });
}

void OOA_CALL truehd_destroy(ooa_truehd_reader* r) noexcept { delete r; }

ooa_status OOA_CALL truehd_push(ooa_truehd_reader* r, const uint8_t* data, uint32_t count,
                                uint32_t* consumed, ooa_truehd_block* out) noexcept {
    if (!consumed) return OOA_INVALID_ARGUMENT;
    *consumed = 0;
    if (count && !data) return OOA_INVALID_ARGUMENT;
    return advance(r, {data, count}, consumed, out);
}
ooa_status OOA_CALL truehd_finish(ooa_truehd_reader* r, ooa_truehd_block* out) noexcept {
    return advance(r, {}, nullptr, out);
}
ooa_status OOA_CALL truehd_reset(ooa_truehd_reader* r, uint64_t epoch) noexcept {
    if (!r) return OOA_INVALID_ARGUMENT;
    if (r->decoder) r->decoder->reset();
#ifdef OOA_HAVE_TRUEHD_RENDERER
    if (r->renderer) r->renderer->reset(epoch);
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (r->ears) r->ears->reset(epoch);
    r->headphone_bed = {};
#endif
#endif
    r->epoch = epoch;
    r->diagnostic = {};
    r->ended = false;
    return OOA_OK;
}
ooa_status OOA_CALL truehd_clone(const ooa_truehd_reader* source, uint64_t epoch, ooa_truehd_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    if (!source) return OOA_INVALID_ARGUMENT;
    if (source->layout == OOA_BINAURAL && !(source->flags & OOA_TRUEHD_CLONEABLE)) return OOA_UNSUPPORTED;
    if (source->ended || source->diagnostic.status != OOA_OK) return OOA_INVALID_STATE;
    return guarded([&]() -> ooa_status {
        auto r = std::make_unique<ooa_truehd_reader>();
        r->epoch = epoch;
        r->layout = source->layout;
        r->flags = source->flags;
        r->roles = source->roles;
        if (source->decoder) r->decoder = std::make_unique<TruehdDecoder>(*source->decoder);
#ifdef OOA_HAVE_TRUEHD_RENDERER
        if (source->renderer) r->renderer = source->renderer->clone(epoch);
#ifdef OOA_HAVE_SCENE_BINAURAL
        if (source->ears) {
            r->ears = source->ears->clone(epoch);
            if (!r->ears) return OOA_UNSUPPORTED;
            r->bed = source->bed;
            r->headphone_bed = source->headphone_bed;
        }
#endif
#endif
        *out = r.release();
        return OOA_OK;
    });
}
ooa_status OOA_CALL truehd_add_head_pose(ooa_truehd_reader* r, const ooa_head_pose* pose) noexcept {
    ooa_head_pose p{};
    const auto s = input(pose, p, OOA_END_FIELD(ooa_head_pose, z));
    if (s != OOA_OK) return s;
    if (!r || p.reserved) return OOA_INVALID_ARGUMENT;
    if (r->layout != OOA_BINAURAL) return OOA_UNSUPPORTED;
    if (r->diagnostic.status != OOA_OK) return r->diagnostic.status;
    if (r->ended) return OOA_INVALID_STATE;
#if defined(OOA_HAVE_TRUEHD_RENDERER) && defined(OOA_HAVE_SCENE_BINAURAL)
    // Poses follow the input to the headphone FIRs, before delivery delay.
    return guarded([&] {
        return r->ears->add_head_pose(p.sample, {p.w, p.x, p.y, p.z}) == ooa::RenderError::none
                   ? OOA_OK : OOA_INVALID_ARGUMENT;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL truehd_diagnostic(const ooa_truehd_reader* r, ooa_diagnostic* out) noexcept {
    if (!r) return OOA_INVALID_ARGUMENT;
    return output(out, r->diagnostic);
}
} // namespace host
