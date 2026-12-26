// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/eac3_access_unit.hpp>
#include <ooa/emdf.hpp>
#include <ooa/scene_frame.hpp>

namespace ooa {

enum class Eac3DualMonoProgramme { first, second };

struct Eac3DecoderOptions {
    double drc_scale = 0;
    bool heavy_compr = false;
    int target_level = 0;
    bool cons_noisegen = true;
    Eac3DualMonoProgramme dual_mono_programme = Eac3DualMonoProgramme::first;
    unsigned independent_substream_id{};
};

enum class Eac3DecodeStatus {
    ok, reset_required, invalid_origin, invalid_access_unit, unsupported_substream,
    configuration_changed, backend_error, unsupported_audio_tool, corrupt_audio,
    unexpected_output, unsupported_channel, corrupt_emdf, unsupported_emdf_version,
    invalid_scene, out_of_memory
};

enum class Eac3SubstreamIssue {
    additional_independent, additional_dependent,
    dual_mono_with_dependent = 3, dual_mono_dependent_without_channel_map,
    presentation_not_found, conflicting_dependent_channels,
    dual_mono_with_multiple_dependents, channel_union_exceeds_limit
};

enum class Eac3DecodeStage {
    input, bitstream_header, configure, observer, send, receive, audio_frame, metadata, scene
};

struct Eac3DecodeDiagnostic {
    Eac3DecodeStatus status{};
    Eac3DecodeStage stage{};
    // Eac3Error for framing, Eac3SubstreamIssue for topology, syntax or
    // decoder detail for audio, EmdfError or FrameError for metadata and scene.
    int detail{};
    std::uint64_t source_byte_offset{}; // Source syncframe or group start.
    std::optional<std::size_t> source_bit_offset; // In normalized syncframe.
};

enum class Eac3RegionKind { skip, auxiliary };

struct Eac3DecodedRegion {
    Eac3RegionKind kind{};
    Eac3StreamType stream_type{};
    unsigned substream_id{};
    int block_index{}; // -1 for auxiliary data.
    std::vector<std::size_t> container_starts; // In the matching NativeBlob.
};

// One source time group. PCM is the base channel presentation. The matching
// SceneFrame blob at each region index owns all field bits, including user data.
struct DecodedBaseFrame {
    std::uint64_t access_unit{};
    std::uint64_t time_group_byte_offset{}; // Independent ID 0 anchors each time group.
    std::uint64_t source_byte_offset{}; // Selected independent syncframe.
    std::uint64_t metadata_owner_byte_offset{}; // Last selected syncframe (TS 103 420 §8.2).
    // Set for independent acmod 0. The chosen original programme occupies the centre plane.
    std::optional<Eac3DualMonoProgramme> selected_dual_mono_programme;
    bool eac3_extension_type_a{}; // Asserted by a selected syncframe in this group.
    std::shared_ptr<const SceneFrame> scene;
    std::vector<Eac3DecodedRegion> regions;
    // Payload and protection spans borrow the immutable scene's NativeBlob.
    // Add its source_bit_offset to range.start_bit for the source coordinate.
    [[nodiscard]] EmdfContainer container(std::size_t region, std::size_t index) const;
};

struct Eac3DecodeResult {
    Eac3DecodeDiagnostic diagnostic;
    // AU transaction commits the complete input and all frames together.
    std::size_t accepted_bytes{};
    std::vector<DecodedBaseFrame> frames;
    explicit operator bool() const noexcept { return diagnostic.status == Eac3DecodeStatus::ok; }
};

// Serial host worker. Each coded source has its own synthesis history.
class Eac3Decoder {
public:
    explicit Eac3Decoder(Eac3DecoderOptions options = {}, std::uint64_t epoch = 0,
                               std::int64_t start_sample = 0);
    ~Eac3Decoder();
    Eac3Decoder(const Eac3Decoder&) = delete;
    Eac3Decoder& operator=(const Eac3Decoder&) = delete;
    void reset(std::uint64_t epoch, std::int64_t start_sample) noexcept;
    // Change the public generation label for future frames, retaining codec history.
    void set_epoch(std::uint64_t epoch) noexcept;
    [[nodiscard]] Eac3DecodeResult decode(std::span<const std::uint8_t> access_unit,
                                          std::uint64_t access_unit_id,
                                          std::uint64_t source_byte_offset);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ooa
