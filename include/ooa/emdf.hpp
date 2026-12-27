#pragma once

#include <ooa/bit_reader.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ooa {

enum class EmdfError : std::uint8_t {
    none,
    invalid_range,
    truncated_sync,
    invalid_syncword,
    truncated_container,
    truncated_syntax,
    unsupported_version,
    field_overflow,
    invalid_duration,
    invalid_protection_length,
    invalid_padding
};

struct EmdfPayloadConfig {
    std::optional<std::uint16_t> sample_offset; // PCM samples from syncframe start.
    bool reserved_after_sample_offset{};
    std::optional<std::uint64_t> duration; // PCM samples.
    std::optional<std::uint64_t> group_id;
    std::optional<std::uint8_t> codec_data; // Raw eight bits when codecdatae is set.
    bool discard_unknown{};
    std::optional<bool> frame_aligned;
    bool create_duplicate{};
    bool remove_duplicate{};
    std::optional<std::uint8_t> priority;
    std::optional<std::uint8_t> proc_allowed;
    bool operator==(const EmdfPayloadConfig&) const = default;
};

struct EmdfPayload {
    std::uint64_t id{};
    EmdfPayloadConfig config{};
    BitRange data{};
};

enum class EmdfProtectionVerification : std::uint8_t { unverified };

struct EmdfProtection {
    std::uint8_t primary_code{};
    std::uint8_t secondary_code{};
    BitRange primary{};
    BitRange secondary{};
    EmdfProtectionVerification verification{EmdfProtectionVerification::unverified};
};

struct EmdfContainer {
    std::uint16_t body_bytes{}; // Declared length, excluding the syncword and length field.
    std::uint64_t version{};
    std::uint64_t key_id{};
    std::vector<EmdfPayload> payloads;
    EmdfProtection protection{};
    std::uint8_t padding_bits{};
};

struct EmdfParseResult {
    EmdfError error{};
    std::size_t consumed_bits{};
    std::size_t next_bit{};
    std::size_t error_bit{}; // Span-relative parser position on failure.
    EmdfContainer container{};
};

// Reads one version-0 container at the supplied sync boundary. Payload and
// protection views borrow bytes. Their contents must remain valid while used.
// On failure consumed_bits is zero, next_bit is start_bit, and container is empty.
[[nodiscard]] EmdfParseResult parse_emdf(
    std::span<const std::uint8_t> bytes, std::size_t start_bit, std::size_t bit_count);

// TrueHD Evolution v0 carries the body without the EMDF sync/size prefix.
// The surrounding 12-bit byte count excludes the envelope and parity.
[[nodiscard]] EmdfParseResult parse_truehd_evolution(std::span<const std::uint8_t> body);

} // namespace ooa
