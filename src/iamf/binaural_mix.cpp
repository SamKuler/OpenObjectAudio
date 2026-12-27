// SPDX-License-Identifier: Apache-2.0
#include "binaural_mix.hpp"
#include "channel_layout.hpp"
#include "../renderers/external_hrtf.hpp"

extern "C" {
#include <audio_renderer_base.h>
#include <oar_utils.h>
}

#include <obr/ambisonic_binaural_decoder/fft_manager.h>
#include <obr/ambisonic_binaural_decoder/sh_hrir_creator.h>
#include <obr/ambisonic_encoder/ambisonic_encoder.h>
#include <obr/ambisonic_rotator/ambisonic_rotator.h>
#include <obr/common/ambisonic_utils.h>
#include <obr/renderer/audio_element_config.h>

#include <algorithm>
#include <string>

namespace ooa::iamf_detail {
namespace {

// OBR interpolates each encoding column linearly over the block. For
// mono, evaluate the column on a two-sample unit signal and apply the
// ramp across each plane. OBR chooses the start, including its motion
// thresholds, near-field attenuation and initial position.
struct MonoEncoding {
    obr::AudioBuffer unity{1, 2};
    obr::AudioBuffer start{obr::GetNumPeriphonicComponents(obr::kDefaultBinauralFiltersAmbisonicOrder), 2};
    obr::AudioBuffer target{start.num_channels(), 2};
    std::vector<float> fraction;

    explicit MonoEncoding(std::size_t block) : fraction(block) {
        unity[0][0] = unity[0][1] = 1.f;
        for (std::size_t i = 0; i < block; ++i)
            fraction[i] = static_cast<float>(i) / static_cast<float>(block - 1);
    }

    void add(obr::AmbisonicEncoder& encoder, const float* input, obr::AudioBuffer& field) {
        encoder.ProcessPlanarAudioData(unity, &start);
        // The first call advances the encoder. Its final sample rounds
        // start + (target - start), so read the settled target directly.
        encoder.ProcessPlanarAudioData(unity, &target);
        for (std::size_t c = 0; c < field.num_channels(); ++c) {
            const float from = start[c][0], delta = target[c][0] - from;
            float* out = field[c].begin();
            for (std::size_t i = 0; i < fraction.size(); ++i) {
                const float step = fraction[i] * delta;
                const float sample = (from + step) * input[i];
                out[i] += sample;
            }
        }
    }
};

struct Source {
    obr::AudioBuffer samples;
    std::optional<obr::AmbisonicEncoder> encoder;
    float offset;

    Source(const IamfElementInfo& info, std::size_t block, const ChannelLayout* bed)
        : samples(info.channels, block), offset(db_to_linear_float32(static_cast<float>(info.gain_offset_db.value_or(0)))) {
        if (info.type == IamfElementType::scene_based) return; // Already ACN/SN3D.
        encoder.emplace(info.channels, obr::kDefaultBinauralFiltersAmbisonicOrder);
        if (bed) {
            obr::AudioElementConfig layout(bed->binaural);
            const auto& speakers = layout.GetLoudspeakerChannels();
            for (std::size_t i = 0; i < speakers.size(); ++i)
                encoder->SetSource(i, 1.f, speakers[i].GetAzimuth(), speakers[i].GetElevation(), speakers[i].GetDistance());
        }
    }

    void feed(const float* input, const oar_metadata_t* position) {
        for (auto& channel : samples) {
            for (auto& sample : channel) sample = *input++ * offset;
        }
        if (!position) return;
        oar_metadata_t polar{};
        metadata_constant_polar_positions_fill(&polar, position, 0, static_cast<std::uint32_t>(samples.num_frames()));
        for (std::size_t i = 0; i < samples.num_channels(); ++i) {
            auto p = polar.object_positions.polar_positions[i];
            obr::UnwrapAzimuthElevation(p.azimuth, p.elevation);
            encoder->SetSource(i, 1.f, p.azimuth, p.elevation, p.distance);
        }
    }

    void accumulate(obr::AudioBuffer& field, obr::AudioBuffer& scratch, MonoEncoding& mono) {
        if (!encoder) {
            field += samples;
        } else if (samples.num_channels() == 1) {
            mono.add(*encoder, samples[0].begin(), field);
        } else {
            encoder->ProcessPlanarAudioData(samples, &scratch);
            field += scratch;
        }
    }
};

// One immutable pair of ear spectra per (order, profile). Each channel
// holds a partition in the FFT manager's native PFFFT format.
struct Filters {
    const std::size_t parts;
    obr::AudioBuffer spectra;
    obr::AudioBuffer field, scratch; // Reused by all IDs, on the same serial worker.

    Filters(int order, std::uint32_t profile, std::size_t length, std::size_t block, obr::FftManager& fft,
            const detail::ShFilterBank& external)
        : parts((length + block - 1) / block),
          spectra(2 * parts * obr::GetNumPeriphonicComponents(order), fft.GetFftSize()),
          field(obr::GetNumPeriphonicComponents(order), block), scratch(field.num_channels(), block) {
        obr::AudioBuffer chunk(1, block);
        const auto partition = [&](std::size_t ear, std::size_t c, const float* response) {
            for (std::size_t p = 0; p < parts; ++p) {
                const auto size = std::min(block, length - p * block);
                std::copy_n(response + p * block, size, chunk[0].begin());
                std::fill(chunk[0].begin() + size, chunk[0].end(), 0.f);
                fft.FreqFromTimeDomain(chunk[0], &spectra[2 * (p * field.num_channels() + c) + ear]);
            }
        };
        if (external.length) {
            // ACN orders are nested. A lower-order scene occupies the
            // first (order + 1)^2 rows of the supplied third-order bank.
            for (std::size_t c = 0; c < field.num_channels(); ++c) {
                partition(0, c, external.left.data() + c * length);
                partition(1, c, external.right.data() + c * length);
            }
            return;
        }
        const auto name = std::to_string(order) + "OA" +
                          (profile == ck_direct ? "Direct" : profile == ck_reverberant ? "Reverberant" : "Ambient");
        obr::Resampler resampler;
        for (std::size_t ear = 0; ear < 2; ++ear) {
            const auto h = obr::CreateShHrirsFromAssets(name + (ear ? "R" : "L"), 48000, &resampler);
            for (std::size_t c = 0; c < field.num_channels(); ++c) partition(ear, c, (*h)[c].begin());
        }
    }
};

struct Field {
    Filters& filters;
    obr::AmbisonicRotator rotator;
    std::vector<Source*> world, locked;

    Field(Filters& bank, int order) : filters(bank), rotator(order) {}

    void encode(const std::optional<quaternion_t>& pose, MonoEncoding& mono) {
        auto& field = filters.field;
        field.Clear();
        for (auto* s : world) s->accumulate(field, filters.scratch, mono);
        if (pose && !world.empty()) {
            const auto& q = *pose;
            rotator.Process(obr::WorldRotation(q.w, -q.x, -q.y, -q.z), field, &field);
        } else {
            rotator.MarkAudioRendered();
        }
        for (auto* s : locked) s->accumulate(field, filters.scratch, mono);
    }
};

using Key = std::pair<int, std::uint32_t>;

struct Stem {
    std::map<Key, Field> fields;
    obr::AudioBuffer future, overlap;

    Stem(std::size_t slots, std::size_t fft_size, std::size_t block)
        : future(2 * slots, fft_size), overlap(2, block) {
        future.Clear();
        overlap.Clear();
    }
};

} // namespace

void BinauralGain::hold(std::uint32_t samples, std::uint32_t begin, std::uint32_t end) {
    db.resize(samples);
    std::fill_n(db.begin(), begin, held_db);
    if (begin < end) held_db = db[end - 1];
    std::fill(db.begin() + end, db.end(), held_db);
}

struct BinauralMix::State {
    const std::size_t block, slots;
    obr::FftManager fft;
    obr::AudioBuffer work;
    MonoEncoding mono;
    std::map<Key, Filters> filters;
    std::map<std::uint32_t, Source> sources;
    std::map<std::uint32_t, Stem> stems;
    std::size_t next{};
    bool fed{};

    State(std::size_t samples, std::size_t longest_filter)
        : block(samples), slots((longest_filter + samples - 1) / samples), fft(samples),
          // Batch up to one spectrum per partition to bound the scratch
          // space by one ear's history. The inverse always needs both ears.
          work(std::clamp<std::size_t>(slots, 2, obr::GetNumPeriphonicComponents(obr::kMaxSupportedAmbisonicOrder)),
               fft.GetFftSize()),
          mono(samples) {}

    // Input block q through partition p reaches block q+p. Accumulating
    // those two output spectra now keeps just two channels of history per
    // ID, regardless of the number of ACN channels or filter sets it uses.
    void convolve(const Filters& bank, Stem& stem) {
        const auto channels = bank.field.num_channels();
        // Consecutive ACN components update the same pair of output
        // spectra, with adjacent filters stored in that order.
        for (std::size_t first = 0; first < channels; first += work.num_channels()) {
            const auto count = std::min(work.num_channels(), channels - first);
            for (std::size_t j = 0; j < count; ++j)
                fft.FreqFromTimeDomain(bank.field[first + j], &work[j]);
            for (std::size_t p = 0; p < bank.parts; ++p) {
                const auto slot = (next + p) % slots;
                auto& left = stem.future[2 * slot];
                auto& right = stem.future[2 * slot + 1];
                for (std::size_t j = 0; j < count; ++j) {
                    const auto k = 2 * (p * channels + first + j);
                    fft.FreqDomainConvolution(work[j], bank.spectra[k], &left);
                    fft.FreqDomainConvolution(work[j], bank.spectra[k + 1], &right);
                }
            }
        }
    }

    void mix(Stem& stem, std::span<const float> db, std::span<float> output) {
        for (std::size_t ear = 0; ear < 2; ++ear) {
            auto& spectrum = stem.future[2 * next + ear];
            fft.TimeFromFreqDomain(spectrum, &work[ear]);
            spectrum.Clear();
        }
        for (std::size_t i = 0; i < block; ++i) {
            const float gain = db_to_linear_float32(db[i]);
            for (std::size_t ear = 0; ear < 2; ++ear) {
                auto& overlap = stem.overlap[ear][i];
                output[ear * block + i] += (work[ear][i] + overlap) * gain;
                overlap = work[ear][block + i];
            }
        }
    }
};

BinauralMix::BinauralMix(std::uint32_t block, std::uint32_t longest_filter)
    : state_(std::make_unique<State>(block, longest_filter)) {}

BinauralMix::~BinauralMix() = default;

void BinauralMix::add(const IamfElementInfo& info, const ChannelLayout* bed, int order, std::uint32_t length,
                      const detail::ShFilterBank& external) {
    auto& s = *state_;
    const Key key{order, external.length ? ExternalBinauralFilters::no_iamf_profile : info.binaural_filter_profile};
    auto& filters = s.filters.try_emplace(key, order, key.second, length, s.block, s.fft, external).first->second;
    auto& stem = s.stems.try_emplace(info.mix_gain_parameter_id, s.slots, s.fft.GetFftSize(), s.block).first->second;
    auto& field = stem.fields.try_emplace(key, filters, order).first->second;
    auto& sources = info.headphones_rendering_mode == ck_head_locked ? field.locked : field.world;
    sources.push_back(&s.sources.try_emplace(info.id, info, s.block, bed).first->second);
}

void BinauralMix::feed(std::uint32_t element, const float* input, const oar_metadata_t* position) {
    state_->sources.at(element).feed(input, position);
    state_->fed = true;
}

void BinauralMix::render(const std::optional<quaternion_t>& pose, const std::map<std::uint32_t, BinauralGain>& gains,
                         std::span<float> output) {
    auto& s = *state_;
    for (auto& [id, stem] : s.stems) {
        if (s.fed) {
            for (auto& [key, field] : stem.fields) {
                field.encode(pose, s.mono);
                s.convolve(field.filters, stem);
            }
        }
        s.mix(stem, gains.at(id).db, output);
    }
    s.next = (s.next + 1) % s.slots;
    s.fed = false;
}

} // namespace ooa::iamf_detail
