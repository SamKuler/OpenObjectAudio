// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../src/cli/truehd_input.hpp"

#include <cstdio>
#include <iostream>
#include <memory>
#include <vector>

template<class Transform>
int truehd_file(const char* source, const char* path, const TruehdRange& range, Transform transform) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        std::cerr << "Cannot read input\n";
        return 2;
    }
    auto* output = std::fopen(path, "wbx");
    if (!output) {
        std::cerr << "Cannot create output (expected a new file)\n";
        return 2;
    }
    bool ok = false;
    try {
        TruehdInput stream(input, source, range);
        ok = transform(stream, output);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
    }
    const bool closed = std::fclose(output) == 0;
    if (!closed) std::cerr << "PCM close error\n";
    if (ok && closed) return 0;
    std::remove(path);
    return 1;
}

// One line for MP4 edits that replay media: saved worker states, and the
// most frames decoded again behind the furthest packet and before a replay start.
inline void report_replays(const TruehdInput& input) {
    if (!input.replays()) return;
    std::cout << "replay: " << input.replay_points() << " saved states, " << input.replay_distance()
              << " frames back, " << input.replay_preroll() << " frames preroll\n";
}

// Workers are held by pointer so that an MP4 edit list can replay earlier
// media with a copy of a saved worker. copy(worker) returns an independent
// copy. drain(worker) runs after each finish, for filters with a tail.
template<class Worker, class Copy, class Consume, class Drain>
bool truehd_blocks(TruehdInput& input, std::unique_ptr<Worker>& worker, Copy copy, Consume consume, Drain drain) {
    const auto failed = [&](const auto& result) {
        // A deferred error can refer to an AU before the latest companion.
        std::cerr << (input.companion_frames() ? "TrueHD AU at elementary byte " : "TrueHD AU at byte ")
                  << input.timestamp().size() + result.byte_offset << ": " << result.error << '\n';
        return false;
    };
    std::vector<std::unique_ptr<Worker>> saved;
    const auto save = [&](unsigned id) {
        if (saved.size() <= id) saved.resize(id + 1);
        saved[id] = copy(*worker);
    };
    // Slot 0 parks the worker that reached the furthest packet. It resumes once.
    const auto restore = [&](unsigned id) { worker = id ? copy(*saved.at(id)) : std::move(saved.at(0)); };
    for (;;) {
        auto bytes = input.next(save, restore);
        if (bytes.empty()) {
            if (!input.at_end()) return true;
            const auto end = worker->finish();
            if (end.status != ooa::TruehdStatus::end) return failed(end);
            if (!drain(*worker)) return false;
            if (!input.more()) return true;
            continue;
        }
        while (!bytes.empty()) {
            const auto block = worker->push(bytes);
            if (block.status == ooa::TruehdStatus::error) return failed(block);
            bytes = bytes.subspan(block.consumed_bytes);
            if (block.status == ooa::TruehdStatus::need_input) break;
            if (!consume(block)) return false;
        }
    }
}
