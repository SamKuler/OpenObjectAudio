// SPDX-License-Identifier: Apache-2.0
#include <ooa/iamf_mp4.hpp>
#include "../container/mp4_index.hpp"

namespace ooa {
namespace {
using namespace mp4;

// The entries of a 'roll' sample group description (ISO/IEC 14496-12 8.9.3).
struct Roll {
    std::vector<std::int16_t> distances; // By group_description_index - 1.
    std::uint32_t default_index{};       // Version 2: the entry of the samples no 'sbgp' maps.
};

std::optional<Roll> roll_descriptions(const std::vector<Box>& boxes) {
    std::optional<Roll> out;
    for (const auto& box : boxes) {
        if (box.type != code("sgpd")) continue;
        auto c = box.cursor();
        const auto version = full_box(c).version;
        if (c.u32() != code("roll")) continue;
        if (out) invalid(box.offset, "two 'roll' sample group descriptions");
        Roll roll;
        std::uint32_t length = 2;
        if (version >= 1) length = c.u32();
        if (version >= 2) roll.default_index = c.u32();
        const auto count = c.u32();
        if (count > c.remaining() / 2) invalid(box.offset, "sgpd entry count");
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto size = version >= 1 && length == 0 ? c.u32() : length;
            if (size < 2) invalid(box.offset, "roll entry shorter than its distance");
            const auto at = c.offset();
            auto entry = Cursor(c.take(size), at);
            roll.distances.push_back(entry.s16());
        }
        out = std::move(roll);
    }
    return out;
}

// The runs of a 'roll' sample-to-group box (8.9.2): sample counts and group indices.
struct RollMap {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> runs;
    std::uint64_t offset{};
};

std::optional<RollMap> roll_mapping(const std::vector<Box>& boxes) {
    std::optional<RollMap> out;
    for (const auto& box : boxes) {
        if (box.type != code("sbgp")) continue;
        auto c = box.cursor();
        const auto version = full_box(c).version;
        if (c.u32() != code("roll")) continue;
        if (out) invalid(box.offset, "two 'roll' sample-to-group boxes");
        if (version == 1) c.u32(); // grouping_type_parameter
        const auto count = c.u32();
        if (count > c.remaining() / 8) invalid(box.offset, "sbgp entry count");
        RollMap map{{}, box.offset};
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto samples = c.u32();
            map.runs.emplace_back(samples, c.u32());
        }
        out = std::move(map);
    }
    return out;
}

// The 'roll' groups of one track's samples so far: as 'sbgp' boxes and
// defaults associate them, and as they would be if the single description in
// each scope ('traf', else 'stbl') stood for its samples, which writers that
// never map them (libiamf's conformance files) intend.
struct TrackRoll {
    std::optional<Roll> movie; // The descriptions in 'stbl'.
    std::set<std::int16_t> distances, implied_distances;
    std::uint64_t members{}, implied_members{};
    bool mapped{};            // An 'sbgp' or a default entry appeared.
    std::uint64_t conflict{}, implied_conflict{}; // Where a second distance appears.

    // Gives the next `count` samples their groups: the runs in order, then the
    // default entry for the samples the runs leave. In a track fragment an index
    // above 0x10000 names the fragment's own description (8.9.4).
    void associate(std::uint64_t count, const std::optional<RollMap>& map, const std::optional<Roll>& local,
                   std::uint32_t default_index, std::uint64_t where) {
        auto member = [&](std::uint32_t index, std::uint64_t n, std::uint64_t at) {
            if (!index || !n) return;
            const Roll* table = movie ? &*movie : nullptr;
            if (index > 0x10000) {
                table = local ? &*local : nullptr;
                index -= 0x10000;
            }
            if (!table || index > table->distances.size()) invalid(at, "a 'roll' group index without a description");
            if (distances.insert(table->distances[index - 1]).second && distances.size() == 2) conflict = at;
            members += n;
        };
        std::uint64_t covered = 0;
        if (map) {
            for (const auto& [samples, index] : map->runs) {
                const auto n = std::min<std::uint64_t>(samples, count - covered);
                member(index, n, map->offset);
                covered += n;
            }
        }
        member(default_index, count - covered, where);
        mapped |= map || default_index;
        const Roll* scope = local ? &*local : movie ? &*movie : nullptr;
        if (!map && !default_index && count && scope && scope->distances.size() == 1) {
            if (implied_distances.insert(scope->distances.front()).second && implied_distances.size() == 2)
                implied_conflict = where;
            implied_members += count;
        }
    }
};

struct IamfFormat {
    using File = IamfMp4File;
    using Track = IamfMp4Track;
    using Sample = IamfMp4Sample;
    using Edit = IamfMp4Edit;
    using Limits = IamfMp4Limits;
    static constexpr auto composition_error = "composition offsets in an IAMF track";
    std::vector<MediaExtent> media;
    std::map<std::uint32_t, TrackRoll> rolls;

    static bool selected(const File& file) { return file.iamf_entry_seen; }
    static bool select(File& file, IamfMp4TrackSummary& summary, const std::vector<Box>& entries) {
        summary.iamf = std::ranges::any_of(entries, [](const Box& b) { return b.type == code("iamf"); });
        file.iamf_entry_seen |= summary.iamf;
        return summary.iamf;
    }

    // AudioSampleEntry('iamf') with its IAConfigurationBox (section 6.2.3, 6.2.4).
    static IamfMp4SampleEntry sample_entry(const Box& entry, const DataReferences& refs) {
        IamfMp4SampleEntry out;
        auto c = entry.cursor();
        c.skip(6); // SampleEntry reserved
        local_media(refs, static_cast<unsigned>(c.uint(2)), "IAMF");
        const auto version = c.uint(2);
        if (version != 0)
            fail(Issue::unsupported, entry.offset, "IAMF sample entry is not a version 0 AudioSampleEntry");
        c.skip(6 + 2 + 2 + 2 + 2 + 4); // reserved, channelcount, samplesize, pre_defined, reserved, samplerate
        const auto boxes = rest(c);
        const auto* iacb = find(boxes, code("iacb"));
        if (!iacb) invalid(entry.offset, "IAMF sample entry without an iacb box");
        auto b = iacb->cursor();
        const auto version_byte = b.uint(1);
        if (version_byte != 1)
            fail(Issue::unsupported, iacb->offset,
                 "iacb configurationVersion " + std::to_string(version_byte) + " is not 1");
        const auto size = b.leb128();
        if (size > b.remaining()) invalid(b.offset(), "configOBUs past the end of the iacb box");
        out.descriptors_offset = b.offset();
        const auto obus = b.take(static_cast<std::size_t>(size));
        out.descriptors.assign(obus.begin(), obus.end());
        return out;
    }

    static void configure(Track& out, const IamfMp4TrackSummary&, const std::vector<Box>& info,
                          const std::vector<Box>& entries) {
        const auto refs = data_references(info, entries.front().offset, "IAMF");
        for (const auto& entry : entries) {
            if (entry.type != code("iamf"))
                fail(Issue::unsupported, entry.offset, "an IAMF track with sample entries of another type");
            out.entries.push_back(sample_entry(entry, refs));
        }
        out.descriptors = out.entries.front().descriptors;
        out.descriptors_offset = out.entries.front().descriptors_offset;
    }

    void validate(const Track&, const Sample& sample) const {
        if (!sample.size) invalid(sample.offset, "empty IAMF sample");
        media_extent(media, sample, "IAMF");
    }

    void initial(const Track& out, const std::vector<Box>& table, std::uint64_t offset) {
        auto& roll = rolls[out.track_id];
        roll = {};
        roll.movie = roll_descriptions(table);
        roll.associate(out.samples.size(), roll_mapping(table), std::nullopt,
                       roll.movie ? roll.movie->default_index : 0, offset);
    }

    void fragment(const Track& track, const std::vector<Box>& boxes, std::size_t first_sample,
                  std::uint64_t offset) {
        // Each run advances by nonnegative durations. A new fragment may
        // introduce a gap, but a time must still identify at most one sample.
        if (first_sample && first_sample < track.samples.size()) {
            const auto& previous = track.samples[first_sample - 1];
            if (track.samples[first_sample].decode_time < previous.decode_time + previous.duration)
                invalid(offset, "overlapping IAMF sample times");
        }
        auto& roll = rolls[track.track_id];
        const auto local = roll_descriptions(boxes);
        const auto default_index = local && local->default_index ? 0x10000 + local->default_index
                                   : roll.movie                   ? roll.movie->default_index
                                                                  : 0;
        roll.associate(track.samples.size() - first_sample, roll_mapping(boxes), local, default_index,
                       offset);
    }

    void finish(File& file) const {
        for (auto& track : file.tracks) {
            const auto& roll = rolls.at(track.track_id);
            track.roll_implied = !roll.mapped && roll.implied_members;
            const auto& distances = track.roll_implied ? roll.implied_distances : roll.distances;
            if (distances.size() > 1) {
                Failure{Issue::invalid_data, track.roll_implied ? roll.implied_conflict : roll.conflict,
                        "an IAMF track with several roll distances"}.report(file.all_tracks[track.index]);
                continue;
            }
            if (!distances.empty()) track.roll_distance = *distances.begin();
            track.roll_samples = track.roll_implied ? roll.implied_members : roll.members;
        }
        std::erase_if(file.tracks, [&](const Track& track) {
            return file.all_tracks[track.index].status != IamfMp4Status::ok;
        });
        if (!file.tracks.empty()) return;
        const auto first = std::ranges::find_if(file.all_tracks, &IamfMp4TrackSummary::iamf);
        if (first == file.all_tracks.end()) {
            file.status = IamfMp4Status::no_iamf_track;
            file.message = "no IAMF track";
            file.all_tracks.clear();
            return;
        }
        file.status = first->status;
        file.error_offset = first->error_offset;
        file.message = first->message;
    }
};

// Seeking needs the entry boundary only inside the pre-roll window.
std::size_t run_start(const IamfMp4Track& track, std::size_t sample, std::size_t earliest) noexcept {
    const auto& samples = track.samples;
    if (sample >= samples.size()) return sample;
    while (sample > earliest && samples[sample - 1].entry == samples[sample].entry) --sample;
    return sample;
}
} // namespace

IamfMp4File read_iamf_mp4(std::uint64_t file_size, const IamfMp4ReadAt& read, const IamfMp4Limits& limits) {
    return mp4::read_index<IamfFormat>(file_size, read, limits);
}

std::size_t iamf_mp4_preroll_start(std::size_t target, std::int16_t roll_distance) noexcept {
    const std::size_t frames = roll_distance < 0 ? std::size_t(-std::int32_t(roll_distance)) : 0;
    return target > frames ? target - frames : 0;
}

std::size_t iamf_mp4_run_start(const IamfMp4Track& track, std::size_t sample) noexcept {
    return run_start(track, sample, 0);
}

std::size_t iamf_mp4_preroll_start(const IamfMp4Track& track, std::size_t target) noexcept {
    return run_start(track, target, iamf_mp4_preroll_start(target, track.roll_distance.value_or(0)));
}

} // namespace ooa
