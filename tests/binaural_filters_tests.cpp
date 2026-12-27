// SPDX-License-Identifier: Apache-2.0
// The named binaural filter sets: the registry and the manifest
// (third_party/oar/binaural-filters.json) against the WAVE data linked from
// liboar, and the renderer's impulse responses against that data, for each
// Ambisonic component and for objects.
#include "ooa/oar_renderer.hpp"

#include <absl/types/span.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>

// liboar's embedded files (binaural_filters_*.cc); it installs no header for them.
#define OOA_FILTER_FILES(order) \
    absl::Span<const unsigned char> BinauralFilters##order##OAAmbientL(); \
    absl::Span<const unsigned char> BinauralFilters##order##OAAmbientR(); \
    absl::Span<const unsigned char> BinauralFilters##order##OADirectL(); \
    absl::Span<const unsigned char> BinauralFilters##order##OADirectR(); \
    absl::Span<const unsigned char> BinauralFilters##order##OAReverberantL(); \
    absl::Span<const unsigned char> BinauralFilters##order##OAReverberantR();
namespace obr::filter_files {
OOA_FILTER_FILES(1)
OOA_FILTER_FILES(2)
OOA_FILTER_FILES(3)
OOA_FILTER_FILES(4)
} // namespace obr::filter_files

namespace {
using namespace ooa;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

using File = absl::Span<const unsigned char>;
constexpr std::uint32_t rate = 48000, block = 512;

// Orders 1 to 4, left and right, of the sets in registry order.
std::array<std::array<File, 8>, 3> linked_files() {
    using namespace obr::filter_files;
#define OOA_FILES(set) \
    {BinauralFilters1OA##set##L(), BinauralFilters1OA##set##R(), BinauralFilters2OA##set##L(), \
     BinauralFilters2OA##set##R(), BinauralFilters3OA##set##L(), BinauralFilters3OA##set##R(), \
     BinauralFilters4OA##set##L(), BinauralFilters4OA##set##R()}
    return {{OOA_FILES(Ambient), OOA_FILES(Direct), OOA_FILES(Reverberant)}};
}

// FIPS 180-4.
class Sha256 {
public:
    void update(File data) {
        for (const unsigned char byte : data) {
            buffer_[length_++ % 64] = byte;
            if (length_ % 64 == 0) compress();
        }
    }
    std::string hex() {
        const std::uint64_t bits = length_ * 8;
        const unsigned char one = 0x80, zero = 0;
        update({&one, 1});
        while (length_ % 64 != 56) update({&zero, 1});
        for (int shift = 56; shift >= 0; shift -= 8) {
            const auto byte = static_cast<unsigned char>(bits >> shift);
            update({&byte, 1});
        }
        std::string out;
        for (const auto word : state_)
            for (int shift = 28; shift >= 0; shift -= 4) out += "0123456789abcdef"[word >> shift & 15];
        return out;
    }

private:
    void compress() {
        // The fractional parts of the cube roots of the first 64 primes.
        static const auto constants = [] {
            std::array<std::uint32_t, 64> k{};
            unsigned found = 0;
            for (unsigned n = 2; found < 64; ++n) {
                bool prime = true;
                for (unsigned d = 2; d * d <= n; ++d) prime = prime && n % d != 0;
                if (!prime) continue;
                // floor(2^32 * cbrt(n)) by integer search, modulo 2^32.
                const auto whole = static_cast<std::uint64_t>(std::cbrt(double(n)));
                std::uint64_t low = whole << 32, high = (whole + 1) << 32;
                while (high - low > 1) {
                    const std::uint64_t mid = low + (high - low) / 2;
                    // mid^3 <= n * 2^96, compared in 16-bit limbs.
                    std::array<std::uint64_t, 8> product{1};
                    for (int factor = 0; factor < 3; ++factor) {
                        std::array<std::uint64_t, 8> next{};
                        for (int i = 0; i < 8; ++i)
                            for (int j = 0; j < 4 && i + j < 8; ++j)
                                next[i + j] += product[i] * (mid >> (16 * j) & 0xffff);
                        std::uint64_t carry = 0;
                        for (auto& limb : next) {
                            limb += carry;
                            carry = limb >> 16;
                            limb &= 0xffff;
                        }
                        product = next;
                    }
                    const std::uint64_t top = product[6] | product[7] << 16;
                    (top < n ? low : high) = mid;
                }
                k[found++] = static_cast<std::uint32_t>(low);
            }
            return k;
        }();
        std::array<std::uint32_t, 64> w{};
        for (int i = 0; i < 16; ++i)
            for (int b = 0; b < 4; ++b) w[i] = w[i] << 8 | buffer_[4 * i + b];
        for (int i = 16; i < 64; ++i) {
            const auto s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ w[i - 15] >> 3;
            const auto s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ w[i - 2] >> 10;
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = state_;
        for (int i = 0; i < 64; ++i) {
            const auto s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const auto t1 = h + s1 + ((e & f) ^ (~e & g)) + constants[i] + w[i];
            const auto s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const auto t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
            h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        const std::array<std::uint32_t, 8> sum{a, b, c, d, e, f, g, h};
        for (int i = 0; i < 8; ++i) state_[i] += sum[i];
    }
    std::array<std::uint32_t, 8> state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<unsigned char, 64> buffer_{};
    std::uint64_t length_{};
};

std::string digest(File data) {
    Sha256 sha;
    sha.update(data);
    return sha.hex();
}

struct Wave {
    std::uint32_t tag{}, channels{}, rate{}, bits{};
    std::vector<std::vector<double>> planes; // x / 32767 as liboar converts them, per channel.
};

Wave read_wave(File file) {
    const auto word = [&](std::size_t at, int bytes) {
        std::uint32_t value = 0;
        for (int i = 0; i < bytes; ++i) value |= std::uint32_t(file[at + i]) << 8 * i;
        return value;
    };
    const auto is = [&](std::size_t at, const char* id) { return std::memcmp(file.data() + at, id, 4) == 0; };
    CHECK(file.size() >= 44 && is(0, "RIFF") && is(8, "WAVE") && is(12, "fmt ") && word(16, 4) == 16 && is(36, "data"));
    Wave w{word(20, 2), word(22, 2), word(24, 4), word(34, 2), {}};
    const auto size = word(40, 4);
    CHECK(size == file.size() - 44 && w.channels && size % (2 * w.channels) == 0);
    w.planes.assign(w.channels, std::vector<double>(size / 2 / w.channels));
    for (std::size_t n = 0; n < size / 2; ++n)
        w.planes[n % w.channels][n / w.channels] = static_cast<std::int16_t>(word(44 + 2 * n, 2)) / 32767.0;
    return w;
}

void registry(const char* manifest_path) {
    Sha256 abc;
    const unsigned char letters[]{'a', 'b', 'c'};
    abc.update(letters);
    CHECK(abc.hex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    std::ifstream input(manifest_path, std::ios::binary);
    const std::string manifest{std::istreambuf_iterator<char>(input), {}};
    CHECK(!manifest.empty());
    const auto sets = binaural_filter_sets();
    const auto files = linked_files();
    const std::array<std::string, 3> names{"ambient", "direct", "reverberant"};
    CHECK(sets.size() == 3);
    for (std::size_t s = 0; s < 3; ++s) {
        const auto& set = sets[s];
        CHECK(set.name == "oar-" + names[s] && set.iamf_profile == s && find_binaural_filter_set(set.name) == &set);
        CHECK(set.sample_rate == rate && set.ambisonic_order == 4 && !set.source.empty() && !set.description.empty());
        Sha256 whole;
        for (unsigned f = 0; f < 8; ++f) {
            const unsigned order = f / 2 + 1;
            const auto wave = read_wave(files[s][f]);
            CHECK(wave.tag == 1 && wave.bits == 16 && wave.rate == set.sample_rate);
            CHECK(wave.channels == (order + 1) * (order + 1) && wave.planes[0].size() == set.length);
            whole.update(files[s][f]);
            const auto entry = manifest.find("\"binaural_filters_" + std::to_string(order) + "_oa_" + names[s] +
                                             (f % 2 ? "_r.cc\"" : "_l.cc\""));
            CHECK(entry != std::string::npos);
            CHECK(manifest.find(digest(files[s][f]), entry) < manifest.find('}', entry));
        }
        CHECK(whole.hex() == set.sha256);
        const auto entry = manifest.find("\"" + std::string(set.name) + "\"");
        CHECK(entry != std::string::npos && manifest.find(std::string(set.sha256), entry) < manifest.find("\"files\"", entry));
    }
    CHECK(manifest.find("\"" + std::string(sets[0].source)) != std::string::npos);
    CHECK(find_binaural_filter_set(default_binaural_filter_set) == &sets[0]);
    CHECK(!find_binaural_filter_set("") && !find_binaural_filter_set("oar"));
}

IamfParameter constant(std::uint32_t id, IamfParameterType type, std::int64_t begin, std::array<double, 3> value) {
    IamfSubblock s;
    s.begin_sample = s.block_start_sample = begin;
    s.end_sample = begin + block;
    s.duration_ticks = block;
    s.count = 1;
    for (std::size_t c = 0; c < 3; ++c) s.values[0][c] = {value[c], value[c], 0, 0};
    IamfParameter p;
    p.id = id;
    p.rate = rate;
    p.type = type;
    p.subblocks.push_back(s);
    return p;
}

// The renderer's output for a unit impulse at sample 0 of one channel.
std::vector<std::vector<float>> impulse_response(IamfElementInfo info, std::uint32_t channel,
                                                 std::array<double, 3> position, std::string filters) {
    info.id = 10;
    info.sample_rate = rate;
    info.samples_per_frame = block;
    info.mix_gain_parameter_id = 30;
    info.headphones_rendering_mode = 1;
    const bool object = info.type == IamfElementType::object_based;
    if (object) info.position_parameter_id = 40;
    OarRendererConfig config{OarTarget::binaural, rate, block};
    OarDiagnostic d;
    const auto renderer = OarRenderer::create(config, std::span(&info, 1), d, filters);
    CHECK(renderer);
    IamfFrame f;
    f.info = {0, rate, 0, block, {}};
    IamfElementFrame e;
    e.element_id = 10;
    for (std::uint32_t c = 0; c < info.channels; ++c)
        e.planes.push_back({iamf_signal_id(10, c), std::vector<float>(block)});
    e.planes[channel].samples[0] = 1;
    e.mix_gain = constant(30, IamfParameterType::mix_gain, 0, {});
    if (object) e.position = constant(40, IamfParameterType::polar, 0, position);
    f.elements.push_back(std::move(e));
    std::vector<std::vector<float>> out, tail;
    CHECK(renderer->render(f, out) == OarStatus::ok && renderer->drain(tail) == OarStatus::ok);
    for (std::size_t ear = 0; ear < 2; ++ear) out[ear].insert(out[ear].end(), tail[ear].begin(), tail[ear].end());
    return out;
}

// Real spherical harmonics of orders 0 to 3, ACN order, SN3D.
std::array<double, 16> harmonics(double azimuth, double elevation) {
    const double a = azimuth * std::numbers::pi / 180, e = elevation * std::numbers::pi / 180;
    const double c = std::cos(e), s = std::sin(e);
    return {1, std::sin(a) * c, s, std::cos(a) * c,
            std::sqrt(3.0) / 2 * std::sin(2 * a) * c * c, std::sqrt(3.0) / 2 * std::sin(a) * std::sin(2 * e),
            (3 * s * s - 1) / 2, std::sqrt(3.0) / 2 * std::cos(a) * std::sin(2 * e),
            std::sqrt(3.0) / 2 * std::cos(2 * a) * c * c,
            std::sqrt(5.0 / 8) * std::sin(3 * a) * c * c * c, std::sqrt(15.0) / 2 * std::sin(2 * a) * s * c * c,
            std::sqrt(3.0 / 8) * std::sin(a) * c * (5 * s * s - 1), s * (5 * s * s - 3) / 2,
            std::sqrt(3.0 / 8) * std::cos(a) * c * (5 * s * s - 1), std::sqrt(15.0) / 2 * std::cos(2 * a) * s * c * c,
            std::sqrt(5.0 / 8) * std::cos(3 * a) * c * c * c};
}

double compare(const std::vector<std::vector<float>>& response, std::size_t ear, const std::vector<double>& expected) {
    double largest = 0;
    CHECK(response[ear].size() >= expected.size());
    for (std::size_t n = 0; n < response[ear].size(); ++n)
        largest = std::max(largest, std::abs(response[ear][n] - (n < expected.size() ? expected[n] : 0.0)));
    return largest;
}

// Each Ambisonic component of orders 1 to 4 gives its channel of the set's
// files, and an object the sum of the order 3 channels under its harmonics.
void impulse_responses() {
    const auto files = linked_files();
    for (std::size_t s = 0; s < 3; ++s) {
        const std::string name(binaural_filter_sets()[s].name);
        double components = 0, objects = 0;
        for (unsigned order = 1; order <= 4; ++order) {
            const std::array<Wave, 2> waves{read_wave(files[s][2 * order - 2]), read_wave(files[s][2 * order - 1])};
            IamfElementInfo info;
            info.type = IamfElementType::scene_based;
            info.channels = (order + 1) * (order + 1);
            info.binaural_filter_profile = (static_cast<std::uint32_t>(s) + 1) % 3; // Overridden.
            for (std::uint32_t k = 0; k < info.channels; ++k) {
                const auto response = impulse_response(info, k, {}, name);
                for (std::size_t ear = 0; ear < 2; ++ear)
                    components = std::max(components, compare(response, ear, waves[ear].planes[k]));
            }
            if (order != 3) continue;
            info.type = IamfElementType::object_based;
            info.channels = 1;
            for (const auto& [azimuth, elevation] : {std::pair{0.0, 0.0}, {70.0, 0.0}, {-110.0, 35.0}, {160.0, -50.0}}) {
                const auto weights = harmonics(azimuth, elevation);
                const auto response = impulse_response(info, 0, {azimuth, elevation, 1}, name);
                for (std::size_t ear = 0; ear < 2; ++ear) {
                    std::vector<double> expected(waves[ear].planes[0].size());
                    for (std::size_t k = 0; k < 16; ++k)
                        for (std::size_t n = 0; n < expected.size(); ++n) expected[n] += weights[k] * waves[ear].planes[k][n];
                    objects = std::max(objects, compare(response, ear, expected));
                }
            }
        }
        std::cout << name << ": components differ from the files by " << components << ", objects by " << objects << '\n';
        CHECK(components <= 1e-6 && objects <= 5e-6);
    }
}

// Four ACN 0 impulses in two sub-mixes. The first sub-mix uses one
// linear parameter for both elements and its output. The second has
// independent element ramps and a Bezier output gain.
void filtered_mix_gains() {
    const auto files = linked_files();
    constexpr unsigned valid = block - 17;
    for (const auto& set : binaural_filter_sets()) {
        std::vector<IamfElementInfo> elements;
        IamfFrame f;
        f.info = {0, rate, 0, block, {0, valid}};
        constexpr unsigned pulse[]{0, valid - 1, 51, valid - 3};
        constexpr double amplitude[]{.5, .25, -.5, .375};
        for (unsigned i = 0; i < 4; ++i) {
            auto& info = elements.emplace_back();
            info.id = 10 + i;
            info.type = IamfElementType::scene_based;
            info.channels = 4;
            info.sample_rate = rate;
            info.samples_per_frame = block;
            info.mix_gain_parameter_id = i < 2 ? 0 : 20 + i;
            info.sub_mix = i >= 2;
            info.binaural_filter_profile = set.iamf_profile;
            if (i == 1) info.gain_offset_db = -6;
            auto& e = f.elements.emplace_back();
            e.element_id = info.id;
            for (unsigned c = 0; c < info.channels; ++c)
                e.planes.push_back({iamf_signal_id(info.id, c), std::vector<float>(block)});
            e.planes[0].samples[pulse[i]] = static_cast<float>(amplitude[i]);
            e.planes[0].samples[valid] = 1; // Codec padding.
            e.mix_gain = constant(info.mix_gain_parameter_id, IamfParameterType::mix_gain, 0, {});
            auto& gain = e.mix_gain.subblocks[0];
            if (i < 2) {
                gain.animation = IamfAnimation::linear;
                gain.values[0][0].end = -12;
            } else if (i == 2) {
                gain.animation = IamfAnimation::linear;
                gain.values[0][0] = {-12, 0};
            } else {
                gain.animation = IamfAnimation::bezier;
                gain.values[0][0] = {0, -6, -15, .5, block / 2};
            }
        }
        f.output_mix_gains.push_back(f.elements[0].mix_gain);
        auto& group = f.output_mix_gains.emplace_back(constant(41, IamfParameterType::mix_gain, 0, {}));
        group.subblocks[0].animation = IamfAnimation::bezier;
        group.subblocks[0].values[0][0] = {-3, -3, -15, .5, block / 2};
        OarDiagnostic d;
        auto renderer = OarRenderer::create({OarTarget::binaural, rate, block}, elements, d);
        CHECK(renderer && !renderer->delay_samples() && renderer->tail_samples() == set.length - 1);
        std::vector<std::vector<float>> out, tail;
        CHECK(renderer->render(f, out) == OarStatus::ok);
        CHECK(renderer->drain(tail) == OarStatus::ok);
        for (unsigned ear = 0; ear < 2; ++ear) {
            out[ear].insert(out[ear].end(), tail[ear].begin(), tail[ear].end());
            CHECK(out[ear].size() == block + set.length - 1);
            const auto h = read_wave(files[set.iamf_profile][ear]).planes[0];
            for (unsigned n = 0; n < out[ear].size(); ++n) {
                const double t = double(std::min(n, valid - 1)) / block;
                const double a = -24 * t, b = -3 - 24 * t * (1 - t);
                const double db[]{a, a - 6, b - 12 * (1 - t), b - 30 * t * (1 - t) - 6 * t * t};
                double expected = 0;
                for (unsigned i = 0; i < 4; ++i)
                    if (n >= pulse[i] && n - pulse[i] < h.size())
                        expected += h[n - pulse[i]] * amplitude[i] * std::pow(10., db[i] / 20.);
                CHECK(std::abs(out[ear][n] - expected) < 1e-6);
            }
        }
    }
}

// Six impulses: a world-locked object, the head-locked left speaker,
// ACN probes at three orders and a direct, omnidirectional signal.
void external_filters() {
    constexpr unsigned pulse[]{block - 1, 123, 255, 0, 510, 84};
    constexpr unsigned channels[]{1, 2, 4, 9, 16, 1};
    std::array<std::array<double, 16>, 5> weights{harmonics(68 - 40, 25), harmonics(30, 0)};
    weights[2][3] = weights[3][8] = weights[4][15] = 1;
    std::vector<IamfElementInfo> elements;
    IamfFrame frame;
    frame.info = {0, rate, 0, block, {}};
    for (unsigned i = 0; i < std::size(pulse); ++i) {
        auto& info = elements.emplace_back();
        info.id = i + 10;
        info.type = i == 0 ? IamfElementType::object_based
                           : i == 1 ? IamfElementType::channel_based : IamfElementType::scene_based;
        info.channels = channels[i];
        info.sample_rate = rate;
        info.samples_per_frame = block;
        info.headphones_rendering_mode = i == 0 ? 1 : 2;
        info.binaural_filter_profile = i % 3;
        info.mix_gain_parameter_id = 30 + i % 2;
        auto& f = frame.elements.emplace_back();
        f.element_id = info.id;
        if (i == 0) {
            info.position_parameter_id = 40;
            f.position = constant(40, IamfParameterType::polar, 0, {68, 25, 1});
        }
        if (i == 1) info.loudspeaker_layout = 1;
        for (unsigned c = 0; c < info.channels; ++c)
            f.planes.push_back({iamf_signal_id(info.id, c), std::vector<float>(block)});
        f.planes[i < 2 ? 0 : info.channels - 1].samples[pulse[i]] = 1;
        f.mix_gain = constant(info.mix_gain_parameter_id, IamfParameterType::mix_gain, 0, {});
        auto& gain = f.mix_gain.subblocks.front();
        gain.animation = IamfAnimation::linear;
        gain.values[0][0].end = i % 2 ? -12 : -6;
    }
    frame.output_mix_gains.push_back(constant(41, IamfParameterType::mix_gain, 0, {-3}));
    OarRendererConfig config{OarTarget::binaural, rate, block};
    OarDiagnostic d;
    for (const auto length : {16u, 1031u, 2048u}) {
        std::array<std::vector<float>, 2> h;
        std::uint32_t seed = 731;
        for (auto& ear : h) {
            ear.resize(16 * length);
            for (auto& x : ear) {
                seed = seed * 1664525u + 1013904223u;
                x = (static_cast<float>(seed >> 24) - 127.5f) / 2048;
            }
        }
        auto renderer = OarRenderer::create(config, elements, d, h[0], h[1]);
        CHECK(renderer && !renderer->delay_samples() && renderer->tail_samples() == length - 1);
        const auto half = 20 * std::numbers::pi / 180;
        CHECK(renderer->add_head_pose(0, {std::cos(half), 0, 0, std::sin(half)}) == OarStatus::ok);
        std::vector<std::vector<float>> out, tail;
        CHECK(renderer->render(frame, out) == OarStatus::ok && renderer->drain(tail) == OarStatus::ok);
        double worst = 0;
        for (unsigned ear = 0; ear < 2; ++ear) {
            out[ear].insert(out[ear].end(), tail[ear].begin(), tail[ear].end());
            CHECK(out[ear].size() == block + length - 1);
            for (unsigned n = 0; n < out[ear].size(); ++n) {
                const double t = double(std::min(n, block - 1)) / block;
                double expected = 0;
                for (unsigned i = 0; i < std::size(pulse); ++i) {
                    if (n < pulse[i] || n - pulse[i] >= length) continue;
                    double response = 0;
                    if (i == weights.size()) {
                        response = n == pulse[i];
                    } else {
                        for (unsigned k = 0; k < 16; ++k)
                            response += weights[i][k] * h[ear][k * length + n - pulse[i]];
                    }
                    expected += response * std::pow(10., (-3 - (i % 2 ? 12 : 6) * t) / 20.);
                }
                CHECK(std::isfinite(out[ear][n]));
                worst = std::max(worst, std::abs(out[ear][n] - expected));
            }
        }
        std::cout << "External " << length << " taps, max error " << worst << '\n';
        CHECK(worst < 1e-6);
    }

    std::vector<float> valid(16 * 16, .01f);
    auto rejected = [&](std::span<const float> left, std::span<const float> right) {
        CHECK(!OarRenderer::create(config, elements, d, left, right) && d.status == OarStatus::invalid_argument);
    };
    rejected({}, {});
    rejected(valid, std::span(valid).first(valid.size() - 1));
    const std::vector<float> short_bank(16 * 15), long_bank(16 * 2049), partial(16 * 16 + 1);
    for (const auto* bank : {&short_bank, &long_bank, &partial}) rejected(*bank, *bank);
    auto invalid = valid;
    invalid.back() = std::numeric_limits<float>::quiet_NaN();
    rejected(valid, invalid);
    const auto direct = OarRenderer::create(config, std::span(elements).last(1), d, valid, valid);
    CHECK(direct && direct->tail_samples() == 0);
    elements.back().channels = 25;
    CHECK(!OarRenderer::create(config, elements, d, valid, valid));
    CHECK(d.status == OarStatus::unsupported && d.element_id == elements.back().id);
    config.target = OarTarget::stereo;
    rejected(valid, valid);
}

// Without a name each element keeps the set its own profile names.
void selection() {
    IamfElementInfo info;
    info.type = IamfElementType::object_based;
    info.channels = 1;
    for (const auto& set : binaural_filter_sets()) {
        info.binaural_filter_profile = set.iamf_profile;
        const auto own = impulse_response(info, 0, {40, 0, 1}, "");
        CHECK(own[0].size() == block + set.length - 1);
        info.binaural_filter_profile = (set.iamf_profile + 1) % 3;
        CHECK(impulse_response(info, 0, {40, 0, 1}, std::string(set.name)) == own);
        CHECK(impulse_response(info, 0, {40, 0, 1}, "") != own);
    }
    info.id = 10;
    info.sample_rate = rate;
    info.samples_per_frame = block;
    info.position_parameter_id = 40;
    for (const auto& [target, name] : {std::pair{OarTarget::binaural, "unknown"}, {OarTarget::stereo, "oar-direct"}}) {
        OarRendererConfig config{target, rate, block};
        OarDiagnostic d;
        CHECK(!OarRenderer::create(config, std::span(&info, 1), d, name) && d.status == OarStatus::invalid_argument);
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        CHECK(argc == 2);
        registry(argv[1]);
        impulse_responses();
        filtered_mix_gains();
        external_filters();
        selection();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
