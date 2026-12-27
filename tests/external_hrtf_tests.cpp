// SPDX-License-Identifier: Apache-2.0
// External head-related responses: the spherical-harmonic engine against
// liboar with liboar's own order-3 data (sources, LFE, head turns, filter
// changes, snapshots), the rotation of the components, the MagLS fit on
// synthetic fields and its refusals, the SOFA reader's refusals and, given
// a SADIE II D2 file at 48 or 96 kHz, the acceptance of that set: provenance,
// straight ahead and full side against the measured responses, head turns
// and snapshot restore.
#include "../src/renderers/scene_binaural.hpp"
#include "../src/renderers/sofa_hrtf.hpp"
#include "ooa/oar_renderer.hpp"

#include <absl/types/span.h>

#if defined(OOA_HAVE_MYSOFA)
extern "C" {
#include <mysofa.h>
}
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>

namespace obr::filter_files {
absl::Span<const unsigned char> BinauralFilters3OADirectL();
absl::Span<const unsigned char> BinauralFilters3OADirectR();
} // namespace obr::filter_files

namespace {
using namespace ooa;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr std::uint64_t epoch = 3;
constexpr std::uint32_t rate = 48000;
constexpr SignalId voice{5}, second{6};
constexpr std::string_view sadie_48 = "bb4f3d4126e686f438c4dcd8c11541e62393c0d90db1da6f17d1dd13d01c8ef7";
constexpr std::string_view sadie_96 = "524bb44563c7d4c4ae3b5751c2a02be92aa004fadc8fa71d256bdd5b1d84e268";

using Ears = std::vector<std::vector<float>>;
using Scene = std::function<SceneFrameData(std::int64_t start, std::uint32_t count)>;
using Poses = std::vector<std::pair<std::int64_t, HeadPose>>;

HeadPose yaw(double degrees) {
    const double h = degrees * std::numbers::pi / 360;
    return {std::cos(h), 0, 0, std::sin(h)};
}
HeadPose pitch(double degrees) {
    const double h = degrees * std::numbers::pi / 360;
    return {std::cos(h), std::sin(h), 0, 0};
}
HeadPose roll(double degrees) {
    const double h = degrees * std::numbers::pi / 360;
    return {std::cos(h), 0, std::sin(h), 0};
}

std::vector<float> noise(std::size_t count, std::uint32_t seed) {
    std::vector<float> out(count);
    for (auto& x : out) {
        seed = seed * 1664525u + 1013904223u;
        x = static_cast<float>(double(seed >> 8) / double(1u << 24) - 0.5);
    }
    return out;
}

std::vector<float> impulse(std::size_t count, std::size_t at) {
    std::vector<float> out(count);
    out[at] = 1.0f;
    return out;
}

std::vector<float> slice(const std::vector<float>& signal, std::int64_t start, std::uint32_t count) {
    std::vector<float> out(count);
    for (std::uint32_t i = 0; i < count; ++i)
        if (start + i < static_cast<std::int64_t>(signal.size())) out[i] = signal[start + i];
    return out;
}

// A point object moving linearly from one azimuth to another over `span`
// samples, still before and after; and an LFE channel beside it.
Scene object(std::vector<float> signal, double from, double to = NAN, std::int64_t span = 1,
             std::vector<float> lfe = {}) {
    if (std::isnan(to)) to = from;
    return [=, signal = std::move(signal), lfe = std::move(lfe)](std::int64_t start, std::uint32_t count) {
        const auto at = [&](std::int64_t t) {
            const double f = std::clamp(double(t) / double(span), 0.0, 1.0);
            return AdmPolarState{std::remainder(from + (to - from) * f, 360.0), 0};
        };
        SceneFrameData data{{epoch, rate, start, count, {}}, {{voice, slice(signal, start, count)}}, {}, {}};
        data.elements.push_back({ElementId{1}, MonoObject{voice, AdmPolarRamp{start, start + count, at(start),
                                                                                at(start + count)}, {}, {}}});
        if (!lfe.empty()) {
            data.planes.push_back({second, slice(lfe, start, count)});
            data.elements.push_back({ElementId{2}, DirectSpeakers{{{SpeakerRole::lfe, {}, 0}}, {second}}});
        }
        return data;
    };
}

std::shared_ptr<const SceneFrame> frame(const SceneFrameData& data) {
    auto result = SceneFrame::create(data);
    CHECK(result);
    return result.frame;
}

void append(Ears& ears, const RenderResult& result) {
    CHECK(result.error == RenderError::none && result.audio);
    ears.resize(2);
    for (std::size_t e = 0; e < 2; ++e)
        ears[e].insert(ears[e].end(), result.audio->planes[e].begin(), result.audio->planes[e].end());
}

std::unique_ptr<SceneBinauralRenderer> binaural(std::string_view filters, std::uint32_t block,
                                                std::vector<std::shared_ptr<const ExternalBinauralFilters>> external,
                                                bool retain = false) {
    SceneBinauralConfig config{.block_samples = block, .epoch = epoch, .filters = std::string(filters),
                               .retain_bed_history = retain, .retain_head_poses = retain,
                               .external_filters = std::move(external)};
    auto setup = SceneBinauralRenderer::create(config);
    CHECK(setup.error == RenderError::none && setup.renderer);
    return std::move(setup.renderer);
}

// Frames of the given lengths over [0, total), poses queued as their frames
// come up, then the tail. `select` names a set to take at a sample.
Ears render(SceneBinauralRenderer& r, const Scene& source, std::uint32_t total, const Poses& poses = {},
            const std::vector<std::uint32_t>& lengths = {480},
            const std::vector<std::pair<std::int64_t, std::string>>& select = {}) {
    Ears ears;
    std::size_t next = 0, pose = 0, choice = 0;
    for (std::uint32_t at = 0; at < total;) {
        const auto count = std::min(lengths[next++ % lengths.size()], total - at);
        while (pose < poses.size() && poses[pose].first < at + count) {
            CHECK(r.add_head_pose(poses[pose].first, poses[pose].second) == RenderError::none);
            ++pose;
        }
        while (choice < select.size() && select[choice].first <= at) {
            CHECK(r.select_filters(select[choice].second) == RenderError::none);
            ++choice;
        }
        append(ears, r.process(*frame(source(at, count))));
        at += count;
    }
    append(ears, r.flush());
    return ears;
}

double max_difference(const Ears& a, const Ears& b) {
    CHECK(a.size() == 2 && b.size() == 2 && a[0].size() == b[0].size() && a[1].size() == b[1].size());
    double out = 0;
    for (std::size_t e = 0; e < 2; ++e)
        for (std::size_t t = 0; t < a[e].size(); ++t) out = std::max(out, std::abs(double(a[e][t]) - b[e][t]));
    return out;
}

double peak(const Ears& a) {
    double out = 0;
    for (const auto& ear : a)
        for (const float x : ear) out = std::max(out, double(std::abs(x)));
    return out;
}

double energy(std::span<const float> x) {
    double sum = 0;
    for (const float v : x) sum += double(v) * v;
    return sum;
}

// liboar's order-3 Direct responses, as liboar reads them (x / 32767).
detail::ShFilterBank liboar_direct() {
    const auto read = [](absl::Span<const unsigned char> file, std::vector<float>& out, std::uint32_t& length) {
        const auto word = [&](std::size_t at, int bytes) {
            std::uint32_t value = 0;
            for (int i = 0; i < bytes; ++i) value |= std::uint32_t(file[at + i]) << 8 * i;
            return value;
        };
        CHECK(file.size() > 44 && std::memcmp(file.data() + 36, "data", 4) == 0 && word(22, 2) == 16);
        const auto samples = word(40, 4) / 2;
        length = samples / 16;
        out.assign(samples, 0.0f);
        for (std::uint32_t n = 0; n < samples; ++n)
            out[(n % 16) * length + n / 16] = static_cast<float>(static_cast<std::int16_t>(word(44 + 2 * n, 2)) / 32767.0);
    };
    detail::ShFilterBank bank;
    std::uint32_t right = 0;
    read(obr::filter_files::BinauralFilters3OADirectL(), bank.left, bank.length);
    read(obr::filter_files::BinauralFilters3OADirectR(), bank.right, right);
    CHECK(bank.length == 256 && right == 256);
    return bank;
}

std::shared_ptr<const ExternalBinauralFilters> copy_of_direct() {
    return std::make_shared<const ExternalBinauralFilters>("direct-copy", liboar_direct(),
                                                           HrtfProvenance{"", "liboar order 3 Direct"}, 0, 1.0, 0);
}

void rotation() {
    // D(q) Y(d) = Y(R^T d): a field turns against the head.
    const auto vector = [](double az, double el) {
        const double a = az * std::numbers::pi / 180, e = el * std::numbers::pi / 180;
        return std::array<double, 3>{-std::sin(a) * std::cos(e), std::cos(a) * std::cos(e), std::sin(e)};
    };
    const auto harmonics = [](const std::array<double, 3>& v) {
        return detail::sh_sn3d(std::atan2(-v[0], v[1]) * 180 / std::numbers::pi,
                               std::atan2(v[2], std::hypot(v[0], v[1])) * 180 / std::numbers::pi);
    };
    std::uint32_t seed = 9;
    const auto uniform = [&] {
        seed = seed * 1664525u + 1013904223u;
        return double(seed >> 8) / double(1u << 24);
    };
    double worst = 0;
    for (int trial = 0; trial < 200; ++trial) {
        HeadPose q{uniform() - 0.5, uniform() - 0.5, uniform() - 0.5, uniform() - 0.5};
        const double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
        q = {q.w / n, q.x / n, q.y / n, q.z / n};
        const auto d = detail::sh_head_rotation(q);
        const auto v = vector(360 * uniform() - 180, 180 * uniform() - 90);
        // R^T v with the quaternion's matrix.
        const double w = q.w, x = q.x, y = q.y, z = q.z;
        const std::array<double, 9> r{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y),
                                      2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x),
                                      2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)};
        const std::array<double, 3> turned{r[0] * v[0] + r[3] * v[1] + r[6] * v[2],
                                           r[1] * v[0] + r[4] * v[1] + r[7] * v[2],
                                           r[2] * v[0] + r[5] * v[1] + r[8] * v[2]};
        const auto before = harmonics(v), after = harmonics(turned);
        for (std::size_t a = 0; a < 16; ++a) {
            double sum = 0;
            for (std::size_t b = 0; b < 16; ++b) sum += d[a * 16 + b] * before[b];
            worst = std::max(worst, std::abs(sum - after[a]));
            // Orders do not mix.
            for (std::size_t b = 0; b < 16; ++b)
                if (int(std::sqrt(double(a))) != int(std::sqrt(double(b)))) CHECK(std::abs(d[a * 16 + b]) < 1e-6);
        }
    }
    CHECK(worst < 2e-6);
    // Turning the head 90 degrees to the left puts a source in front on the right.
    const auto d = detail::sh_head_rotation(yaw(90));
    const auto front = detail::sh_sn3d(0, 0), right = detail::sh_sn3d(-90, 0);
    for (std::size_t a = 0; a < 16; ++a) {
        double sum = 0;
        for (std::size_t b = 0; b < 16; ++b) sum += d[a * 16 + b] * front[b];
        CHECK(std::abs(sum - right[a]) < 2e-6);
    }
    // ACN 1 is the left-right dipole, ACN 3 front-back, ACN 2 up-down.
    const auto left = detail::sh_sn3d(90, 0), up = detail::sh_sn3d(0, 90);
    CHECK(std::abs(left[1] - 1) < 1e-12 && std::abs(front[3] - 1) < 1e-12 && std::abs(up[2] - 1) < 1e-12);
}

void engine_against_liboar() {
    const auto copy = copy_of_direct();
    CHECK(copy->set().length == 256 && copy->set().iamf_profile == ExternalBinauralFilters::no_iamf_profile);
    const std::uint32_t total = 3 * rate / 2;
    const auto signal = noise(total, 11), low = noise(total, 12);
    // A source that circles once, with the LFE.
    const auto scene = object(signal, 170, -170 + 720, total, low);
    // Poses before the first frame (taken at once), a long turn, sub-degree
    // steps that accumulate, a return within a degree of rest, tilts.
    Poses poses{{0, yaw(30)},     {9000, yaw(-100)}, {9100, yaw(-100.4)}, {9200, yaw(-100.8)},
                {9300, yaw(-101.3)}, {20000, yaw(0.3)}, {30000, pitch(40)},  {40000, roll(-25)},
                {52000, yaw(0.5)}, {60000, yaw(170)}};
    for (const std::uint32_t block : {256u, 100u, 32u}) {
        auto reference = binaural("oar-direct", block, {});
        auto ours = binaural("direct-copy", block, {copy});
        const auto a = render(*reference, scene, total, poses, {480, 77, 1201});
        const auto b = render(*ours, scene, total, poses, {480, 77, 1201});
        const double difference = max_difference(a, b);
        std::cout << "engine vs liboar, block " << block << ": max |difference| " << difference << " (peak "
                  << peak(a) << ")\n";
        CHECK(peak(a) > 0.1 && difference < 2e-4 * peak(a));
        // Still head: the same without poses.
        auto still_reference = binaural("oar-direct", block, {});
        auto still = binaural("direct-copy", block, {copy});
        CHECK(max_difference(render(*still_reference, scene, total), render(*still, scene, total)) < 2e-4 * peak(a));
    }
    // Changing sets mid-stream: liboar's Direct to the copy and back sounds
    // like liboar's Direct throughout.
    auto reference = binaural("oar-direct", 256, {copy});
    auto changing = binaural("oar-direct", 256, {copy});
    const auto a = render(*reference, scene, total, poses);
    const auto b = render(*changing, scene, total, poses, {480}, {{19200, "direct-copy"}, {48000, "oar-direct"}});
    CHECK(max_difference(a, b) < 2e-4 * peak(a));
}

void snapshots(const std::shared_ptr<const ExternalBinauralFilters>& set, std::string_view other) {
    const std::uint32_t total = rate, split = 21120;
    const auto signal = noise(total, 21);
    const auto scene = object(signal, 40, -60, total);
    const Poses poses{{0, yaw(20)}, {12000, yaw(-50)}, {30000, pitch(30)}, {40000, yaw(90)}};
    for (const bool change : {false, true}) {
        // Uninterrupted.
        auto whole = binaural(set->set().name, 256, {set}, true);
        const std::vector<std::pair<std::int64_t, std::string>> select =
            change ? std::vector<std::pair<std::int64_t, std::string>>{{9600, std::string(other)},
                                                                        {16800, std::string(set->set().name)}}
                   : std::vector<std::pair<std::int64_t, std::string>>{};
        const auto expected = render(*whole, scene, total, poses, {480}, select);
        // The first part, a snapshot, then the rest from the snapshot.
        auto first = binaural(set->set().name, 256, {set}, true);
        Ears ears;
        std::size_t pose = 0, choice = 0;
        for (std::uint32_t at = 0; at < split; at += 480) {
            while (pose < poses.size() && poses[pose].first < at + 480) {
                CHECK(first->add_head_pose(poses[pose].first, poses[pose].second) == RenderError::none);
                ++pose;
            }
            while (choice < select.size() && select[choice].first <= at)
                CHECK(first->select_filters(select[choice++].second) == RenderError::none);
            append(ears, first->process(*frame(scene(at, 480))));
        }
        auto resumed = first->clone(epoch);
        CHECK(resumed);
        first.reset();
        for (std::uint32_t at = split; at < total; at += 480) {
            while (pose < poses.size() && poses[pose].first < at + 480) {
                CHECK(resumed->add_head_pose(poses[pose].first, poses[pose].second) == RenderError::none);
                ++pose;
            }
            while (choice < select.size() && select[choice].first <= at)
                CHECK(resumed->select_filters(select[choice++].second) == RenderError::none);
            append(ears, resumed->process(*frame(scene(at, 480))));
        }
        append(ears, resumed->flush());
        const double difference = max_difference(expected, ears);
        std::cout << "snapshot restore (" << set->set().name << (change ? ", with filter changes" : "")
                  << "): max |difference| " << difference << "\n";
        CHECK(difference < 1e-6 * peak(expected));
    }
}

void configuration() {
    const auto copy = copy_of_direct();
    const auto create = [](SceneBinauralConfig config) { return SceneBinauralRenderer::create(config).error; };
    CHECK(create({.filters = "direct-copy"}) == RenderError::unknown_binaural_filters);
    CHECK(create({.filters = "direct-copy", .external_filters = {copy}}) == RenderError::none);
    CHECK(create({.external_filters = {copy, copy}}) == RenderError::unknown_binaural_filters);
    CHECK(create({.external_filters = {nullptr}}) == RenderError::unknown_binaural_filters);
    const auto clash = std::make_shared<const ExternalBinauralFilters>("oar-direct", liboar_direct(), HrtfProvenance{},
                                                                       0, 1.0, 0);
    CHECK(create({.external_filters = {clash}}) == RenderError::unknown_binaural_filters);
    // A host may register a precomputed bank directly, bypassing the fitter.
    for (const auto n : {ExternalBinauralFilters::min_length - 1u, ExternalBinauralFilters::max_length + 1u}) {
        detail::ShFilterBank bank;
        bank.length = n;
        bank.left.resize(detail::sh_components * n);
        bank.right.resize(detail::sh_components * n);
        bank.left[0] = bank.right[0] = 1;
        auto unsupported = std::make_shared<const ExternalBinauralFilters>(
            "out-of-range", std::move(bank), HrtfProvenance{}, 0, 1.0, 0);
        CHECK(create({.filters = "out-of-range", .external_filters = {unsupported}}) ==
              RenderError::unknown_binaural_filters);
    }
    auto r = binaural("oar-ambient", 256, {copy});
    CHECK(r->select_filters("direct-copy") == RenderError::none && r->filters().name == "direct-copy");
    CHECK(r->tail_samples() == 255 + 255 && r->delay_samples() == 255);
    CHECK(r->select_filters("missing") == RenderError::unknown_binaural_filters && r->filters().name == "direct-copy");

    // A 96 kHz rendered bed must keep its FIR clock through selection and drain.
    detail::ShFilterBank high{16, std::vector<float>(16 * 16), std::vector<float>(16 * 16)};
    high.left.front() = high.right.front() = 1;
    const auto bank = std::make_shared<const ExternalBinauralFilters>(
        "unit96", std::move(high), HrtfProvenance{}, 0, 1., 0, 96000);
    SceneBinauralConfig config{.sample_rate = 96000, .filters = "unit96", .external_filters = {bank}};
    CHECK(create(config) == RenderError::invalid_sample_rate);
    config.rendered_bed = true;
    auto bed = SceneBinauralRenderer::create(config).renderer;
    CHECK(bed && bed->select_filters("oar-direct") == RenderError::invalid_sample_rate);
    const SpeakerLayout layout{{SpeakerRole::centre, {}, 0}};
    CHECK(bed->process_bed({{0, 48000, 0, 1, {}}, layout, {{1}}}).error == RenderError::sample_rate_mismatch);
    CHECK(bed->process_bed({{0, 96000, 7, 1, {}}, layout, {{1}}}).audio);
    const auto tail = bed->flush().audio;
    CHECK(tail && tail->info.start_sample == 8 && tail->info.sample_rate == 96000);
    CHECK(std::abs(tail->planes[0][254] - 1) < 1e-6);
    config.filters = "oar-direct";
    CHECK(create(config) == RenderError::invalid_sample_rate);
}

// Uniform equatorial measurements are exactly 10 degrees apart. Their
// fourth azimuthal harmonic is orthogonal to every term of the order-3 fit.
// Unequal neighbour counts leak that harmonic into the fitted ear responses.
void fit_density_boundary() {
    constexpr auto length = ExternalBinauralFilters::min_length;
    std::array<float, length> omni{1.f};
    std::array<std::array<float, length>, 36> ring{};
    std::vector<HrtfMeasurement> measurements;
    for (unsigned i = 0; i < ring.size(); ++i) {
        const double az = i * 10.;
        ring[i][0] = static_cast<float>(1. + .5 * std::cos(4 * az * std::numbers::pi / 180));
        measurements.push_back({az, 0, ring[i], omni});
    }
    for (double el : {-60., -30., 30., 60.})
        for (int az = 0; az < 360; az += 30)
            measurements.push_back({double(az), el, omni, omni});
    const auto result = fit_external_filters("ring", rate, length, measurements, {});
    CHECK(result.filters);
    const auto& bank = result.filters->bank();
    double error = 0;
    for (std::size_t i = 0; i < bank.left.size(); ++i) {
        const auto expected = i == 0 ? 1. : 0.;
        error = std::max({error, std::abs(bank.left[i] - expected), std::abs(bank.right[i] - expected)});
    }
    std::cout << "uniform 10 degree ring, max error: " << error << '\n';
    CHECK(error < 1e-6);
}

// Fibonacci directions with given responses.
struct Field {
    std::vector<std::vector<float>> left, right;
    std::vector<HrtfMeasurement> measurements;
};

Field field(std::size_t count, std::uint32_t length,
            const std::function<void(double az, double el, std::vector<float>&, std::vector<float>&)>& make) {
    Field f;
    f.left.resize(count);
    f.right.resize(count);
    const double golden = std::numbers::pi * (3 - std::sqrt(5.0));
    for (std::size_t j = 0; j < count; ++j) {
        const double z = 1 - (2 * double(j) + 1) / double(count);
        const double az = std::remainder(golden * double(j), 2 * std::numbers::pi) * 180 / std::numbers::pi;
        const double el = std::asin(z) * 180 / std::numbers::pi;
        f.left[j].assign(length, 0.0f);
        f.right[j].assign(length, 0.0f);
        make(az, el, f.left[j], f.right[j]);
        f.measurements.push_back({az, el, f.left[j], f.right[j]});
    }
    return f;
}

// A point impulse in the last sample of an IAMF block puts the bank's
// first tap in that block and all the remaining taps in drain().
Ears iamf_response(const detail::ShFilterBank& bank, double azimuth) {
    constexpr unsigned block = 64;
    IamfElementInfo info{.id = 10, .type = IamfElementType::object_based, .channels = 1,
                         .sample_rate = rate, .samples_per_frame = block, .headphones_rendering_mode = 1,
                         .mix_gain_parameter_id = 30, .position_parameter_id = 40};
    OarDiagnostic d;
    auto ears = OarRenderer::create({OarTarget::binaural, rate, block}, std::span(&info, 1), d, bank.left, bank.right);
    CHECK(ears && !ears->delay_samples() && ears->tail_samples() == bank.length - 1);
    IamfFrame f;
    f.info = {epoch, rate, 0, block, {}};
    auto& object = f.elements.emplace_back();
    object.element_id = info.id;
    object.planes.push_back({iamf_signal_id(info.id, 0), impulse(block, block - 1)});
    IamfSubblock step{.end_sample = block, .duration_ticks = block, .count = 1};
    object.mix_gain = {30, rate, IamfParameterType::mix_gain, false, {step}};
    step.values[0][0].start = azimuth;
    step.values[0][2].start = 1;
    object.position = IamfParameter{40, rate, IamfParameterType::polar, false, {step}};
    Ears out, tail;
    CHECK(ears->render(f, out) == OarStatus::ok && ears->drain(tail) == OarStatus::ok);
    for (unsigned ear = 0; ear < 2; ++ear) tail[ear].insert(tail[ear].begin(), out[ear].back());
    return tail;
}

void fit() {
    // An order-1 field with one phase is fitted exactly at every frequency:
    // an omnidirectional part and a left-right dipole, mirrored at the ears.
    const std::uint32_t length = 64;
    auto f = field(600, length, [](double az, double el, std::vector<float>& l, std::vector<float>& r) {
        const double dipole = std::sin(az * std::numbers::pi / 180) * std::cos(el * std::numbers::pi / 180);
        l[20] = static_cast<float>(0.5 * (1 + dipole));
        r[20] = static_cast<float>(0.5 * (1 - dipole));
    });
    const auto result = fit_external_filters("synthetic", rate, length, f.measurements, {});
    CHECK(result.error == HrtfError::none && result.filters);
    const auto& set = *result.filters;
    CHECK(set.onset() == 20 && set.measurements() == 600 && set.bank().length == length);
    const auto& bank = set.bank();
    // Unit diffuse-field energy: 0.25 (omni) + 0.25 / 3 (dipole) before scaling.
    const double gain = 1 / std::sqrt(0.25 + 0.25 / 3);
    std::cout << "fit gain " << set.gain() << " (expected " << gain << ")\n";
    CHECK(std::abs(set.gain() - gain) < 1e-5);
    double worst = 0;
    for (std::size_t k = 0; k < 16; ++k)
        for (std::uint32_t t = 0; t < length; ++t) {
            const double omni = k == 0 && t == 20 ? 0.5 : 0, dipole = k == 1 && t == 20 ? 0.5 : 0;
            worst = std::max(worst, std::abs(bank.left[k * length + t] - gain * (omni + dipole)));
            worst = std::max(worst, std::abs(bank.right[k * length + t] - gain * (omni - dipole)));
        }
    std::cout << "fit of an order-1 field: max |error| " << worst << "\n";
    CHECK(worst < 1e-5);

    // At +90 degrees the dipole adds at the left ear and cancels at the right.
    const auto ears = iamf_response(bank, 90);
    CHECK(ears[0].size() == length && ears[1].size() == length);
    for (unsigned t = 0; t < length; ++t) {
        CHECK(std::abs(ears[0][t] - (t == 20 ? gain : 0.0)) < 1e-5);
        CHECK(std::abs(ears[1][t]) < 1e-5);
    }

    // Refusals.
    const auto refused = [&](std::string name, std::uint32_t sample_rate, std::uint32_t n,
                             std::span<const HrtfMeasurement> m) {
        return fit_external_filters(std::move(name), sample_rate, n, m, {}).error;
    };
    CHECK(refused("", rate, length, f.measurements) == HrtfError::invalid_name);
    CHECK(refused(std::string(65, 'x'), rate, length, f.measurements) == HrtfError::invalid_name);
    CHECK(refused("x", 44100, length, f.measurements) == HrtfError::unsupported_sample_rate);
    CHECK(refused("x", rate, 8, f.measurements) == HrtfError::unsupported_length);
    CHECK(refused("x", rate, 4096, f.measurements) == HrtfError::unsupported_length);
    CHECK(refused("x", rate, length, std::span(f.measurements).first(15)) == HrtfError::too_few_measurements);
    std::vector<HrtfMeasurement> many(16385, f.measurements[0]);
    CHECK(refused("x", rate, length, many) == HrtfError::too_many_measurements);
    auto bad = f.measurements;
    std::vector<float> nan(length, 0.0f), silent(length, 0.0f);
    nan[3] = NAN;
    bad[7].left = nan;
    CHECK(refused("x", rate, length, bad) == HrtfError::invalid_values);
    bad = f.measurements;
    bad[7].right = silent;
    CHECK(refused("x", rate, length, bad) == HrtfError::invalid_values);
    bad = f.measurements;
    bad[2].elevation = 91;
    CHECK(refused("x", rate, length, bad) == HrtfError::invalid_values);
    // Directions within a ring of the horizontal plane leave the vertical
    // components undetermined.
    std::vector<HrtfMeasurement> flat;
    for (int i = 0; i < 64; ++i) flat.push_back({i * 5.625, 0, f.left[0], f.right[0]});
    CHECK(refused("x", rate, length, flat) == HrtfError::insufficient_coverage);
}

// Omnidirectional responses with a five-sample interaural lag. The low
// bins retain its phase slope, while MagLS propagates the phase of the
// last bin below 2 kHz. A single-phase field cannot distinguish the clocks.
void fit_clocks() {
    constexpr int length = 65, size = 256, onset = 11, lag = 5;
    const auto f = field(64, length, [](double, double, auto& left, auto& right) {
        left[onset] = right[onset + lag] = 1;
    });
    for (const auto hz : {48000u, 96000u}) {
        // Both clocks place the last complex-fit bin at 1875 Hz. Direct
        // inverse DFT including the real Nyquist term and common onset.
        const int last = hz == 48000 ? 10 : 5;
        std::array<double, length> delayed{};
        double power = 1; // Left impulse.
        for (int t = 0; t < length; ++t) {
            for (int k = 1 - size / 2; k <= size / 2; ++k) {
                const auto phase = k * (t - onset) - std::clamp(k, -last, last) * lag;
                delayed[t] += std::cos(2 * std::numbers::pi * phase / size) / size;
            }
            power += delayed[t] * delayed[t];
        }
        const double gain = std::sqrt(2 / power);
        const auto result = fit_external_filters("lag", hz, length, f.measurements, {});
        CHECK(result.filters && result.filters->set().sample_rate == hz && result.filters->onset() == onset);
        CHECK(std::abs(result.filters->gain() - gain) < 1e-6);

        auto bed = SceneBinauralRenderer::create({.sample_rate = hz, .block_samples = 32, .filters = "lag",
                                                  .rendered_bed = true, .external_filters = {result.filters}}).renderer;
        CHECK(bed);
        Ears ears;
        const SpeakerLayout layout{{SpeakerRole::centre, {}, 0}};
        append(ears, bed->process_bed({{0, hz, 7, 1, {}}, layout, {{1}}}));
        append(ears, bed->flush());
        const auto delay = bed->delay_samples();
        CHECK(ears[0].size() == delay + length && ears[1].size() == delay + length);
        double worst = 0;
        for (int t = 0; t < length; ++t) {
            worst = std::max(worst, std::abs(ears[0][delay + t] - (t == onset ? gain : 0.0)));
            worst = std::max(worst, std::abs(ears[1][delay + t] - gain * delayed[t]));
        }
        std::cout << hz << " Hz fit and binaural response vs direct inverse DFT: max |error| " << worst << "\n";
        CHECK(worst < 1e-6);
    }
}

std::vector<std::byte> read_file(const char* path) {
    std::ifstream input(path, std::ios::binary);
    CHECK(input);
    std::vector<char> bytes{std::istreambuf_iterator<char>(input), {}};
    std::vector<std::byte> out(bytes.size());
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}

void sofa_refusals(const std::vector<std::byte>* sadie) {
#if !defined(OOA_HAVE_MYSOFA)
    CHECK(load_sofa_hrtf({}, "x").error == HrtfError::unavailable);
    (void)sadie;
#else
    CHECK(load_sofa_hrtf({}, "x").error == HrtfError::invalid_file);
    std::vector<std::byte> junk(4096);
    for (std::size_t i = 0; i < junk.size(); ++i) junk[i] = std::byte(i * 37 + 11);
    CHECK(load_sofa_hrtf(junk, "x").error == HrtfError::invalid_file);
    if (!sadie) return;
    CHECK(load_sofa_hrtf(*sadie, "").error == HrtfError::invalid_name);
    CHECK(sadie->size() >= 4000);
    for (std::size_t cut : {std::size_t{8}, std::size_t{100}, std::size_t{1000}, std::size_t{4000},
                            sadie->size() / 3, sadie->size() - 1})
        CHECK(load_sofa_hrtf(std::span(*sadie).first(cut), "cut").error != HrtfError::none);
#endif
}

#if defined(OOA_HAVE_MYSOFA)
// The measured responses of the file, for comparison.
struct Measured {
    std::vector<std::array<double, 2>> directions;
    std::vector<float> data; // M x 2 x N.
    std::uint32_t length{};
    std::array<std::vector<float>, 2> at(double az, double el) const {
        std::size_t best = 0;
        double distance = 1e9;
        for (std::size_t m = 0; m < directions.size(); ++m) {
            const double d = std::abs(std::remainder(directions[m][0] - az, 360.0)) + std::abs(directions[m][1] - el);
            if (d < distance) distance = d, best = m;
        }
        CHECK(distance < 1e-3);
        const float* p = data.data() + best * 2 * length;
        return {std::vector<float>(p, p + length), std::vector<float>(p + length, p + 2 * length)};
    }
};

Measured measured(const std::vector<std::byte>& file) {
    int error = 0;
    auto* h = mysofa_load_data(reinterpret_cast<const char*>(file.data()), file.size(), &error);
    CHECK(h && error == MYSOFA_OK);
    Measured out;
    out.length = h->N;
    for (unsigned m = 0; m < h->M; ++m)
        out.directions.push_back({h->SourcePosition.values[3 * m], h->SourcePosition.values[3 * m + 1]});
    out.data.assign(h->DataIR.values, h->DataIR.values + h->DataIR.elements);
    mysofa_free(h);
    return out;
}
#endif

using Spectrum = std::vector<std::complex<double>>;
Spectrum dft(const std::vector<float>& x, std::size_t size) {
    Spectrum out(size / 2 + 1);
    for (std::size_t k = 0; k < out.size(); ++k)
        for (std::size_t t = 0; t < x.size() && t < size; ++t)
            out[k] += double(x[t]) * std::polar(1.0, -2 * std::numbers::pi * double(k * t) / double(size));
    return out;
}

// Interaural lag of the parts below 1.5 kHz, in samples (negative when the
// left ear leads), from the cross-spectrum.
int itd(const std::vector<float>& left, const std::vector<float>& right, std::uint32_t hz) {
    // Same bin spacing and +/-1.25 ms search window at either rate.
    const std::size_t size = 1024 * hz / 48000;
    const int limit = static_cast<int>(hz / 800);
    const auto l = dft(left, size), r = dft(right, size);
    double best = -1e300;
    int lag = 0;
    for (int d = -limit; d <= limit; ++d) {
        double sum = 0;
        for (std::size_t k = 1; k < l.size(); ++k) {
            const double f = double(k) * hz / size;
            if (f > 1500) break;
            sum += std::real(std::conj(l[k]) * r[k] * std::polar(1.0, -2 * std::numbers::pi * double(k) * d / double(size)));
        }
        if (sum > best) best = sum, lag = d;
    }
    return lag;
}

double ild(const std::vector<float>& left, const std::vector<float>& right) {
    return 10 * std::log10(energy(left) / energy(right));
}

// Mean absolute magnitude difference in dB, 200 Hz to 16 kHz.
double spectral_error(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t hz) {
    const std::size_t size = 512 * hz / 48000;
    const auto x = dft(a, size), y = dft(b, size);
    double sum = 0;
    int bins = 0;
    for (std::size_t k = 0; k < x.size(); ++k) {
        const double f = double(k) * hz / size;
        if (f < 200 || f > 16000) continue;
        sum += std::abs(20 * std::log10(std::abs(x[k]) / std::abs(y[k])));
        ++bins;
    }
    return sum / bins;
}

void sadie(const std::vector<std::byte>& file) {
#if !defined(OOA_HAVE_MYSOFA)
    (void)file;
    std::cout << "SADIE II acceptance skipped: built without libmysofa\n";
#else
    const auto loaded = load_sofa_hrtf(file, "sadie-ii-d2");
    CHECK(loaded.error == HrtfError::none && loaded.filters);
    const auto& set = *loaded.filters;
    const auto& p = set.provenance();
    CHECK(p.sha256 == sadie_48 || p.sha256 == sadie_96);
    const auto hz = p.sha256 == sadie_48 ? 48000u : 96000u;
    const auto length = hz == 48000 ? 256u : 512u;
    CHECK(p.conventions == "SimpleFreeFieldHRIR 1.0" && p.title == "D2 HRIRs" && p.database == "SADIE II" &&
          p.listener == "D2" && p.references == "https://doi.org/10.3390/app8112029");
    CHECK(p.license.rfind("Copyright 2018, University of York, Licensed under the Apache License, Version 2.0", 0) == 0);
    CHECK(set.measurements() == 8802 && set.onset() == (hz == 48000 ? 52u : 105u) && set.bank().length == length);
    CHECK(set.set().sample_rate == hz && set.set().length == length && set.set().ambisonic_order == 3);
    double diffuse = 0;
    for (const auto* ear : {&set.bank().left, &set.bank().right})
        for (unsigned k = 0; k < 16; ++k) {
            const auto order = static_cast<unsigned>(std::sqrt(k));
            diffuse += energy(std::span(*ear).subspan(k * length, length)) / (2 * order + 1);
        }
    CHECK(std::abs(diffuse / 2 - 1) < 1e-6);
    std::cout << "SADIE II D2 " << hz << " Hz, " << length << " taps, onset " << set.onset() << ", "
              << set.set().description << ", source " << set.set().source << ", gain "
              << 20 * std::log10(set.gain()) << " dB, diffuse energy " << diffuse / 2 << "\n";
    // The fit is reproducible.
    const auto again = load_sofa_hrtf(file, "sadie-ii-d2");
    CHECK(again.filters && again.filters->bank().left == set.bank().left && again.filters->bank().right == set.bank().right);

    const auto data = measured(file);
    const auto shared = loaded.filters;
    using R = SpeakerRole;
    // Exercise the rendered bed on its native clock. A one-sample impulse
    // delivers the entire response in drain. A moving bed can resume from
    // a checkpoint with both a partial block and an FIR history.
    const auto bed = [&](R role, const std::vector<float>& signal, const Poses& poses, bool resume = false) {
        constexpr std::int64_t start = 65521;
        auto r = SceneBinauralRenderer::create({.sample_rate = hz, .epoch = epoch, .filters = "sadie-ii-d2",
                                               .rendered_bed = true, .retain_head_poses = resume,
                                               .external_filters = {shared}}).renderer;
        CHECK(r && r->delay_samples() == 255);
        for (const auto& [at, pose] : poses) CHECK(r->add_head_pose(start + at, pose) == RenderError::none);
        Ears ears;
        const auto send = [&](unsigned first, unsigned count) {
            const auto out = r->process_bed({{epoch, hz, start + first, count, {}}, {{role, {}, 0}},
                                             {slice(signal, first, count)}});
            append(ears, out);
            CHECK(out.audio->info.sample_rate == hz && out.audio->info.start_sample == start + first);
        };
        const auto split = resume ? hz / 2 + 13 : 0;
        if (resume) {
            send(0, split);
            r = r->clone(epoch);
            CHECK(r);
        }
        const auto count = static_cast<unsigned>(signal.size());
        send(split, count - split);
        const auto tail = r->flush();
        append(ears, tail);
        CHECK(tail.audio->info.sample_rate == hz && tail.audio->info.start_sample == start + count);
        CHECK(tail.audio->info.sample_count == r->delay_samples() + length - 1);
        for (auto& ear : ears) ear.erase(ear.begin(), ear.begin() + r->delay_samples());
        return ears;
    };
    struct Direction { R role; double az, el; };
    constexpr Direction front{R::centre, 0, 0}, left{R::side_left, 90, 0}, right{R::side_right, -90, 0};
    const auto scene_direction = [&](Direction d) {
        return hz == rate && (d.role == front.role || d.role == left.role || d.role == right.role);
    };
    const auto response = [&](Direction d, const Poses& poses = {}) {
        auto direct = bed(d.role, {1.0f}, poses);
        // The scene and direct IAMF/OAR paths are available at 48 kHz.
        if (!scene_direction(d)) return direct;
        const std::uint32_t total = 2048;
        auto r = binaural("sadie-ii-d2", 256, {shared});
        auto ears = render(*r, object(impulse(total, 0), d.az), total, poses);
        for (auto& ear : ears) {
            ear.erase(ear.begin(), ear.begin() + r->delay_samples());
            ear.resize(set.bank().length);
        }
        CHECK(max_difference(ears, direct) < 1e-5);
        return ears;
    };
    // The direction's response from the components.
    const auto expected = [&](double az, double el) {
        const auto y = detail::sh_sn3d(az, el);
        Ears out(2, std::vector<float>(set.bank().length));
        for (std::size_t e = 0; e < 2; ++e)
            for (std::uint32_t t = 0; t < set.bank().length; ++t) {
                double sum = 0;
                for (std::size_t k = 0; k < 16; ++k)
                    sum += y[k] * (e ? set.bank().right : set.bank().left)[k * set.bank().length + t];
                out[e][t] = static_cast<float>(sum);
            }
        return out;
    };
    // All 7.1.4 feeds have exact measurements, including the separate LFE.
    constexpr Direction feeds[]{front, left, right, {R::front_left, 30, 0}, {R::front_right, -30, 0},
                                {R::rear_left, 135, 0}, {R::rear_right, -135, 0}, {R::lfe, 0, -30},
                                {R::top_front_left, 45, 45}, {R::top_front_right, -45, 45},
                                {R::top_rear_left, 135, 45}, {R::top_rear_right, -135, 45}};
    for (const auto d : feeds) {
        const auto ours = response(d);
        const auto direct = expected(d.az, d.el);
        const auto difference = max_difference(ours, direct);
        CHECK(difference < 1e-5);
        if (scene_direction(d)) CHECK(max_difference(iamf_response(set.bank(), d.az), direct) < 1e-5);
        const auto truth = data.at(d.az, d.el);
        // Gain-matched comparison against the measured responses.
        std::array<std::vector<float>, 2> scaled{ours[0], ours[1]};
        for (auto& ear : scaled)
            for (auto& x : ear) x = static_cast<float>(x / set.gain());
        const int lag = itd(scaled[0], scaled[1], hz), measured_lag = itd(truth[0], truth[1], hz);
        const double level = ild(scaled[0], scaled[1]), measured_level = ild(truth[0], truth[1]);
        const double spectral = (spectral_error(scaled[0], truth[0], hz) + spectral_error(scaled[1], truth[1], hz)) / 2;
        std::cout << "az " << d.az << " el " << d.el << ", ITD " << lag << " samples (measured " << measured_lag
                  << "), ILD " << level << " dB (measured " << measured_level << "), mean |dB| difference "
                  << spectral << ", max |render - SH| " << difference << ", ear energy " << energy(ours[0])
                  << " / " << energy(ours[1]) << "\n";
        const bool ahead = d.role == front.role;
        if (ahead) {
            const auto peak_sample = [](const auto& ear) {
                return std::ranges::max_element(ear, {}, [](float x) { return std::abs(x); }) - ear.begin();
            };
            std::cout << "frontal peak L/R " << peak_sample(ours[0]) << "/" << peak_sample(ours[1])
                      << " samples (measured " << peak_sample(truth[0]) << "/" << peak_sample(truth[1]) << ")\n";
        }
        // Keep the time tolerance constant as the number of samples doubles.
        CHECK(std::abs(lag - measured_lag) <= (ahead ? 1 : 2) * static_cast<int>(hz / rate));
        CHECK(std::abs(level - measured_level) <= (ahead ? 1.0 : 3.0));
        CHECK(spectral <= (ahead ? 2.0 : 4.5));
    }
    // Straight ahead is louder at neither ear by more than the head's own asymmetry.
    {
        const auto ahead = response(front);
        CHECK(std::abs(ild(ahead[0], ahead[1])) < 1.5);
        const auto l = response(left), r = response(right);
        CHECK(ild(l[0], l[1]) > 10 && ild(r[0], r[1]) < -10);
    }
    // Head turns: a source in front heard with the head turned 90 degrees to
    // the left equals a source on the right with the head still, and the
    // other way round.
    CHECK(max_difference(response(front, {{0, yaw(90)}}), response(right)) < 1e-5);
    CHECK(max_difference(response(front, {{0, yaw(-90)}}), response(left)) < 1e-5);
    CHECK(max_difference(response(left, {{0, yaw(90)}}), response(front)) < 1e-5);
    {
        // Raising the gaze by 30 degrees lowers a source in front by as much.
        const std::array<std::array<double, 2>, 1> ahead{{{0, 0}}}, below{{{0, -30}}};
        detail::ShBinauralEngine raised(set.bank(), ahead, 256), lowered(set.bank(), below, 256);
        raised.turn(pitch(30));
        std::vector<float> in(256), a(512), b(512);
        in[0] = 1;
        double worst = 0;
        for (int blocks = 0; blocks < 2; ++blocks) {
            raised.process(in.data(), a.data());
            lowered.process(in.data(), b.data());
            for (std::size_t t = 0; t < a.size(); ++t) worst = std::max(worst, double(std::abs(a[t] - b[t])));
            in[0] = 0;
        }
        CHECK(worst < 1e-5);
    }
    {
        // A steady turn from 0 to 90 degrees left over one second moves a
        // source in front steadily to the right ear; near the side the level
        // difference levels off at that of a source on the right.
        Poses turn;
        for (std::int64_t t = 0; t <= hz; t += hz / 100) turn.push_back({t, yaw(90.0 * double(t) / hz)});
        const auto signal = noise(hz, 31);
        const auto ears = hz == rate ? render(*binaural("sadie-ii-d2", 256, {shared}), object(signal, 0), hz, turn)
                                     : bed(R::centre, signal, turn);
        if (hz != rate) {
            const auto restored = bed(R::centre, signal, turn, true);
            const auto difference = max_difference(ears, restored);
            std::cout << "snapshot restore (sadie-ii-d2 bed): max |difference| " << difference << "\n";
            CHECK(difference < 1e-6 * peak(ears));
        }
        std::vector<double> levels;
        const auto step = hz / 10;
        for (std::uint32_t at = step / 2; at + step <= hz; at += step) {
            const auto window = [&](std::size_t e) { return std::span(ears[e]).subspan(at, step); };
            levels.push_back(10 * std::log10(energy(window(0)) / energy(window(1))));
        }
        std::cout << "steady turn, level difference per 100 ms:";
        for (const double level : levels) std::cout << " " << level;
        std::cout << "\n";
        for (std::size_t i = 1; i + 2 < levels.size(); ++i) CHECK(levels[i] < levels[i - 1] - 0.5);
        const auto side = response(right);
        CHECK(std::abs(levels.back() - ild(side[0], side[1])) < 1.5);
    }
    if (hz == rate) snapshots(shared, "oar-direct");
    std::cout << "SADIE II acceptance passed\n";
#endif
}

} // namespace

int main(int argc, char** argv) {
    try {
        rotation();
        configuration();
        engine_against_liboar();
        snapshots(copy_of_direct(), "oar-reverberant");
        fit();
        fit_density_boundary();
        fit_clocks();
        std::vector<std::byte> file;
        if (argc > 1) file = read_file(argv[1]);
        sofa_refusals(argc > 1 ? &file : nullptr);
        if (argc > 1) sadie(file);
        else std::cout << "SADIE II acceptance skipped: no SOFA file given\n";
    } catch (const std::exception& error) {
        std::cerr << "external_hrtf_tests: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
