// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_serial.hpp"

#include "serial_header.hpp"

#include <algorithm>
#include <deque>
#include <iterator>
#include <limits>
#include <map>

namespace ooa {
namespace {

using namespace adm_detail;
// A predicted PCM position can span 65 bits. Conversion between two
// traces multiplies its delta by two further 64-bit counter intervals.
using Wide = boost::multiprecision::int256_t;

[[noreturn]] void misuse(const char* message) {
    throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::reader, message, {}, {}, {}, {}, {}});
}

std::uint64_t mask(std::uint32_t bits) {
    return bits == 64 ? ~std::uint64_t{} : (std::uint64_t{1} << bits) - 1;
}

// The signed distance from base to value on a counter of the given width.
std::int64_t distance(std::uint64_t value, std::uint64_t base, std::uint32_t bits) {
    const auto m = mask(bits);
    const auto d = (value - base) & m;
    if (bits == 64) return static_cast<std::int64_t>(d);
    const auto half = std::uint64_t{1} << (bits - 1);
    return d >= half ? static_cast<std::int64_t>(d) - static_cast<std::int64_t>(m) - 1 : static_cast<std::int64_t>(d);
}

// A wire timestamp half a cycle away identifies two equally close times.
std::optional<Wide> nearest_tick(std::uint64_t raw, const Wide& reference, std::uint32_t bits) {
    const Wide cycle = Wide{1} << bits;
    Wide wire = reference % cycle;
    if (wire < 0) wire += cycle;
    const auto delta = distance(raw, wire.convert_to<std::uint64_t>(), bits);
    if (delta == -(cycle / 2)) return std::nullopt;
    return reference + delta;
}

bool tick_in_range(const Wide& tick) {
    return tick >= std::numeric_limits<std::int64_t>::min() && tick <= std::numeric_limits<std::int64_t>::max();
}

void check_tolerance(std::uint64_t ticks, std::uint32_t bits) {
    if (ticks > mask(bits) / 2) misuse("S-ADM clock tolerance must be under half a timestamp cycle");
}

// Round to nearest, with ties going later on either side of the anchor.
// Integer division truncates toward zero, so implement floor for negatives.
Wide rescale_delta(const Wide& delta, const Wide& from, const Wide& to) {
    Wide numerator = delta * to + from / 2;
    if (numerator < 0) numerator -= from - 1;
    return numerator / from;
}

struct ClockSpan {
    AdmSerialClockObservation origin;
    std::uint64_t elapsed, steps;
};
using ClockTrace = std::vector<ClockSpan>;

ClockSpan observed_span(AdmSerialClockObservation first, AdmSerialClockObservation last) {
    const auto delta = [](std::int64_t a, std::int64_t b) {
        if (a >= b) misuse("S-ADM observation time and counter must both advance between readings");
        // A positive difference of two int64_t readings can span all 64 bits.
        return static_cast<std::uint64_t>(b) - static_cast<std::uint64_t>(a);
    };
    return {first, delta(first.capture_time, last.capture_time), delta(first.position, last.position)};
}

// For simultaneous pairs the PCM clock itself is the observation clock.
ClockSpan measured_span(AdmSerialClockPoint first, AdmSerialClockPoint last) {
    return observed_span({first.pcm_sample, first.timestamp}, {last.pcm_sample, last.timestamp});
}

ClockTrace clock_trace(std::span<const AdmSerialClockObservation> points) {
    if (points.size() < 2) misuse("each S-ADM clock trace needs at least two observations");
    ClockTrace spans;
    spans.reserve(points.size() - 1);
    for (std::size_t i = 1; i < points.size(); ++i)
        spans.push_back(observed_span(points[i - 1], points[i]));
    return spans;
}

// Each trace maps its own counter to the shared capture clock. An empty
// trace is that clock itself. Extend the outer slopes beyond the readings.
Wide convert_clock(const Wide& position, const ClockTrace& from, const ClockTrace& to) {
    constexpr ClockSpan identity{{0, 0}, 1, 1};
    const auto& source = from.empty() ? identity : *std::prev(std::upper_bound(
        from.begin() + 1, from.end(), position,
        [](const Wide& value, const ClockSpan& span) { return value < span.origin.position; }));
    // Keep capture time over source.steps, even for the interval search.
    const Wide time = Wide{source.origin.capture_time} * source.steps +
                      (position - source.origin.position) * source.elapsed;
    const auto& target = to.empty() ? identity : *std::prev(std::upper_bound(
        to.begin() + 1, to.end(), time,
        [&](const Wide& value, const ClockSpan& span) {
            return value < Wide{span.origin.capture_time} * source.steps;
        }));
    return target.origin.position + rescale_delta(time - Wide{target.origin.capture_time} * source.steps,
                                                  Wide{source.steps} * target.elapsed, target.steps);
}

// Whole samples at rate, if the time is on the sample grid and in range.
std::optional<std::int64_t> samples(const ExactSeconds& seconds, std::uint32_t rate) {
    const auto value = seconds * ExactSeconds(rate);
    if (value.denominator() != 1 || value.numerator() < 0 ||
        value.numerator() > std::numeric_limits<std::int64_t>::max())
        return std::nullopt;
    return value.numerator().convert_to<std::int64_t>();
}

struct Held {
    std::uint64_t timestamp;
    std::int64_t arrival;
    bool first, last;
    std::size_t size; // Oversized fragments count against the gap budget without copying their payload.
    std::string payload;
};

struct Assembly {
    std::uint64_t sequence, count{}, timestamp;
    std::string bytes;
    bool incomplete{}, mixed{}, oversized{}, follows_gap{};
};

} // namespace

struct AdmSerialReceiver::Impl {
    AdmSerialReceiverOptions options;
    ClockTrace media_clock, pcm_clock;
    std::optional<std::uint64_t> frame_clock_tolerance;
    std::optional<Wide> next_frame_offset;
    XmlLimits xml_limits;
    std::uint64_t timeout;
    std::size_t max_bytes;

    // Keep wire numbers in the map. Transport order starts at next,
    // runs to the end of the counter and continues from zero.
    bool primed{};
    std::uint64_t next{};
    std::optional<std::int64_t> arrival, first_arrival;
    std::map<std::uint64_t, Held> held;
    std::size_t held_bytes{};
    // Lost flags for [next - recent.size(), next), for late and duplicate fragments.
    std::deque<bool> recent;
    std::size_t history;

    // Documents.
    std::optional<Assembly> assembly;
    bool gap_marks_next{}; // The next original document may follow a missing chunk.
    std::optional<std::uint64_t> damaged_time; // Fallback when the header is missing.
    struct FrameId {
        std::optional<std::string> flow;
        std::uint64_t counter;
    };
    std::optional<FrameId> damaged_frame;

    // Frames delivered.
    std::optional<std::int64_t> pcm_end;
    struct FrameFormat {
        std::int64_t start;
        std::uint32_t samples, chunk_count;
        AdmSerialTimeReference reference;
        bool operator==(const FrameFormat&) const = default;
    };
    struct Last {
        std::optional<std::string> flow;
        std::uint64_t counter;
        std::optional<std::uint32_t> pending_chunk; // Last static chunk until the frame closes.
        FrameFormat format;
        std::int64_t timestamp;
        Wide offset; // Recording sample minus S-ADM frame start.
    };
    std::optional<Last> last;

    // Frame identity and the PCM end survive a recorder restart. Only
    // observations in this capture can select its timestamp cycle.
    enum class ClockReference { initial, static_chunk, pcm_end };
    ClockReference reference_clock = ClockReference::initial;

    explicit Impl(AdmSerialReceiverOptions o)
        : options(std::move(o)),
          xml_limits{options.limits.max_axml_bytes, options.limits.max_xml_depth, options.limits.max_xml_nodes,
                     options.limits.max_graph_depth, options.limits.max_expanded_paths,
                     options.limits.max_time_digits, options.limits.max_xml_expanded_name_bytes},
          timeout(options.timeout ? options.timeout : std::max<std::uint64_t>(options.sample_rate / 5, 1)),
          max_bytes(options.max_pending_bytes ? options.max_pending_bytes : options.limits.max_axml_bytes),
          history(std::max<std::size_t>(std::size_t{options.max_reorder} * 4, 1024)) {}

    void remember(bool lost, std::uint64_t count) {
        if (count >= history) {
            recent.assign(history, lost);
            return;
        }
        recent.insert(recent.end(), static_cast<std::size_t>(count), lost);
        while (recent.size() > history) recent.pop_front();
    }

    Wide media_ticks(const Wide& pcm) const {
        return convert_clock(pcm, pcm_clock, media_clock);
    }

    std::optional<Wide> unwrap_time(std::uint64_t raw, std::optional<Wide> reference = {}) const {
        if (!reference) {
            // A frame can last more than half a cycle. Predict from its end.
            if (reference_clock == ClockReference::pcm_end) reference = media_ticks(*pcm_end);
            else if (reference_clock == ClockReference::static_chunk) reference = last->timestamp;
            else if (!media_clock.empty()) reference = media_clock.front().origin.position;
            else return static_cast<std::int64_t>(raw);
        }
        return nearest_tick(raw, *reference, options.timestamp_bits);
    }

    void complete(Assembly a, std::vector<AdmSerialDelivery>& out) {
        AdmSerialDelivery d;
        d.sequence = a.sequence;
        d.count = a.count;
        // A bad timestamp cannot identify the remaining chunks. Prefer
        // the flow and counter whenever the header is still readable.
        const auto drop = [&](AdmSerialDropReason reason) {
            if (reason == AdmSerialDropReason::repeated) {
                // A replay's timestamp says nothing about the missing data
                // before it. Carry the gap to the next original document.
                if (a.follows_gap) gap_marks_next = true;
            } else if (d.type == AdmSerialFrameType::divided) {
                damaged_frame = FrameId{d.flow_id, d.counter};
            } else if (!d.counter) {
                // An unreadable header may also be an old replay. Its
                // timestamp alone cannot resolve an earlier sequence gap.
                if (a.mixed || a.follows_gap || (damaged_time && *damaged_time != a.timestamp))
                    gap_marks_next = true;
                if (!a.mixed) {
                    if (const auto tick = unwrap_time(a.timestamp); tick && tick_in_range(*tick))
                        d.timestamp = tick->convert_to<std::int64_t>();
                    damaged_time = a.timestamp;
                }
            }
            d.kind = AdmSerialDeliveryKind::dropped;
            d.drop = reason;
            out.push_back(std::move(d));
        };
        if (a.incomplete) return drop(AdmSerialDropReason::incomplete);
        if (a.oversized) return drop(AdmSerialDropReason::oversized);
        SerialFrameIdentity frame;
        try {
            frame = read_serial_header(a.bytes, xml_limits);
        } catch (const XmlError& error) {
            d.message = error.what();
            return drop(a.mixed ? AdmSerialDropReason::timestamp : AdmSerialDropReason::invalid);
        }
        auto& h = frame.header;
        d.flow_id = h.flow_id;
        d.counter = h.counter;
        d.chunk = h.chunk;
        d.chunk_count = h.chunk_count;
        d.type = h.type;
        const bool same_flow = last && same_serial_flow(last->flow, h.flow_id);
        const bool new_frame = !same_flow || h.counter > last->counter;
        const bool divided = h.type == AdmSerialFrameType::divided;
        const bool next_chunk = same_flow && h.counter == last->counter && divided && last->pending_chunk;
        // Transmission numbers can change on replay. The frame and chunk
        // order takes precedence over clock errors, while valid readings
        // remain available on the repeated delivery for diagnostics.
        const bool repeated = !new_frame && (!next_chunk || *h.chunk <= *last->pending_chunk);
        const auto clock_error = [&](AdmSerialDropReason reason, std::string message = {}) {
            if (repeated) return drop(AdmSerialDropReason::repeated);
            d.message = std::move(message);
            return drop(reason);
        };
        // Never complete a frame with chunks from different captures.
        const bool at_cut = last && reference_clock == ClockReference::initial;
        if (next_chunk && at_cut)
            return clock_error(AdmSerialDropReason::damaged_frame);
        if (a.mixed) return clock_error(AdmSerialDropReason::timestamp);
        const auto start = samples(frame.start, options.sample_rate);
        const auto duration = samples(frame.duration, options.sample_rate);
        // The frame clock advances through missing documents, even across
        // several wire wraps and changes of measured rate. All chunks of
        // one frame keep the wrap chosen for its first accepted chunk.
        const bool anchored = new_frame && next_frame_offset;
        std::optional<Wide> aligned;
        if (start) {
            if (anchored) aligned = *next_frame_offset + *start;
            else if (same_flow && !at_cut) aligned = last->offset + *start;
        }
        std::optional<Wide> prediction;
        if (frame_clock_tolerance && new_frame && aligned) prediction = media_ticks(*aligned);
        const auto timestamp = unwrap_time(a.timestamp, next_chunk ? std::optional<Wide>{last->timestamp} : prediction);
        if (!timestamp)
            return clock_error(AdmSerialDropReason::timestamp, "media timestamp is half a cycle from the reference");
        if (!tick_in_range(*timestamp))
            return clock_error(AdmSerialDropReason::invalid, "unwrapped media timestamp exceeds the media timeline");
        d.timestamp = timestamp->convert_to<std::int64_t>();
        if (!start || !duration || *duration > std::numeric_limits<std::uint32_t>::max())
            return clock_error(AdmSerialDropReason::invalid, "frame start or duration is not on the sample clock");
        d.frame_start = *start;
        d.frame_samples = static_cast<std::uint32_t>(*duration);
        if (prediction && abs(*prediction - d.timestamp) > *frame_clock_tolerance)
            return clock_error(AdmSerialDropReason::timestamp,
                "media timestamp differs from predicted " + prediction->str() + " by more than " +
                std::to_string(*frame_clock_tolerance) + " ticks");
        Wide pcm = d.timestamp;
        if (!media_clock.empty()) {
            pcm = convert_clock(pcm, media_clock, pcm_clock);
            // Only an inferred offset may yield to another sample on the
            // same tick to avoid overlap. Preserve a measured position for
            // the interval check below, even across a change of rate.
            if (aligned && *aligned != pcm && (anchored || !pcm_end || *aligned >= *pcm_end) &&
                (prediction ? *prediction : media_ticks(*aligned)) == d.timestamp)
                pcm = *aligned;
        }
        constexpr auto high = std::numeric_limits<std::int64_t>::max();
        if (pcm < std::numeric_limits<std::int64_t>::min() || pcm + *duration > high ||
            (pcm_end && pcm - *pcm_end > high))
            return clock_error(AdmSerialDropReason::invalid, "frame PCM interval exceeds the media timeline");
        d.pcm_start = pcm.convert_to<std::int64_t>();
        if (repeated) return drop(AdmSerialDropReason::repeated);
        const bool final = !divided || *h.chunk == h.chunk_count;
        const FrameFormat format{d.frame_start, d.frame_samples, h.chunk_count, h.time_reference};

        if (next_chunk) {
            if (last->timestamp != d.timestamp) return drop(AdmSerialDropReason::timestamp);
            // Validate the shared interval before committing the final chunk's PCM end.
            if (format != last->format) {
                d.message = "chunks of one divided frame disagree on start, duration, chunk count or time reference";
                return drop(AdmSerialDropReason::invalid);
            }
        }
        if (divided) {
            // Chunks arrive in increasing order. A complete chunk 1 puts a
            // preceding sequence gap outside this frame. An identified
            // damaged frame stays damaged even when its timestamp changes.
            const bool missing_prefix = *h.chunk > 1 && (at_cut || a.follows_gap || damaged_time == a.timestamp);
            if (missing_prefix ||
                (damaged_frame && damaged_frame->counter == h.counter && same_serial_flow(damaged_frame->flow, h.flow_id)))
                return drop(AdmSerialDropReason::damaged_frame);
        }
        if (pcm_end && d.pcm_start < *pcm_end) return drop(AdmSerialDropReason::overlap);

        damaged_frame.reset();
        damaged_time.reset();
        d.kind = AdmSerialDeliveryKind::document;
        d.document = std::move(a.bytes);
        if (final) {
            d.pcm_count = d.frame_samples;
            if (pcm_end) d.pcm_skip = d.pcm_start - *pcm_end;
            pcm_end = d.pcm_start + d.pcm_count;
            reference_clock = ClockReference::pcm_end;
        } else if (reference_clock != ClockReference::pcm_end) {
            reference_clock = ClockReference::static_chunk;
        }
        const Wide shift = Wide{d.pcm_start} - d.frame_start;
        d.realigned = last && last->offset != shift;
        if (new_frame) next_frame_offset.reset();
        last = Last{std::move(h.flow_id), h.counter, final ? std::nullopt : h.chunk, format, d.timestamp, shift};
        out.push_back(std::move(d));
    }

    // One fragment in transport order.
    void assemble(std::uint64_t sequence, Held f, std::vector<AdmSerialDelivery>& out) {
        held_bytes -= f.size;
        if (f.first && assembly) {
            auto unfinished = std::move(*assembly);
            assembly.reset();
            unfinished.incomplete = true;
            complete(std::move(unfinished), out);
        }
        if (!assembly) assembly = Assembly{sequence, 0, f.timestamp, {}, !f.first};
        auto& a = *assembly;
        ++a.count;
        if (a.timestamp != f.timestamp) a.mixed = true;
        if (!a.oversized) {
            if (f.size > options.limits.max_axml_bytes - a.bytes.size()) {
                a.oversized = true;
                std::string().swap(a.bytes);
            } else {
                a.bytes += f.payload;
            }
        }
        if (gap_marks_next) {
            a.follows_gap = true;
            gap_marks_next = false;
        }
        if (f.last) {
            auto done = std::move(*assembly);
            assembly.reset();
            complete(std::move(done), out);
        }
    }

    void release(std::vector<AdmSerialDelivery>& out) {
        for (auto it = held.find(next); it != held.end(); it = held.find(next)) {
            auto f = std::move(it->second);
            held.erase(it);
            remember(false, 1);
            assemble(next, std::move(f), out);
            next = wire(next + 1);
        }
    }

    std::size_t pending_bytes() const { return held_bytes + (assembly ? assembly->bytes.size() : 0); }

    void drain(std::int64_t now, bool finishing, std::vector<AdmSerialDelivery>& out) {
        const auto expired = [&](std::int64_t since) {
            return static_cast<std::uint64_t>(now) - static_cast<std::uint64_t>(since) >= timeout;
        };
        // The first fragments wait as long as a gap would, so the start of
        // a capture can arrive out of order too.
        if (!primed) {
            if (held.empty() || (held.size() <= options.max_reorder && pending_bytes() <= max_bytes &&
                                 !expired(*first_arrival) && !finishing))
                return;
            primed = true;
        }
        for (release(out); !held.empty(); release(out)) {
            std::optional<AdmSerialLossReason> reason;
            std::int64_t oldest = held.begin()->second.arrival;
            for (const auto& [sequence, f] : held) oldest = std::min(oldest, f.arrival);
            if (held.size() > options.max_reorder)
                reason = AdmSerialLossReason::reorder_limit;
            else if (pending_bytes() > max_bytes)
                reason = AdmSerialLossReason::byte_limit;
            else if (expired(oldest))
                reason = AdmSerialLossReason::timeout;
            else if (finishing)
                reason = AdmSerialLossReason::finish;
            if (!reason) return;
            const auto after = held.lower_bound(next);
            const auto first = (after == held.end() ? held.begin() : after)->first;
            AdmSerialDelivery d;
            d.kind = AdmSerialDeliveryKind::lost;
            d.sequence = next;
            d.count = wire(first - next);
            d.loss = reason;
            remember(true, d.count);
            out.push_back(std::move(d));
            next = first;
            if (assembly) assembly->incomplete = true;
            gap_marks_next = true;
        }
    }

    std::uint64_t wire(std::uint64_t sequence) const { return sequence & mask(options.sequence_bits); }

    void clock(std::int64_t now) {
        if (arrival && now < *arrival) misuse("S-ADM fragment arrival times must not decrease");
        arrival = now;
    }
};

AdmSerialReceiver::AdmSerialReceiver(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AdmSerialReceiver::~AdmSerialReceiver() noexcept = default;

std::unique_ptr<AdmSerialReceiver> AdmSerialReceiver::create(AdmSerialReceiverOptions options) {
    if (options.sample_rate == 0) misuse("S-ADM receiver requires a sample rate");
    if (options.sequence_bits < 8 || options.sequence_bits > 64 || options.timestamp_bits < 16 ||
        options.timestamp_bits > 64)
        misuse("S-ADM receiver counters must be 8 to 64 and 16 to 64 bits");
    if (options.max_reorder == 0 ||
        (options.sequence_bits < 64 && options.max_reorder >= std::uint64_t{1} << (options.sequence_bits - 1)))
        misuse("S-ADM reorder window must be positive and under half the sequence range");
    if (options.limits.max_axml_bytes == 0 || options.limits.max_xml_expanded_name_bytes == 0 ||
        options.limits.max_xml_nodes == 0 || options.limits.max_xml_depth == 0 || options.limits.max_time_digits == 0)
        misuse("ADM reader limits must be positive");
    return std::unique_ptr<AdmSerialReceiver>(new AdmSerialReceiver(std::make_unique<Impl>(std::move(options))));
}

std::unique_ptr<AdmSerialReceiver> AdmSerialReceiver::create_with_clock(
    AdmSerialReceiverOptions options, AdmSerialMediaClock clock) {
    if (!clock.ticks_per_second) misuse("S-ADM media clock requires a positive tick rate");
    auto receiver = create(std::move(options));
    receiver->impl_->media_clock.push_back({{clock.pcm_sample, clock.timestamp},
                                             receiver->impl_->options.sample_rate, clock.ticks_per_second});
    return receiver;
}

std::unique_ptr<AdmSerialReceiver> AdmSerialReceiver::create_with_clock_span(
    AdmSerialReceiverOptions options, AdmSerialClockPoint first, AdmSerialClockPoint last) {
    const AdmSerialClockPoint points[]{first, last};
    return create_with_clock_points(std::move(options), points);
}

std::unique_ptr<AdmSerialReceiver> AdmSerialReceiver::create_with_clock_points(
    AdmSerialReceiverOptions options, std::span<const AdmSerialClockPoint> points) {
    if (points.size() < 2) misuse("S-ADM media clock needs at least two readings");
    auto receiver = create(std::move(options));
    auto& spans = receiver->impl_->media_clock;
    spans.reserve(points.size() - 1);
    for (std::size_t i = 1; i < points.size(); ++i)
        spans.push_back(measured_span(points[i - 1], points[i]));
    return receiver;
}

std::unique_ptr<AdmSerialReceiver> AdmSerialReceiver::create_with_clock_traces(
    AdmSerialReceiverOptions options, std::span<const AdmSerialClockObservation> media,
    std::span<const AdmSerialClockObservation> pcm) {
    auto receiver = create(std::move(options));
    receiver->impl_->media_clock = clock_trace(media);
    receiver->impl_->pcm_clock = clock_trace(pcm);
    return receiver;
}

std::unique_ptr<AdmSerialReceiver> AdmSerialReceiver::create_with_clock_readings(
    AdmSerialReceiverOptions options, AdmSerialMediaClock first,
    std::span<const AdmSerialClockReading> readings, std::uint64_t max_tick_error) {
    if (!first.ticks_per_second) misuse("S-ADM media clock requires a positive tick rate");
    if (readings.empty()) misuse("S-ADM media clock needs at least two readings");
    auto receiver = create(std::move(options));
    auto& s = *receiver->impl_;
    check_tolerance(max_tick_error, s.options.timestamp_bits);
    s.media_clock.reserve(readings.size());
    AdmSerialClockPoint previous{first.timestamp, first.pcm_sample};
    for (const auto& reading : readings) {
        // Use the nominal rate only to select a cycle. Start each prediction
        // at the last measurement so drift does not accumulate across spans.
        const Wide predicted = previous.timestamp + rescale_delta(
            Wide{reading.pcm_sample} - previous.pcm_sample, s.options.sample_rate, first.ticks_per_second);
        const auto tick = nearest_tick(reading.timestamp, predicted, s.options.timestamp_bits);
        if (!tick || abs(*tick - predicted) > max_tick_error)
            misuse("S-ADM wire reading has no timestamp within the calibration tolerance");
        if (!tick_in_range(*tick)) misuse("unwrapped S-ADM clock reading exceeds the media timeline");
        const AdmSerialClockPoint current{tick->convert_to<std::int64_t>(), reading.pcm_sample};
        s.media_clock.push_back(measured_span(previous, current));
        previous = current;
    }
    return receiver;
}

void AdmSerialReceiver::set_frame_clock_tolerance(std::optional<std::uint64_t> max_tick_error) {
    if (max_tick_error) check_tolerance(*max_tick_error, impl_->options.timestamp_bits);
    impl_->frame_clock_tolerance = max_tick_error;
    if (!max_tick_error) impl_->next_frame_offset.reset();
}

void AdmSerialReceiver::set_frame_clock_anchor(std::int64_t frame_sample, std::int64_t pcm_sample,
                                               std::uint64_t max_tick_error) {
    set_frame_clock_tolerance(max_tick_error);
    impl_->next_frame_offset = Wide{pcm_sample} - frame_sample;
}

void AdmSerialReceiver::resume_recording(const AdmSerialReceiver& previous) {
    auto& s = *impl_;
    const auto& prior = *previous.impl_;
    if (s.first_arrival || s.last)
        misuse("resume an S-ADM recording on a fresh receiver");
    if (!prior.held.empty() || prior.assembly)
        misuse("finish pending S-ADM fragments before resuming a recording");
    if (s.options.sample_rate != prior.options.sample_rate)
        misuse("S-ADM recording segments must share a PCM sample rate");
    s.last = prior.last;
    s.pcm_end = prior.pcm_end;
}

std::vector<AdmSerialDelivery> AdmSerialReceiver::receive(const AdmSerialFragment& fragment) {
    auto& s = *impl_;
    // Expire existing gaps before a late fragment can fill one.
    auto out = advance(fragment.arrival);
    const auto raw = s.wire(fragment.sequence);
    if (!s.first_arrival) {
        s.next = raw;
        s.first_arrival = fragment.arrival;
    }
    const auto repeat = [&](AdmSerialDeliveryKind kind) {
        AdmSerialDelivery d;
        d.kind = kind;
        d.sequence = raw;
        d.count = 1;
        out.push_back(std::move(d));
    };
    if (s.held.contains(raw)) {
        repeat(AdmSerialDeliveryKind::duplicate);
        return out;
    }
    if (distance(raw, s.next, s.options.sequence_bits) < 0) {
        const auto behind = s.wire(s.next - raw);
        if (s.primed || behind > s.options.max_reorder) {
            repeat(behind <= s.recent.size() && !s.recent[s.recent.size() - behind]
                       ? AdmSerialDeliveryKind::duplicate : AdmSerialDeliveryKind::late);
            return out;
        }
        s.next = raw;
    }
    const auto size = fragment.payload.size();
    Held f{fragment.timestamp & mask(s.options.timestamp_bits), fragment.arrival, fragment.first, fragment.last,
           size, size > s.options.limits.max_axml_bytes ? std::string{} : std::string(fragment.payload)};
    s.held.emplace(raw, std::move(f));
    s.held_bytes += size;
    s.drain(fragment.arrival, false, out);
    return out;
}

std::vector<AdmSerialDelivery> AdmSerialReceiver::advance(std::int64_t arrival) {
    auto& s = *impl_;
    s.clock(arrival);
    std::vector<AdmSerialDelivery> out;
    s.drain(arrival, false, out);
    return out;
}

std::vector<AdmSerialDelivery> AdmSerialReceiver::finish() {
    auto& s = *impl_;
    std::vector<AdmSerialDelivery> out;
    s.drain(s.arrival.value_or(0), true, out);
    if (s.assembly) {
        auto unfinished = std::move(*s.assembly);
        s.assembly.reset();
        unfinished.incomplete = true;
        s.complete(std::move(unfinished), out);
    }
    return out;
}

} // namespace ooa
