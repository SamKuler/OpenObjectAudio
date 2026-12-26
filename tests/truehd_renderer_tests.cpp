// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;
using Blocks = std::vector<TruehdRenderResult>;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

std::vector<std::uint8_t> read(const char* path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

Blocks render(TruehdRenderer& worker, Bytes input, unsigned chunk, std::uint64_t epoch) {
    Blocks blocks;
    while (!input.empty()) {
        const auto bytes = input.first(std::min<std::size_t>(chunk, input.size()));
        const auto block = worker.push(bytes);
        CHECK(block.consumed_bytes && block.consumed_bytes <= bytes.size());
        input = input.subspan(block.consumed_bytes);
        if (block.status == TruehdStatus::need_input) continue;
        CHECK(block.status == TruehdStatus::unit_ready);
        CHECK(block.channels == 6 && block.epoch == epoch);
        blocks.push_back(block);
    }
    CHECK(worker.finish().status == TruehdStatus::end);
    return blocks;
}

void compare(const Blocks& actual, std::span<const TruehdRenderResult> expected) {
    CHECK(actual.size() == expected.size());
    for (std::size_t i = 0; i < actual.size(); ++i) {
        CHECK(actual[i].output_sample == expected[i].output_sample);
        CHECK(actual[i].byte_offset == expected[i].byte_offset);
        CHECK(actual[i].frames == expected[i].frames);
        CHECK(actual[i].planes == expected[i].planes);
    }
}

void check(Bytes input, Bytes divergence, Bytes reuse) {
    OamdRenderConfig config{make_oamd_layout(OamdLayout::surround_5_1), 48000, 14};
    std::swap(config.target[0], config.target[5]);
    auto setup = TruehdRenderer::create(config);
    CHECK(setup.renderer);
    auto& worker = *setup.renderer;
    const auto reference = render(worker, input, 16384, 14);
    CHECK(reference.size() == 9 && reference.back().frames == 33);
    for (unsigned i = 0; i < reference.size(); ++i)
        CHECK(reference[i].output_sample == 65520 + i * 40);
    CHECK(reference[1].planes[5][15] < 0 && reference[1].planes[0][15] == 0);
    CHECK(reference.back().planes[1][32] == 40.0f / 512);
    CHECK(worker.push(input).status == TruehdStatus::error);

    // A snapshot owns buffered bytes even inside an AU. Resume before the
    // delayed event, during each ramp, and before the final trimmed AU.
    for (unsigned n : {0, 1, 2, 3, 8}) {
        worker.reset(15);
        const auto pos = reference[n].byte_offset + 3;
        auto prefix = input.first(pos);
        while (!prefix.empty()) {
            const auto step = worker.push(prefix);
            CHECK(step.consumed_bytes);
            prefix = prefix.subspan(step.consumed_bytes);
        }
        auto saved = worker.clone(16);
        CHECK(worker.finish().error == "truncated_unit");
        worker.reset(17);
        auto branch = saved->clone(18);
        compare(render(*saved, input.subspan(pos), 1, 16), std::span(reference).subspan(n));
        saved.reset();
        compare(render(*branch, input.subspan(pos), 79, 18), std::span(reference).subspan(n));
    }

    // A pending onset after a shortened file fails at finish. Every call
    // retains the source offset until reset clears that aborted timeline.
    CHECK(worker.push(input).frames == 40);
    CHECK(worker.finish().error == "oamd_update_out_of_range");
    const auto failed = worker.push(input);
    CHECK(failed.status == TruehdStatus::error && !failed.consumed_bytes && !failed.byte_offset);
    CHECK(failed.error == "oamd_update_out_of_range");
    worker.reset(19);
    compare(render(worker, input, 1, 19), reference);

    // A copied worker retains the coded divergence predecessor. A reset
    // worker must get it from the new input before accepting a reuse.
    worker.reset(20);
    const auto first = worker.push(divergence);
    CHECK(first.status == TruehdStatus::unit_ready && first.planes[5][0] > 0);
    auto saved = worker.clone(21);
    worker.reset(22);
    const auto missing = worker.push(reuse);
    CHECK(missing.render_error == OamdRenderError::missing_metadata);
    CHECK(worker.finish().render_error == OamdRenderError::missing_metadata);
    CHECK(worker.push(divergence).consumed_bytes == 0);
    setup.renderer.reset();
    const auto rest = render(*saved, divergence.subspan(first.consumed_bytes), 7, 21);
    CHECK(rest.size() == 1 && rest.front().planes == first.planes);

    config.cold_start = OamdColdStart::first_target;
    const auto direct = render(*TruehdRenderer::create(config).renderer, input, 83, 14);
    CHECK(direct[1].planes[5][14] == 0 && direct[1].planes[5][15] == -96.0f / 512);
    config.sample_rate = 44100;
    CHECK(TruehdRenderer::create(config).error == OamdRenderError::invalid_sample_rate);
}

void check_clock(Bytes input, TruehdEvolutionClock clock, int outer) {
    OamdRenderConfig config{make_oamd_layout(OamdLayout::surround_5_1), 48000, 18};
    auto setup = TruehdRenderer::create_native(config, false, clock);
    CHECK(setup.renderer);
    auto& worker = *setup.renderer;
    const auto first = worker.push_native(input);
    CHECK(first.status == TruehdStatus::unit_ready && first.sample_rate == 96000 && first.frames == 80);
    CHECK(first.channels == 6 && first.output_sample == 0 && first.epoch == 18);
    const auto tail = input.subspan(first.consumed_bytes);
    auto saved = worker.clone(19);
    // Coverage ends in the following AU. Its successor must begin there
    // and may extend to the nominal AU end even with only 17 valid frames.
    CHECK(worker.finish_native().error == "unsupported_oamd_duration");
    const auto last = saved->push_native(tail);
    CHECK(last.status == TruehdStatus::unit_ready && last.frames == 17 && last.output_sample == 80);
    CHECK(last.sample_rate == 96000 && last.epoch == 19 && saved->finish().status == TruehdStatus::end);
    for (int i = 0; i < 97; ++i) {
        const auto& block = i < 80 ? first : last;
        const double gain = std::clamp((i - outer - 16 + 1) / 15.0, 0.0, 1.0);
        const bool switched = i >= 80 + outer;
        CHECK(std::abs(block.planes[0][i % 80] - (switched ? 0.0 : gain * 96 / 512)) < 3e-8);
        CHECK(block.planes[1][i % 80] == (switched ? -64.0f / 512 : 0.0f));
    }
    worker.reset(20);
    CHECK(worker.push_native(input).planes == first.planes);
    CHECK(worker.push_native(tail).planes == last.planes);
    CHECK(worker.finish_native().status == TruehdStatus::end);

    worker.reset(21);
    CHECK(worker.push(input).error == "requires_48khz");
    const auto other = clock == TruehdEvolutionClock::pcm ? TruehdEvolutionClock::metadata_48k
                                                           : TruehdEvolutionClock::pcm;
    auto wrong = TruehdRenderer::create_native(config, false, other).renderer;
    CHECK(wrong);
    // Reading 40 as PCM ends coverage inside AU 0. Doubling 80 puts
    // the end beyond the start of the next update in AU 1.
    const auto start = wrong->push_native(input);
    if (other == TruehdEvolutionClock::pcm) {
        CHECK(start.error == "unsupported_oamd_duration");
    } else {
        CHECK(start.status == TruehdStatus::unit_ready);
        CHECK(wrong->push_native(tail).error == "unsupported_oamd_duration");
    }
}
} // namespace

int main(int argc, char** argv) try {
    CHECK(argc == 6);
    check(read(argv[1]), read(argv[2]), read(argv[3]));
    check_clock(read(argv[4]), TruehdEvolutionClock::pcm, 7);
    check_clock(read(argv[5]), TruehdEvolutionClock::metadata_48k, 14);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
