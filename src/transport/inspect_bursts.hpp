// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "iec61937_internal.hpp"
#include "dts_iv.hpp"

#include <ooa/truehd_mat.hpp>

#include <algorithm>
#include <istream>
#include <optional>

namespace ooa::iec {

// A file produced by one transport handle. DTS periods can change length.
enum class Format { ac3, eac3, dts_core, dts_hd, truehd_mat, dts_uhd };

struct Inspection {
    std::string_view error{};
    std::uint64_t periods{}, bytes{}; // Validated prefix, even on failure.
    Format format{};
    std::uint32_t rate_hz{};
    std::uint16_t channels{}, min_frames{}, max_frames{};
    std::uint32_t source_rate_hz{}; // Zero when extension or presentation selection is needed.
    std::uint32_t source_channels{}; // Zero for unknown or varying configurations.
    std::uint64_t access_units{};
    unsigned bursts_per_au{}, delay_factor{};
    bool uhd_fefe{};
    std::uint64_t carrier_frames() const noexcept { return channels ? bytes / (2 * channels) : 0; }

    bool permits_source_rate(std::uint32_t hz) const noexcept {
        if (source_rate_hz) return hz == source_rate_hz;
        if (format == Format::dts_core) return hz == rate_hz || hz == 2 * rate_hz;
        if (format == Format::dts_hd)
            return std::ranges::find(dts_hd_sample_rates, hz) != dts_hd_sample_rates.end() &&
                   (std::uint64_t{min_frames} * hz) % rate_hz == 0;
        return false;
    }

    void accept(std::uint32_t rate, std::uint16_t lanes, std::uint16_t frames, unsigned count = 1) {
        rate_hz = rate;
        channels = lanes;
        min_frames = periods ? std::min(min_frames, frames) : frames;
        max_frames = std::max(max_frames, frames);
        periods += count;
        bytes += count * frames * lanes * 2u;
    }

    void accept(const Iec61937Burst& burst) {
        accept(burst.carrier_rate_hz, burst.carrier_channels, burst.carrier_frames);
    }
};

// Check each MAT period as it arrives, without waiting for another AU to
// make a transmitter flush. Only an unfinished FBA unit crosses a boundary.
class MatInspection {
    TruehdProbe probe;
    std::vector<std::uint8_t> unit;
    unsigned unit_bytes{};
    std::uint16_t last_timing{};
    std::int64_t earliest{}, latest{}, period_base{}, unit_start{};
    bool acquiring{};
    unsigned skipped{}, retry{};

    // Keep the set of possible FIFO ticks while the first major is
    // clamped to the prefix. Every subsequent input_timing delta advances
    // the same set. An ordinary position makes it a single tick.
    bool matches_clock(const TruehdResult& parsed, unsigned samples_per_unit) {
        using namespace detail::mat;
        const auto step = elapsed_bytes(1, 0, samples_per_unit);
        std::int64_t first = unit_start, last = unit_start;
        if (unit_start % period == sizeof(prefix)) {
            const auto base = unit_start - static_cast<int>(sizeof(prefix));
            first = base - (period - second_end) / step * step;
            last = base + static_cast<int>(sizeof(prefix)) / step * step;
        } else if (unit_start % step != 0) {
            return false;
        }
        if (parsed.byte_offset) {
            const auto advance = elapsed_bytes(parsed.unit.input_timing, last_timing, samples_per_unit);
            earliest += advance;
            latest += advance;
        } else if (acquiring) {
            earliest = first;
            latest = last;
        }
        last_timing = parsed.unit.input_timing;
        if (acquiring && !parsed.byte_offset)
            skipped = static_cast<unsigned>(unit_start) - sizeof(prefix);
        earliest = std::max(earliest, first);
        latest = std::min(latest, last);
        return earliest <= latest;
    }

    std::string_view consume(Bytes payload, unsigned first, unsigned end, std::vector<std::uint8_t>& audio,
                             unsigned& completed) {
        using namespace detail::mat;
        for (auto i = first; i < end; i += 2) {
            if (unit.empty()) {
                if (acquiring && !probe.presentations().sample_rate) {
                    // Joining a live carrier may leave a previous unit's
                    // suffix or dependent units before the next restart.
                    if (i != sizeof(prefix) && i % 16) continue;
                    const auto sync = i + 4 == first_end ? middle : i + 4;
                    if (word(payload, sync) != 0xf872 || word(payload, sync + 2) != 0x6fba) continue;
                }
                const unsigned header = word(payload, i);
                if (!header) continue; // Stuffing between AUs.
                // A later major may itself start a new clock. On failure
                // try that AU cold, but always move past a failed first
                // candidate, whose length cannot be trusted.
                retry = acquiring && !completed ? i + 2 : i;
                unit_start = period_base + i;
                unit_bytes = (header & 0xfff) * 2;
                if (!unit_bytes) return "invalid FBA length";
            }
            unit.push_back(payload[i + 1]);
            unit.push_back(payload[i]);
            if (unit.size() != unit_bytes) continue;

            const auto parsed = probe.push(unit);
            if (parsed.status == TruehdStatus::error) return parsed.error;
            const auto& map = probe.presentations();
            if (!matches_clock(parsed, map.samples_per_unit)) {
                // Only a complete major can initialize a new clock.
                // Never search inside a structurally valid AU.
                if (!parsed.unit.major || unit_start < period_base || (acquiring && !completed))
                    retry = i + 2;
                return "MAT input timing mismatch";
            }
            audio.insert(audio.end(), unit.begin(), unit.end());
            unit.clear();
            ++completed;
        }
        return {};
    }

  public:
    unsigned pending_bytes() const noexcept { return static_cast<unsigned>(unit.size()); }
    unsigned acquisition_skip() const noexcept { return skipped; }
    unsigned retry_offset() const noexcept { return retry; }
    explicit MatInspection(bool search = false, unsigned start = 0) : acquiring(search), retry(start) {}

    std::string_view push(Bytes wire, std::vector<std::uint8_t>& audio, Inspection& out) {
        using namespace detail::mat;
        const auto payload = wire.subspan(8);
        const auto matches = [&](unsigned pos, Bytes marker) {
            for (unsigned i = 0; i < marker.size(); ++i)
                if (payload[pos + (i ^ 1u)] != marker[i]) return false;
            return true;
        };
        if (!matches(0, prefix) || !matches(first_end, divider) || !matches(second_end, suffix) ||
            std::ranges::any_of(payload.subspan(second_end + sizeof(suffix)), [](auto b) { return b != 0; }))
            return "invalid MAT markers or padding";
        skipped = 0;
        unsigned begin = retry ? retry : sizeof(prefix);
        for (;;) {
            audio.clear();
            retry = 0;
            unsigned completed{};
            std::string_view error;
            if (begin < first_end) error = consume(payload, begin, first_end, audio, completed);
            if (error.empty())
                error = consume(payload, std::max<unsigned>(begin, middle), second_end, audio, completed);
            if (error.empty() && probe.presentations().sample_rate && (completed || !unit.empty())) {
                out.access_units += completed;
                acquiring = false;
                retry = 0;
                break;
            }
            if (!acquiring || !retry) return error.empty() ? "missing MAT access units" : error;
            // Retry only during acquisition. The next major can be inside
            // a rejected candidate, even on the far side of the divider.
            begin = retry;
            unit.clear();
            probe.reset();
        }
        const auto& map = probe.presentations();
        out.source_rate_hz = map.sample_rate;
        out.accept(carrier_rate(map.sample_rate, map.samples_per_unit), carrier_channels, carrier_frames);
        period_base += period;
        return {};
    }

    std::string_view finish() const {
        return unit.empty() ? std::string_view{} : "truncated FBA access unit";
    }
};

// The length code must fit before requesting the rest of the period.
// E-AC-3 and MAT count bytes. AC-3 and DTS I/II/III count bits.
inline unsigned frame_bytes(unsigned pc, unsigned pd, unsigned period) noexcept {
    const auto type = pc & 31u;
    const bool bits = type != 21 && type != 22;
    if (bits && pd % 8) return 0;
    const auto bytes = bits ? pd / 8 : pd;
    return bytes <= period - detail::iec61937_overhead ? bytes : 0;
}

inline Iec61937Result unpack_frame(Bytes wire, unsigned payload, bool dts, std::vector<std::uint8_t>& au) {
    au.resize(payload);
    for (unsigned i = 0; i < payload; ++i) au[i] = wire[8 + (i ^ 1u)];
    auto packed = dts ? pack_iec61937_dts_core(au) : pack_iec61937_ac3(au);
    if (packed.error.empty()) {
        if (packed.burst.pc != word(wire, 4) || packed.burst.pd != word(wire, 6))
            return {"IEC preamble disagrees with payload"};
        if (!std::ranges::equal(wire, packed.burst.bytes)) return {"IEC payload or padding mismatch"};
    }
    return packed;
}

[[nodiscard]] inline Inspection inspect_bursts(std::istream& input) {
    Inspection out;
    const auto fail = [&](std::string_view error) {
        out.error = error;
        return out;
    };
    std::optional<MatInspection> mat;
    std::optional<DtsIvReader> dts;
    std::uint8_t blocks{};
    std::vector<std::uint8_t> wire, au;
    const auto read_to = [&](std::size_t end) {
        const auto start = wire.size();
        wire.resize(end);
        return bool(input.read(reinterpret_cast<char*>(wire.data() + start),
                               static_cast<std::streamsize>(end - start)));
    };
    for (;;) {
        wire.clear();
        if (!read_to(8)) {
            if (input.bad() || !input.eof()) return fail("IEC read failed");
            if (input.gcount()) return fail("truncated IEC preamble");
            break;
        }
        if (word(wire, 0) != 0xf872 || word(wire, 2) != 0x4e1f) return fail("invalid IEC sync");
        const auto pc = word(wire, 4), pd = word(wire, 6);
        Format format;
        unsigned period;
        DtsIvHeader header;
        switch (pc & 31) {
        case 1: format = Format::ac3; period = 1536 * 4; break;
        case 21: format = Format::eac3; period = 6144 * 4; break;
        case 11: case 12: case 13:
            format = Format::dts_core;
            period = (512 * 4u) << ((pc & 31) - 11);
            break;
        case 17:
            if (const auto error = header.parse(wire); !error.empty()) return fail(error);
            format = header.uhd ? Format::dts_uhd : Format::dts_hd;
            period = header.period_bytes;
            break;
        case 22: format = Format::truehd_mat; period = detail::mat::period; break;
        default: return fail("unsupported IEC data type");
        }
        if ((out.periods || dts) && out.format != format) return fail("IEC format changed");
        out.format = format;
        if (format == Format::truehd_mat) {
            if (pc != 22 || pd != detail::mat::period - detail::iec61937_overhead)
                return fail("invalid MAT preamble");
            if (!read_to(detail::mat::period)) return fail("truncated MAT period");
            if (!mat) mat.emplace();
            const auto error = mat->push(wire, au, out);
            if (!error.empty()) return fail(error);
            continue;
        }

        if (format == Format::dts_uhd || format == Format::dts_hd) {
            if (!read_to(period)) return fail("truncated IEC period");
            if (!dts) dts.emplace(DtsIvReader::Mode::verify_sender);
            const auto result = dts->push(header, wire);
            if (!result.error.empty()) return fail(result.error);
            if (dts->pending()) continue;
            if (header.uhd) {
                out.bursts_per_au = dts->bursts;
                out.delay_factor = dts->delay_factor;
                out.uhd_fefe = dts->fefe;
            }
            out.source_rate_hz = dts->source_rate;
            out.accept(dts->carrier_rate, static_cast<std::uint16_t>(dts->channels),
                       static_cast<std::uint16_t>(dts->frames / dts->bursts), dts->bursts);
            ++out.access_units;
            continue;
        }

        const auto payload = frame_bytes(pc, pd, period);
        if (!payload) return fail("invalid IEC length");
        if (!read_to(period)) return fail("truncated IEC period");
        const auto packed = unpack_frame(wire, payload, format == Format::dts_core, au);
        if (!packed.error.empty()) return fail(packed.error);
        const auto& burst = packed.burst;
        if (!out.periods) {
            out.source_rate_hz = packed.source_rate_hz;
            out.source_channels = packed.source_channels;
        } else {
            if (out.rate_hz != burst.carrier_rate_hz) return fail("carrier rate changed");
            if (blocks && blocks != packed.blocks_per_syncframe) return fail("E-AC-3 block count changed");
            if (packed.source_rate_hz != out.source_rate_hz) out.source_rate_hz = 0;
            if (packed.source_channels != out.source_channels) out.source_channels = 0;
        }
        blocks = packed.blocks_per_syncframe;
        out.accept(burst);
        ++out.access_units;
    }
    if (dts) {
        const auto error = dts->finish();
        if (!error.empty()) return fail(error);
    }
    if (mat) {
        const auto error = mat->finish();
        if (!error.empty()) return fail(error);
    }
    if (!out.periods) return fail("empty IEC input");
    return out;
}

} // namespace ooa::iec
