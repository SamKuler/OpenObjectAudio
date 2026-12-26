// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_segments.hpp>

#include "byte_order.hpp"
#include "truehd_sample_clock.hpp"
#include "container/mp4_index.hpp"

#include <algorithm>
#include <deque>
#include <iterator>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace ooa {
namespace {

using mp4::Box;
using mp4::code;
using mp4::Defaults;
using mp4::full_box;
using mp4::unique_box;

struct Problem {
    TruehdFeedStatus status;
    std::uint64_t offset;
    std::string message;
};
[[noreturn]] void invalid(std::uint64_t offset, std::string message) {
    throw Problem{TruehdFeedStatus::invalid_data, offset, std::move(message)};
}
[[noreturn]] void unsupported(std::uint64_t offset, std::string message) {
    throw Problem{TruehdFeedStatus::unsupported, offset, std::move(message)};
}

// The shared MP4 helpers report through their own exception type.
template<class Step> auto guarded(Step&& step) {
    try {
        return step();
    } catch (const mp4::Failure& failure) {
        throw Problem{failure.status == mp4::Issue::unsupported ? TruehdFeedStatus::unsupported
                                                                : TruehdFeedStatus::invalid_data,
                      failure.offset, failure.message};
    }
}

TruehdFeedResult accepted(std::uint64_t segment) {
    TruehdFeedResult result;
    result.segment = segment;
    return result;
}

std::uint64_t fnv(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto byte : bytes) hash = (hash ^ byte) * 0x100000001b3ULL;
    return hash;
}

struct Sample {
    std::uint64_t offset;
    std::uint32_t size, duration, repeat;
};

struct Fragment {
    std::uint64_t offset, size, hash; // moof through mdat.
    std::uint64_t sequence, tfdt;
    std::size_t first, count; // Samples of the selected track.
};

struct Parsed {
    std::vector<Fragment> fragments;
    std::vector<Sample> samples;
};

struct Track {
    TruehdTrackFormat format;
    unsigned rate_code{};
    std::map<std::uint32_t, Defaults> trex;
};

// One level of sidx for the selected track. Each reference covers whole
// moof/mdat pairs that follow it in the same segment.
struct Index {
    std::uint64_t offset, next_byte, time;
    std::deque<std::pair<std::uint64_t, std::uint64_t>> references; // size, duration
};

Track read_init(std::span<const std::uint8_t> init, std::uint32_t wanted) {
    return guarded([&] {
        Track out;
        const auto top = mp4::children(init, 0);
        const auto* brand = unique_box(top, code("ftyp"));
        if (!brand || brand->body.size() < 8 || brand->body.size() % 4) invalid(0, "missing or invalid ftyp");
        const Box* movie = nullptr;
        for (const auto& box : top) {
            if (box.type == code("moov")) {
                if (movie || box.offset < brand->offset) invalid(box.offset, "expected one moov after ftyp");
                movie = &box;
            } else if (box.type == code("moof") || box.type == code("mdat")) {
                invalid(box.offset, "media in the initialization segment");
            } else if (box.type != code("ftyp") && box.type != code("free") && box.type != code("skip")) {
                unsupported(box.offset, "box " + mp4::fourcc(box.type) + " in the initialization segment");
            }
        }
        if (!movie) invalid(0, "no moov box");
        const auto boxes = mp4::children(movie->body, movie->body_offset);
        if (!unique_box(boxes, code("mvhd"))) invalid(movie->offset, "no mvhd box");
        const auto* extends = unique_box(boxes, code("mvex"));
        if (!extends) unsupported(movie->offset, "not a fragmented movie");
        for (const auto& box : mp4::children(extends->body, extends->body_offset)) {
            if (box.type != code("trex")) continue;
            auto c = box.cursor();
            if (c.u32() || c.remaining() != 20) invalid(box.offset, "invalid trex");
            const auto id = c.u32();
            Defaults d{c.u32(), c.u32(), c.u32(), c.u32()};
            if (!id || !out.trex.emplace(id, d).second) invalid(box.offset, "invalid trex track ID");
        }

        std::vector<Box> chosen_trak, media, info;
        Box entry;
        std::set<std::uint32_t> ids;
        for (const auto& trak : boxes) {
            if (trak.type != code("trak")) continue;
            auto parts = mp4::children(trak.body, trak.body_offset);
            const auto* tkhd = unique_box(parts, code("tkhd"));
            if (!tkhd) invalid(trak.offset, "no tkhd box");
            auto t = tkhd->cursor();
            t.skip(mp4::time_header(t).version == 1 ? 16 : 8);
            const auto id = t.u32();
            if (!id || !ids.insert(id).second) invalid(tkhd->offset, "invalid or duplicate MP4 track ID");
            const auto* mdia = unique_box(parts, code("mdia"));
            if (!mdia) continue;
            auto track_media = mp4::children(mdia->body, mdia->body_offset);
            const auto* minf = unique_box(track_media, code("minf"));
            if (!minf) continue;
            auto track_info = mp4::children(minf->body, minf->body_offset);
            const auto* stbl = unique_box(track_info, code("stbl"));
            if (!stbl) continue;
            const auto table = mp4::children(stbl->body, stbl->body_offset);
            for (const auto type : {code("stsz"), code("stz2"), code("stts"), code("stsc"), code("stco"), code("co64")}) {
                if (const auto* box = unique_box(table, type)) {
                    auto c = box->cursor();
                    mp4::version_zero(c);
                    if (type == code("stsz") || type == code("stz2")) c.u32();
                    if (c.u32()) unsupported(box->offset, "samples in the initialization segment");
                    if (c.remaining()) invalid(box->offset, "trailing data in an empty sample table");
                }
            }
            const auto* stsd = unique_box(table, code("stsd"));
            if (!stsd) continue;
            auto c = stsd->cursor();
            mp4::version_zero(c);
            const auto count = c.u32();
            const auto entries = mp4::rest(c);
            if (count != entries.size()) invalid(stsd->offset, "sample description count mismatch");
            const bool mlpa = std::ranges::any_of(entries, [](const Box& box) { return box.type == code("mlpa"); });
            if (wanted ? id != wanted : !mlpa) continue;
            if (out.format.track_id) invalid(trak.offset, "several mlpa tracks; choose one by track ID");
            if (!mlpa) unsupported(trak.offset, "selected track is not mlpa");
            if (count != 1) unsupported(stsd->offset, "multiple mlpa sample descriptions");
            chosen_trak = std::move(parts);
            media = std::move(track_media);
            info = std::move(track_info);
            entry = entries.front();
            out.format.track_id = id;
        }
        if (!out.format.track_id) invalid(movie->offset, wanted ? "no such track" : "no mlpa track");
        for (const auto& [id, defaults] : out.trex)
            if (!ids.contains(id)) invalid(extends->offset, "fragment defaults without a movie track");

        if (const auto* edts = unique_box(chosen_trak, code("edts"))) {
            const auto edits = mp4::children(edts->body, edts->body_offset);
            const auto* elst = unique_box(edits, code("elst"));
            if (elst) {
                auto c = elst->cursor();
                const auto version = full_box(c).version;
                if (version > 1) unsupported(elst->offset, "unknown elst version");
                const auto count = c.u32();
                // delay_moov writes a zero-length 1x placeholder.
                const bool placeholder = count == 1 && c.remaining() == (version ? 20u : 12u) &&
                                         !c.uint(version ? 8 : 4) && !c.uint(version ? 8 : 4) && c.u32() == 0x10000;
                if (!placeholder) unsupported(elst->offset, "edit lists are not applied to fed segments");
            }
        }
        const auto* mdhd = unique_box(media, code("mdhd"));
        if (!mdhd) invalid(entry.offset, "no mdhd box");
        auto m = mdhd->cursor();
        m.skip(mp4::time_header(m).version == 1 ? 16 : 8);
        out.format.timescale = m.u32();
        if (!out.format.timescale) invalid(mdhd->offset, "zero media timescale");
        const auto* hdlr = unique_box(media, code("hdlr"));
        if (!hdlr) invalid(entry.offset, "no hdlr box");
        auto h = hdlr->cursor();
        mp4::version_zero(h);
        h.u32();
        if (h.u32() != code("soun")) invalid(hdlr->offset, "mlpa outside a sound track");
        auto e = entry.cursor();
        e.skip(6);
        mp4::local_media(info, static_cast<unsigned>(e.uint(2)), entry.offset, "TrueHD");
        e.skip(8 + 2 + 2 + 4);
        // Dolby's mlpa replaces the 16.16 rate with a 32-bit integer.
        const auto sample_rate = e.u32();
        const auto children = mp4::rest(e);
        const auto* dmlp = unique_box(children, code("dmlp"));
        if (!dmlp || dmlp->body.size() != 10) invalid(entry.offset, "missing or invalid dmlp");
        out.rate_code = dmlp->body.front() >> 4;
        const auto shift = out.rate_code & 7u;
        if (shift > 2 || sample_rate != ((out.rate_code & 8u ? 44100u : 48000u) << shift))
            invalid(dmlp->offset, "dmlp format_info disagrees with the mlpa sample rate");
        out.format.sample_rate = sample_rate;
        out.format.frames_per_au = 40u << shift;
        if (!out.trex.contains(out.format.track_id)) invalid(extends->offset, "missing trex for the mlpa track");
        if (std::uint64_t{out.format.timescale} * out.format.frames_per_au < out.format.sample_rate)
            unsupported(mdhd->offset, "media clock is too coarse for one AU");
        return out;
    });
}

void check_index(Index& index, const Fragment& fragment, std::uint64_t duration) {
    if (index.references.empty()) return;
    auto& [size, span] = index.references.front();
    if (fragment.offset != index.next_byte || fragment.size > size || duration > span || fragment.tfdt != index.time)
        invalid(index.offset, "sidx disagrees with the media segment");
    index.next_byte += fragment.size;
    index.time += duration;
    size -= fragment.size;
    span -= duration;
    if (!size) {
        if (span) invalid(index.offset, "sidx disagrees with the media segment");
        index.references.pop_front();
    }
}

Parsed read_segment(std::span<const std::uint8_t> bytes, const Track& track) {
    return guarded([&] {
        Parsed out;
        const auto top = mp4::children(bytes, 0);
        std::optional<Index> index;
        for (std::size_t i = 0; i < top.size(); ++i) {
            const auto& box = top[i];
            if (box.type == code("styp")) {
                if (i || box.body.size() < 8 || box.body.size() % 4) invalid(box.offset, "invalid styp");
                continue;
            }
            if (box.type == code("emsg") || box.type == code("prft") || box.type == code("free") ||
                box.type == code("skip") || box.type == code("ssix"))
                continue;
            if (box.type == code("sidx")) {
                auto c = box.cursor();
                const auto [version, flags] = full_box(c);
                const unsigned width = version ? 8 : 4;
                const auto id = c.u32();
                const auto scale = c.u32();
                const auto earliest = c.uint(width);
                const auto first = c.uint(width);
                const auto count = c.u32(); // Reserved high half, then reference_count.
                const auto end = box.body_offset + box.body.size();
                if (version > 1 || flags || !count || count > UINT16_MAX || c.remaining() != count * 12 ||
                    first > bytes.size() - end)
                    invalid(box.offset, "invalid sidx");
                if (id != track.format.track_id) continue;
                if (index && !index->references.empty()) invalid(box.offset, "sidx before its previous references end");
                if (scale != track.format.timescale) invalid(box.offset, "sidx timescale differs from the track");
                Index next{box.offset, end + first, earliest, {}};
                for (std::uint64_t r = 0; r < count; ++r) {
                    const auto size = c.u32();
                    const auto duration = c.u32();
                    c.u32(); // SAP fields
                    if (size >> 31) unsupported(box.offset, "hierarchical sidx");
                    if (!size) invalid(box.offset, "empty sidx reference");
                    next.references.emplace_back(size, duration);
                }
                index = std::move(next);
                continue;
            }
            if (box.type == code("mdat")) invalid(box.offset, "mdat without a preceding moof");
            if (box.type != code("moof")) unsupported(box.offset, "box " + mp4::fourcc(box.type) + " in a media segment");
            if (i + 1 == top.size() || top[i + 1].type != code("mdat")) invalid(box.offset, "moof without a following mdat");
            const auto& mdat = top[++i];
            const auto boxes = mp4::children(box.body, box.body_offset);
            const auto* mfhd = unique_box(boxes, code("mfhd"));
            if (!mfhd) invalid(box.offset, "moof without mfhd");
            auto h = mfhd->cursor();
            if (h.u32() || h.remaining() != 4) invalid(mfhd->offset, "invalid mfhd");
            Fragment fragment{box.offset, mdat.body_offset + mdat.body.size() - box.offset, 0, h.u32(), 0,
                              out.samples.size(), 0};
            fragment.hash = fnv(bytes.subspan(box.offset, fragment.size));
            const auto end = mdat.body_offset + mdat.body.size();
            std::vector<mp4::MediaExtent> runs;
            std::uint64_t previous_end = box.offset;
            std::set<std::uint32_t> seen;
            bool selected_found = false;
            std::uint64_t duration_sum = 0;
            for (const auto& traf : boxes) {
                if (traf.type != code("traf")) continue;
                const auto parts = mp4::children(traf.body, traf.body_offset);
                const auto* tfhd = unique_box(parts, code("tfhd"));
                if (!tfhd) invalid(traf.offset, "traf without tfhd");
                auto t = tfhd->cursor();
                const auto [version, flags] = full_box(t);
                const auto id = t.u32();
                if (version || (flags & ~0x3003bu)) invalid(tfhd->offset, "invalid tfhd header");
                if (flags & 0x1) unsupported(tfhd->offset, "explicit base data offset in a fed segment");
                const auto defaults = track.trex.find(id);
                if (defaults == track.trex.end()) invalid(tfhd->offset, "fragment of a track without trex");
                if (!seen.insert(id).second) invalid(traf.offset, "duplicate track in MP4 fragment");
                Defaults d = defaults->second;
                if (flags & 0x2) d.description = t.u32();
                if (flags & 0x8) d.duration = t.u32();
                if (flags & 0x10) d.size = t.u32();
                if (flags & 0x20) t.u32();
                if (t.remaining()) invalid(tfhd->offset, "invalid tfhd size");
                const bool selected = id == track.format.track_id;
                const auto base = flags & 0x20000 ? box.offset : previous_end;
                if (selected) {
                    selected_found = true;
                    if (flags & 0x10000) unsupported(tfhd->offset, "empty track fragment duration");
                    if (d.description != 1) invalid(tfhd->offset, "sample description index without a sample entry");
                    const auto* tfdt = unique_box(parts, code("tfdt"));
                    if (!tfdt) invalid(traf.offset, "track fragment without tfdt");
                    auto c = tfdt->cursor();
                    const auto header = full_box(c);
                    fragment.tfdt = header.version == 1 ? c.u64() : c.u32();
                    if (header.version > 1 || header.flags || c.remaining()) invalid(tfdt->offset, "invalid tfdt");
                }
                std::uint64_t position = base;
                for (const auto& run : parts) {
                    if (run.type != code("trun")) continue;
                    auto r = run.cursor();
                    const auto [run_version, fields] = full_box(r);
                    const auto count = r.u32();
                    if (run_version > 1 || (fields & ~0xf05u) || (fields & 0x404) == 0x404)
                        invalid(run.offset, "invalid trun header");
                    if (fields & 0x1) {
                        const auto delta = static_cast<std::int32_t>(r.u32());
                        if (delta < 0 && std::uint64_t(-std::int64_t(delta)) > base) invalid(run.offset, "data offset");
                        position = base + static_cast<std::uint64_t>(std::int64_t(delta));
                    }
                    if (fields & 0x4) r.u32();
                    const unsigned per_sample = 4 * unsigned(!!(fields & 0x100) + !!(fields & 0x200) +
                                                             !!(fields & 0x400) + !!(fields & 0x800));
                    if (r.remaining() != std::uint64_t{count} * per_sample) invalid(run.offset, "trun sample count");
                    const auto begin = position;
                    if (!count || begin < mdat.body_offset || begin >= end)
                        invalid(run.offset, "empty or misplaced fragment run");
                    // A default-size run can describe billions of samples in
                    // one small box. Locate companion data in constant time.
                    if (!(fields & 0x200)) {
                        const auto extent = std::uint64_t{count} * d.size;
                        if (!d.size || extent > end - begin) invalid(run.offset, "fragment run outside its mdat");
                        if (!selected) {
                            position += extent;
                            runs.push_back({begin, position});
                            continue;
                        }
                    }
                    // Keep a constant run compact even for one-byte continuations.
                    const auto repeat = per_sample ? 1u : count;
                    for (std::uint32_t s = 0; s < count; s += repeat) {
                        const auto duration = fields & 0x100 ? r.u32() : d.duration;
                        const auto size = fields & 0x200 ? r.u32() : d.size;
                        if (fields & 0x400) r.u32();
                        const auto composition = fields & 0x800 ? r.u32() : 0;
                        if (!size || size > end - position) invalid(run.offset, "sample outside its mdat");
                        if (selected) {
                            if (composition) invalid(run.offset, "composition offset on a TrueHD sample");
                            if (!duration) invalid(run.offset, "zero duration on a TrueHD sample");
                            if (s == 0 && out.samples.size() > fragment.first) {
                                const auto& last = out.samples.back();
                                if (position < last.offset + std::uint64_t{last.size} * last.repeat)
                                    invalid(run.offset, "TrueHD samples overlap or run backwards");
                            }
                            const auto span = std::uint64_t{duration} * repeat;
                            if (span > UINT64_MAX - (fragment.tfdt + duration_sum))
                                invalid(run.offset, "decode time overflow");
                            out.samples.push_back({position, size, duration, repeat});
                            duration_sum += span;
                        }
                        position += std::uint64_t{size} * repeat;
                    }
                    runs.push_back({begin, position});
                }
                previous_end = position;
            }
            if (!selected_found) invalid(box.offset, "media fragment without the mlpa track");
            if (seen.size() > 1) {
                std::ranges::sort(runs, {}, &mp4::MediaExtent::begin);
                for (std::size_t r = 1; r < runs.size(); ++r)
                    if (runs[r].begin < runs[r - 1].end) invalid(runs[r].begin, "overlapping fragment runs");
            }
            fragment.count = out.samples.size() - fragment.first;
            if (!fragment.count) invalid(box.offset, "media fragment without TrueHD samples");
            if (index) check_index(*index, fragment, duration_sum);
            out.fragments.push_back(fragment);
        }
        if (index && !index->references.empty()) invalid(index->offset, "sidx references past the segment");
        if (out.fragments.empty()) invalid(0, "media segment without fragments");
        return out;
    });
}

} // namespace

struct TruehdSegmentFeed::State {
    enum class Phase { needed, requested, received, current };
    using Numbers = std::set<std::uint64_t>;
    struct Segment {
        Segment(std::uint64_t position, Numbers::iterator id, bool restart)
            : serial(position), key(id), discontinuity(restart) {}

        // Set iterators survive other insertions and erasures. A segment
        // can release its number directly on consumption or withdrawal.
        std::uint64_t number() const noexcept { return *key; }

        std::uint64_t serial;
        Numbers::iterator key;
        bool discontinuity;
        Phase phase{Phase::needed};
        std::uint64_t ticket{};
        unsigned failures{};
        std::vector<std::uint8_t> bytes;
        std::uint64_t hash{};
        Parsed parsed;
        // Whole AUs borrow the original bytes. Only those straddling a
        // sample boundary need separate storage.
        std::vector<std::uint8_t> joined;
        std::vector<TruehdFeedUnit> units;
        std::size_t next{};
    };
    struct Seen {
        std::uint64_t sequence, tfdt, size, hash;
    };
    struct Partial {
        TruehdFeedUnit unit; // The first byte owns the timestamp and position.
        std::vector<std::uint8_t> bytes;
    };
    struct Timeline {
        bool started{};
        std::uint64_t stretch{}, expected{}, sequence{};
        TruehdSampleClock clock;
        std::size_t recent_begin{};
        std::optional<Partial> partial;
    };

    Limits limits;
    std::optional<Track> track;
    std::optional<TruehdTrackFormat> format;
    // Segment numbers are host keys, independent of playback order. Index
    // the full schedule even when only a small request window is active.
    Numbers scheduled;
    std::deque<Segment> queue;
    struct Done {
        std::uint64_t ticket, number, size, hash, serial;
    };
    std::deque<Done> history;
    std::uint64_t next_serial{1}, next_ticket{1}, duplicates{};
    std::optional<TruehdFeedResult> error;
    std::optional<std::uint64_t> error_serial;
    Timeline timeline;
    // Free request slots while retaining the keys of all unreturned
    // pieces of one AU. Each contributes at least one byte. Rollback
    // truncates the current prefix rather than saving nested copies.
    struct Prefix {
        Numbers::iterator key;
        std::uint64_t duplicates, serial;
        std::size_t bytes, observations;
        Timeline before;
    };
    std::deque<Prefix> unreturned;
    // Only the latest 64 fragments of a stretch participate in duplicate
    // detection. Retain older entries once while a rollback can expose them.
    std::vector<Seen> observations;
    bool ended{};

    bool enqueue(std::uint64_t number, bool discontinuity) {
        if (timeline.partial && timeline.partial->unit.segment == number) return false;
        const auto [key, inserted] = scheduled.insert(number);
        if (!inserted) return false;
        try {
            queue.emplace_back(next_serial, key, discontinuity);
            ++next_serial;
        } catch (...) {
            scheduled.erase(key);
            throw;
        }
        return true;
    }

    // Only the active window can own tickets. Cancelling, retrying or
    // dropping a segment retires its ticket with no per-attempt history.
    Segment* by_ticket(std::uint64_t ticket) {
        if (!ticket) return nullptr;
        const auto window = std::min<std::size_t>(limits.window, queue.size());
        for (std::size_t i = 0; i < window; ++i)
            if (queue[i].ticket == ticket) return &queue[i];
        return nullptr;
    }

    void remember(const Segment& segment) {
        history.push_back({segment.ticket, segment.number(), segment.bytes.size(), segment.hash, segment.serial});
        if (history.size() > 4ULL * limits.window + 16) history.pop_front();
    }

    TruehdFeedResult attempt_failed(Segment& segment, TruehdFeedResult result) {
        ++segment.failures;
        segment.bytes.clear();
        segment.phase = Phase::needed;
        segment.ticket = 0;
        result.segment = segment.number();
        result.attempts_left = segment.failures >= limits.max_attempts ? 0 : limits.max_attempts - segment.failures;
        if (!result.attempts_left) {
            result.status = TruehdFeedStatus::fetch_failed;
            // Several requests can fail while the host drains its callbacks.
            // Dropping a later suffix must leave the earliest failure in force.
            if (!error_serial || segment.serial < *error_serial) {
                error = result;
                error_serial = segment.serial;
            }
        }
        return result;
    }

    TruehdFeedResult append(Segment& segment, std::span<const std::uint8_t> bytes, bool final) {
        if (bytes.size() > limits.max_segment_bytes - segment.bytes.size())
            return attempt_failed(segment, {TruehdFeedStatus::unsupported, 0, 0, 0, "segment larger than the limit"});
        segment.bytes.insert(segment.bytes.end(), bytes.begin(), bytes.end());
        if (!final) return accepted(segment.number());
        try {
            segment.parsed = read_segment(segment.bytes, *track);
        } catch (const Problem& problem) {
            return attempt_failed(segment, {problem.status, 0, problem.offset, 0, problem.message});
        }
        segment.hash = fnv(segment.bytes);
        segment.phase = Phase::received;
        return accepted(segment.number());
    }

    void stamp(std::span<TruehdFeedUnit> units, Timeline& next, const Sample& sample) const {
        const std::int64_t rate = format->sample_rate;
        const auto scale = std::int64_t{format->timescale} * format->frames_per_au;
        auto count = static_cast<std::int64_t>(units.size());
        auto phase = next.clock.phase;
        if (const auto* error = next.clock.advance(count, sample.duration, next.partial.has_value(), rate, scale, true))
            invalid(sample.offset, error);

        // Round inner boundaries down unless the phase or endpoint
        // requires rounding up. For a shared duration, plan for the upper
        // endpoint and leave only the final AU's duration open.
        const auto ticks = scale / rate;
        const auto fraction = scale % rate;
        auto extra = sample.duration + next.clock.maximum - count * ticks;
        for (auto& unit : units) {
            const bool up = phase - fraction <= -rate || extra == count;
            unit.decode_time = next.expected;
            unit.duration = static_cast<std::uint32_t>(ticks + up - (count == 1 ? next.clock.maximum : 0));
            next.expected += unit.duration;
            phase += (up ? rate : 0) - fraction;
            extra -= up;
            --count;
        }
    }

    void frame(Segment& segment, Timeline& next, const Sample& sample, bool stretch_start) const {
        auto bytes = std::span<const std::uint8_t>(segment.bytes).subspan(sample.offset, sample.size);
        const auto length = [](unsigned a, unsigned b, std::uint64_t offset) {
            const auto size = 2u * ((a << 8 | b) & 0xfffu);
            if (size < 8) invalid(offset, "invalid TrueHD AU length");
            return size;
        };
        // Reject a bad prefix while its segment is still replaceable.
        const auto check_header = [&](TruehdFeedUnit& unit, std::span<const std::uint8_t> au,
                                      std::uint64_t offset, bool complete) {
            if (au.size() < 8) return;
            unit.major_sync = read_be<std::uint32_t>(au.data() + 4) == 0xf8726fba;
            if (unit.major_sync && (au.size() == 8 ? complete : (au[8] >> 4) != track->rate_code))
                invalid(offset, "TrueHD major sync disagrees with the track sample rate");
            if (unit.stretch_start && !unit.major_sync)
                invalid(offset, "a stretch must begin at a TrueHD major sync");
        };

        auto& units = segment.units;
        if (next.partial) {
            const auto& prefix = next.partial->bytes;
            const auto size = length(prefix[0], prefix.size() == 1 ? bytes.front() : prefix[1], sample.offset);
            const auto tail = size - prefix.size();
            if (tail >= bytes.size()) {
                if (const auto* error = next.clock.continue_au(sample.duration, tail > bytes.size(), format->sample_rate))
                    invalid(sample.offset, error);
                next.partial->unit.duration += sample.duration;
                next.expected += sample.duration;
                if (tail > bytes.size()) {
                    auto& partial = *next.partial;
                    partial.bytes.insert(partial.bytes.end(), bytes.begin(), bytes.end());
                    check_header(partial.unit, partial.bytes, sample.offset, false);
                    return;
                }
            }
            // Runs are disjoint. All joined AUs fit in the segment plus
            // the incoming prefix, keeping previously issued spans stable.
            auto& joined = segment.joined;
            if (joined.empty()) joined.reserve(segment.bytes.size() + prefix.size());
            joined.insert(joined.end(), prefix.begin(), prefix.end());
            const auto suffix = bytes.first(tail);
            joined.insert(joined.end(), suffix.begin(), suffix.end());
            auto& unit = units.emplace_back(next.partial->unit);
            unit.bytes = std::span(joined).last(size);
            check_header(unit, unit.bytes, sample.offset, true);
            bytes = bytes.subspan(tail);
            next.partial.reset();
            if (bytes.empty()) return;
        }
        const auto first = units.size();
        while (!bytes.empty()) {
            auto& unit = units.emplace_back();
            unit.segment = segment.number();
            unit.segment_offset = sample.offset + sample.size - bytes.size();
            unit.stretch = next.stretch;
            unit.stretch_start = stretch_start && units.size() == 1;
            const auto size = bytes.size() == 1 ? 0 : length(bytes[0], bytes[1], unit.segment_offset);
            if (!size || size > bytes.size()) {
                check_header(unit, bytes, unit.segment_offset, false);
                next.partial.emplace().bytes.assign(bytes.begin(), bytes.end());
                break;
            }
            unit.bytes = bytes.first(size);
            check_header(unit, unit.bytes, unit.segment_offset, true);
            bytes = bytes.subspan(size);
        }
        stamp(std::span(units).subspan(first), next, sample);
        if (next.partial) {
            next.partial->unit = units.back();
            units.pop_back();
        }
    }

    // Check one received segment against the stream so far. Commit only on success.
    std::optional<TruehdFeedResult> admit(Segment& segment) {
        auto next = timeline;
        std::deque<Seen> recent(observations.begin() + timeline.recent_begin, observations.end());
        const bool stretch_start = !next.started || segment.discontinuity;
        std::uint64_t skipped = 0;
        const auto fault = [&](std::uint64_t offset, std::string message) {
            return TruehdFeedResult{TruehdFeedStatus::invalid_data, segment.number(), offset, 0, std::move(message)};
        };
        for (std::size_t f = 0; f < segment.parsed.fragments.size(); ++f) {
            const auto& fragment = segment.parsed.fragments[f];
            if (f == 0 && stretch_start) {
                if (next.partial) return fault(fragment.offset, "incomplete TrueHD AU before a discontinuity");
                if (next.started) ++next.stretch;
                next.started = true;
                next.expected = fragment.tfdt;
                next.clock = {};
                recent.clear();
            } else {
                if (fragment.sequence <= next.sequence) {
                    const auto same = std::ranges::find_if(recent, [&](const Seen& seen) {
                        return seen.sequence == fragment.sequence && seen.tfdt == fragment.tfdt &&
                               seen.size == fragment.size && seen.hash == fragment.hash;
                    });
                    if (same == recent.end())
                        return fault(fragment.offset, "mfhd sequence number " + std::to_string(fragment.sequence) +
                                                          " does not follow " + std::to_string(next.sequence));
                    ++skipped;
                    continue;
                }
                if (fragment.tfdt != next.expected)
                    return fault(fragment.offset, std::string(fragment.tfdt < next.expected ? "overlap" : "gap") +
                                                      " in the timeline without a declared discontinuity: tfdt " +
                                                      std::to_string(fragment.tfdt) + ", expected " +
                                                      std::to_string(next.expected));
            }
            next.sequence = fragment.sequence;
            try {
                for (auto sample : std::span(segment.parsed.samples).subspan(fragment.first, fragment.count)) {
                    for (std::uint32_t i = 0; i < sample.repeat; ++i) {
                        frame(segment, next, sample, stretch_start);
                        sample.offset += sample.size;
                    }
                }
            } catch (const Problem& problem) {
                return fault(problem.offset, problem.message);
            }
            recent.push_back({fragment.sequence, fragment.tfdt, fragment.size, fragment.hash});
            if (recent.size() > 64) recent.pop_front();
        }
        if (!segment.units.empty()) {
            observations.assign(recent.begin(), recent.end());
            next.recent_begin = 0;
            for (const auto& prefix : unreturned) scheduled.erase(prefix.key);
            unreturned.clear();
        } else if (skipped != segment.parsed.fragments.size()) {
            const auto added = std::min<std::size_t>(recent.size(), segment.parsed.fragments.size() - skipped);
            const auto saved = observations.size();
            observations.insert(observations.end(), recent.end() - added, recent.end());
            next.recent_begin = observations.size() - recent.size();
            const auto bytes = timeline.partial ? timeline.partial->bytes.size() : 0;
            auto& prefix = unreturned.emplace_back(segment.key, duplicates, segment.serial, bytes, saved,
                                                   std::move(timeline));
            if (prefix.before.partial) prefix.before.partial->bytes = std::vector<std::uint8_t>{};
        }
        timeline = std::move(next);
        duplicates += skipped;
        segment.parsed = {};
        return {};
    }
};

TruehdSegmentFeed::TruehdSegmentFeed() : TruehdSegmentFeed(Limits{}) {}
TruehdSegmentFeed::TruehdSegmentFeed(Limits limits) : state_(std::make_unique<State>()) {
    if (!limits.window) limits.window = 1;
    if (!limits.max_attempts) limits.max_attempts = 1;
    state_->limits = limits;
}
TruehdSegmentFeed::TruehdSegmentFeed(TruehdSegmentFeed&&) noexcept = default;
TruehdSegmentFeed& TruehdSegmentFeed::operator=(TruehdSegmentFeed&&) noexcept = default;
TruehdSegmentFeed::~TruehdSegmentFeed() = default;

TruehdFeedResult TruehdSegmentFeed::initialize(std::span<const std::uint8_t> init, std::uint32_t track_id) {
    auto& s = *state_;
    const auto limits = s.limits;
    const auto next_ticket = s.next_ticket;
    s = State{};
    s.limits = limits;
    s.next_ticket = next_ticket; // Outstanding callbacks may outlive a stream.
    if (init.size() > limits.max_segment_bytes)
        return {TruehdFeedStatus::unsupported, 0, 0, 0, "initialization segment larger than the limit"};
    try {
        s.track = read_init(init, track_id);
    } catch (const Problem& problem) {
        return {problem.status, 0, problem.offset, 0, problem.message};
    }
    s.format = s.track->format;
    return {};
}

const std::optional<TruehdTrackFormat>& TruehdSegmentFeed::format() const noexcept { return state_->format; }

TruehdFeedResult TruehdSegmentFeed::schedule(std::uint64_t segment, bool discontinuity) {
    auto& s = *state_;
    if (!s.format) return {TruehdFeedStatus::invalid_call, segment, 0, 0, "initialize first"};
    if (s.ended) return {TruehdFeedStatus::invalid_call, segment, 0, 0, "the stream has ended"};
    if (!s.enqueue(segment, discontinuity))
        return {TruehdFeedStatus::invalid_call, segment, 0, 0, "segment number already scheduled"};
    return accepted(segment);
}

void TruehdSegmentFeed::end_of_stream() noexcept { state_->ended = true; }

std::optional<TruehdSegmentRequest> TruehdSegmentFeed::next_request() {
    auto& s = *state_;
    if (s.error) return {};
    const auto window = std::min<std::size_t>(s.limits.window, s.queue.size());
    for (std::size_t i = 0; i < window; ++i) {
        auto& segment = s.queue[i];
        if (segment.phase != State::Phase::needed) continue;
        segment.phase = State::Phase::requested;
        segment.ticket = s.next_ticket++;
        return TruehdSegmentRequest{segment.ticket, segment.number(), segment.failures + 1};
    }
    return {};
}

TruehdFeedResult TruehdSegmentFeed::deliver(std::uint64_t ticket, std::span<const std::uint8_t> bytes) {
    auto& s = *state_;
    auto* segment = s.by_ticket(ticket);
    const auto comparison = [](std::uint64_t number, bool same) -> TruehdFeedResult {
        if (same) return {TruehdFeedStatus::duplicate, number, 0, 0, "segment already received"};
        return {TruehdFeedStatus::invalid_data, number, 0, 0, "a second copy of the segment has different bytes"};
    };
    if (!segment) {
        const auto old = std::ranges::find(s.history, ticket, &State::Done::ticket);
        if (old == s.history.end()) return {TruehdFeedStatus::stale, 0, 0, 0, "unknown ticket"};
        return comparison(old->number, old->size == bytes.size() && old->hash == fnv(bytes));
    }
    if (segment->phase != State::Phase::requested)
        return comparison(segment->number(), std::ranges::equal(bytes, segment->bytes));
    if (!segment->bytes.empty())
        return {TruehdFeedStatus::invalid_call, segment->number(), 0, 0, "a chunked delivery is in progress"};
    return s.append(*segment, bytes, true);
}

TruehdFeedResult TruehdSegmentFeed::deliver_chunk(std::uint64_t ticket, std::span<const std::uint8_t> bytes,
                                                  bool final) {
    auto& s = *state_;
    auto* segment = s.by_ticket(ticket);
    if (!segment || segment->phase != State::Phase::requested)
        return {TruehdFeedStatus::stale, segment ? segment->number() : 0, 0, 0, "no fetch for this ticket"};
    return s.append(*segment, bytes, final);
}

TruehdFeedResult TruehdSegmentFeed::fail(std::uint64_t ticket) {
    auto& s = *state_;
    auto* segment = s.by_ticket(ticket);
    if (!segment || segment->phase != State::Phase::requested)
        return {TruehdFeedStatus::stale, segment ? segment->number() : 0, 0, 0, "no fetch for this ticket"};
    return s.attempt_failed(*segment, {TruehdFeedStatus::ok, 0, 0, 0, "fetch failed"});
}

TruehdFeedResult TruehdSegmentFeed::cancel(std::uint64_t ticket) {
    auto& s = *state_;
    auto* segment = s.by_ticket(ticket);
    if (!segment || segment->phase != State::Phase::requested)
        return {TruehdFeedStatus::stale, segment ? segment->number() : 0, 0, 0, "no fetch for this ticket"};
    segment->phase = State::Phase::needed;
    segment->bytes.clear();
    segment->ticket = 0;
    return accepted(segment->number());
}

TruehdFeedResult TruehdSegmentFeed::drop_from(std::uint64_t number) {
    auto& s = *state_;
    const auto prefix = std::ranges::find_if(s.unreturned, [&](const auto& part) { return *part.key == number; });
    if (prefix != s.unreturned.end()) {
        if (prefix->before.partial) {
            auto& bytes = prefix->before.partial->bytes;
            bytes = std::move(s.timeline.partial->bytes);
            bytes.resize(prefix->bytes);
        }
        s.timeline = std::move(prefix->before);
        s.observations.resize(prefix->observations);
        s.duplicates = prefix->duplicates;
        while (!s.history.empty() && s.history.back().serial >= prefix->serial) s.history.pop_back();
        for (auto i = prefix; i != s.unreturned.end(); ++i) s.scheduled.erase(i->key);
        s.unreturned.erase(prefix, s.unreturned.end());
        for (const auto& segment : s.queue) s.scheduled.erase(segment.key);
        s.queue.clear();
        s.error.reset();
        s.error_serial.reset();
    } else {
        // Walk only the suffix being discarded, even on a long schedule.
        const auto it = std::ranges::find(s.queue.rbegin(), s.queue.rend(), number, &State::Segment::number);
        if (it == s.queue.rend()) return {TruehdFeedStatus::invalid_call, number, 0, 0, "segment not scheduled"};
        if (it->phase == State::Phase::current && it->next)
            return {TruehdFeedStatus::invalid_call, number, 0, 0, "the segment is already being returned"};
        if (s.error_serial && *s.error_serial >= it->serial) {
            s.error.reset();
            s.error_serial.reset();
        }
        const auto first = std::prev(it.base());
        for (auto i = first; i != s.queue.end(); ++i) s.scheduled.erase(i->key);
        s.queue.erase(first, s.queue.end());
    }
    s.ended = false;
    return accepted(number);
}

std::optional<TruehdFeedUnit> TruehdSegmentFeed::next_unit() {
    auto& s = *state_;
    while (!s.error && !s.queue.empty()) {
        auto& segment = s.queue.front();
        if (segment.phase == State::Phase::received) {
            if (auto problem = s.admit(segment)) {
                s.error = std::move(problem);
                s.error_serial = segment.serial;
                return {};
            }
            segment.phase = State::Phase::current;
        }
        if (segment.phase != State::Phase::current) return {};
        if (segment.next == segment.units.size()) {
            s.remember(segment);
            if (s.unreturned.empty() || s.unreturned.back().serial != segment.serial)
                s.scheduled.erase(segment.key);
            s.queue.pop_front();
            continue;
        }
        return segment.units[segment.next++];
    }
    if (!s.error && s.ended && s.timeline.partial) {
        const auto& unit = s.timeline.partial->unit;
        s.error = {TruehdFeedStatus::invalid_data, unit.segment, unit.segment_offset, 0,
                   "incomplete TrueHD AU at end of stream"};
    }
    return {};
}

const std::optional<TruehdFeedResult>& TruehdSegmentFeed::error() const noexcept { return state_->error; }

bool TruehdSegmentFeed::finished() const noexcept {
    const auto& s = *state_;
    if (!s.ended || s.error || s.timeline.partial) return false;
    return s.queue.empty() ||
           (s.queue.size() == 1 && s.queue.front().phase == State::Phase::current &&
            s.queue.front().next == s.queue.front().units.size());
}

std::uint64_t TruehdSegmentFeed::duplicate_fragments() const noexcept { return state_->duplicates; }

} // namespace ooa
