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
    std::uint64_t clock{}, period_base{}, unit_start{};

    std::string_view consume(Bytes payload, unsigned first, unsigned end, std::vector<std::uint8_t>& audio,
                             Inspection& out) {
        using namespace detail::mat;
        for (auto i = first; i < end; i += 2) {
            if (unit.empty()) {
                const unsigned header = word(payload, i);
                if (!header) continue; // Stuffing between AUs.
                unit_bytes = (header & 0xfff) * 2;
                if (!unit_bytes) return "invalid FBA length";
                unit_start = period_base + i;
            }
            unit.push_back(payload[i + 1]);
            unit.push_back(payload[i]);
            if (unit.size() != unit_bytes) continue;

            const auto parsed = probe.push(unit);
            if (parsed.status == TruehdStatus::error) return parsed.error;
            const auto& map = probe.presentations();
            if (parsed.byte_offset)
                clock += elapsed_bytes(parsed.unit.input_timing, last_timing, map.samples_per_unit);
            last_timing = parsed.unit.input_timing;
            // The FIFO clock skips neither the markers nor the IEC gap.
            // A start inside a trailer or prefix moves to the next free
            // byte. No tick lies inside the 12-byte middle delimiter.
            const auto phase = clock % period;
            const auto expected = phase >= second_end ? clock - phase + period + sizeof(prefix)
                                : phase < sizeof(prefix) ? clock - phase + sizeof(prefix) : clock;
            if (unit_start != expected) return "MAT input timing mismatch";
            audio.insert(audio.end(), unit.begin(), unit.end());
            unit.clear();
            ++out.access_units;
        }
        return {};
    }

  public:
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
        audio.clear();
        if (const auto error = consume(payload, sizeof(prefix), first_end, audio, out); !error.empty()) return error;
        if (const auto error = consume(payload, middle, second_end, audio, out); !error.empty()) return error;
        const auto& map = probe.presentations();
        if (!map.sample_rate || (audio.empty() && unit.empty())) return "missing MAT access units";
        out.source_rate_hz = map.sample_rate;
        out.accept(carrier_rate(map.sample_rate, map.samples_per_unit), carrier_channels, carrier_frames);
        period_base += period;
        return {};
    }

    std::string_view finish() const {
        return unit.empty() ? std::string_view{} : "truncated FBA access unit";
    }
};

struct Pause {
    std::uint64_t bytes{};
    unsigned first_gap_length{};
    bool stop{};
};

// With a requested format, pass each complete audio period to the file
// receiver. The sender inspector accepts one uninterrupted stream only.
[[nodiscard]] inline Inspection read_bursts(std::istream& input, std::optional<Format> requested,
                                             const auto& receive) {
    Pause pause;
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
    const auto deliver = [&] {
        if (requested) receive(out, pause, Bytes(au));
        pause = {};
    };
    const unsigned stride = requested == Format::truehd_mat ? 16 : 4;
    for (;;) {
        wire.clear();
        if (!read_to(8)) {
            if (input.bad() || !input.eof()) return fail("IEC read failed");
            if (input.gcount()) return fail("truncated IEC preamble");
            break;
        }
        if (word(wire, 0) != 0xf872 || word(wire, 2) != 0x4e1f) return fail("invalid IEC sync");
        const auto pc = word(wire, 4), pd = word(wire, 6);
        if (requested && (pc == 3 || pc == 0x103)) {
            if (pd != 32 || !read_to(12) || word(wire, 10)) return fail("invalid IEC pause");
            // IEC 61937-3 Table 2 and -9 Table 3 recommend intervals of
            // three or four stereo pairs. Allow a shorter final remainder.
            const unsigned interval = *requested == Format::ac3 ? 12 : 16;
            while (input.peek() == 0) {
                if (wire.size() + 4 >= 2 * interval || !read_to(wire.size() + 4) ||
                    word(wire, wire.size() - 4) || word(wire, wire.size() - 2))
                    return fail("invalid IEC pause spacing");
            }
            if (pc == 0x103 && mat) {
                if (const auto error = mat->finish(); !error.empty()) return fail(error);
                mat.reset();
            }
            if (!pause.bytes) pause.first_gap_length = word(wire, 8);
            pause.stop |= pc == 0x103;
            pause.bytes += wire.size();
            out.bytes += wire.size();
            continue;
        }
        if (pause.bytes % stride) return fail("misaligned IEC pause");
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
        if (requested && format != *requested) return fail("unexpected IEC data type");
        if ((out.periods || dts) && out.format != format) return fail("IEC format changed");
        out.format = format;
        if (format == Format::truehd_mat) {
            if (pc != 22 || pd != detail::mat::period - detail::iec61937_overhead)
                return fail("invalid MAT preamble");
            if (!read_to(detail::mat::period)) return fail("truncated MAT period");
            if (!mat) mat.emplace();
            const auto error = mat->push(wire, au, out);
            if (!error.empty()) return fail(error);
            deliver();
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

        // Pd is a 16-bit count. Only whole-byte payloads are emitted by OOA.
        const bool bits = format == Format::ac3 || format == Format::dts_core;
        if (!pd || (bits && pd % 8)) return fail("invalid IEC length");
        const auto payload = bits ? pd / 8 : pd;
        // Never let a malformed length consume the following period.
        if (payload > period - detail::iec61937_overhead) return fail("invalid IEC length");
        if (!read_to(period)) return fail("truncated IEC period");
        au.resize(payload);
        for (unsigned i = 0; i < payload; ++i) au[i] = wire[8 + (i ^ 1u)];
        const auto packed = format == Format::dts_core ? pack_iec61937_dts_core(au) : pack_iec61937_ac3(au);
        if (!packed.error.empty()) return fail(packed.error);
        const auto& burst = packed.burst;
        if (pc != burst.pc || pd != burst.pd) return fail("IEC preamble disagrees with payload");
        if (wire != burst.bytes) return fail("IEC payload or padding mismatch");
        if (!out.periods || pause.stop) {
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
        deliver();
    }
    if (pause.bytes % stride) return fail("misaligned IEC pause");
    if (dts) {
        const auto error = dts->finish();
        if (!error.empty()) return fail(error);
    }
    if (mat) {
        const auto error = mat->finish();
        if (!error.empty()) return fail(error);
    }
    if (!out.periods) return fail("empty IEC input");
    if (pause.bytes) receive(out, pause, std::nullopt);
    return out;
}

[[nodiscard]] inline Inspection inspect_bursts(std::istream& input) {
    return read_bursts(input, std::nullopt, [](const Inspection&, const Pause&, std::optional<Bytes>) {});
}

} // namespace ooa::iec
