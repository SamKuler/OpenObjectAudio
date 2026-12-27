// SPDX-License-Identifier: Apache-2.0
// Writes the inputs of the IAMF catalogue and MP4 C API tests: the two-presentation
// IA sequence raw and as IAMF tracks of a plain and a fragmented MP4 file, a
// track of two sample entries, a scalable channel element, a sequence whose
// presentations use codecs, rates and layers the reader refuses, and
// expanded loudspeaker layouts with one impulse per channel.
#include "fixtures/iamf_mp4.hpp"
#include "fixtures/iamf_scalable.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
using iamf_fixture::Bytes;

void write(const std::filesystem::path& path, const Bytes& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// Three presentations share a stereo/5.1 bed. The front pair has
// different impulses from the encoded stereo pair.
Bytes headphone_layers() {
    using namespace iamf_fixture;
    constexpr unsigned frame = 480;
    auto out = ia_sequence_header();
    append(out, lpcm_codec_config(1, frame));
    append(out, layered_channel_element(10, 1, {0, 1, 2, 3}, {{1, 1, 1}, {2, 3, 1}},
                                        ScalableParameters{50, 48000, frame, 0, 0, 51}));
    for (unsigned mode : {0u, 1u, 2u}) {
        MixElement bed{10, 30};
        bed.headphones_rendering_mode = mode;
        bed.binaural_filter_profile = 1;
        append(out, mix_presentation_obu(100 + mode, 48000, {bed}, 31, {}, {0, 1}));
    }
    append(out, obu(temporal_delimiter, {}));
    append(out, demixing_block(50, 0));
    std::vector<std::int16_t> stereo(2 * frame), fronts(2 * frame), blank(frame);
    stereo[2 * 17] = 8192;
    stereo[2 * 29 + 1] = -4096;
    fronts[2 * 460] = 4096;
    fronts[2 * 473 + 1] = -8192;
    append(out, lpcm_frame(0, stereo));
    append(out, lpcm_frame(1, fronts));
    append(out, lpcm_frame(2, blank));
    append(out, lpcm_frame(3, blank));
    return out;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: ooa_iamf_host_c_api_fixture <directory>\n";
        return 2;
    }
    try {
        namespace mp4 = iamf_mp4_fixture;
        const std::filesystem::path dir(argv[1]);
        std::filesystem::create_directories(dir);
        const auto sequence = mp4::presentations();
        write(dir / "presentations.iamf", sequence.raw());
        write(dir / "mixed.iamf", iamf_fixture::mixed_presentations().bytes);
        // A video track first, the readable IAMF track second, and a third IAMF track
        // whose iacb version 2 the reader refuses. One edit, a roll distance of -1.
        mp4::Options plain;
        plain.video = mp4::Video{};
        plain.iacb_versions = {1, 2};
        plain.edits = {{1840, 0}};
        plain.roll = -1;
        write(dir / "plain.mp4", mp4::write(sequence, plain));
        plain.iacb_versions = {2, 2};
        auto unsupported = mp4::write(sequence, plain);
        write(dir / "unsupported.mp4", unsupported);
        // A fragment without a track fragment header fails after parsing the movie.
        mp4::append(unsupported, mp4::box("moof", mp4::box("traf", {})));
        write(dir / "corrupt.mp4", unsupported);

        mp4::Options fragmented;
        fragmented.fragmented = true;
        fragmented.fragments = 2;
        fragmented.roll = -1;
        fragmented.roll_placement = mp4::RollPlacement::fragment;
        write(dir / "fragmented.mp4", mp4::write(sequence, fragmented));
        // The stereo bed's fragments overlap by one tick. The second track
        // follows its data and has a gap from 1272 to 1536.
        fragmented.base_is_moof = false;
        fragmented.more_iamf = {sequence};
        fragmented.fragment_times = {1, 312, 960, 1536};
        write(dir / "timeline.mp4", mp4::write(mp4::bed_alone(4), fragmented));
        // The sequence, then the same elements with the bed at -6 dB in a second sample entry.
        write(dir / "entries.mp4", mp4::write(sequence, {.then = {mp4::presentations(-6 * 256)}, .roll = -2}));
        // Stereo, 3.1.2, 5.1.2 and 7.1.4 layers of one element.
        write(dir / "scalable.iamf", iamf_scalable::chain({}).bytes);
        write(dir / "headphone-layers.iamf", headphone_layers());
        write(dir / "expanded-top-front.iamf", iamf_fixture::expanded_layout_stream(4, 1, 1));
        write(dir / "expanded-top4.iamf", iamf_fixture::expanded_layout_stream(6, 2, 2));
        write(dir / "expanded10293.iamf", iamf_fixture::expanded_layout_stream(13, 16, 8));
        write(dir / "expanded-lfe-pair.iamf", iamf_fixture::expanded_layout_stream(14, 2, 0));
        write(dir / "expanded7154.iamf", iamf_fixture::expanded_layout_stream(16, 10, 7));
        write(dir / "expanded-bottom4.iamf", iamf_fixture::expanded_layout_stream(17, 2, 2));
        write(dir / "expanded-top6.iamf", iamf_fixture::expanded_layout_stream(12, 3, 3));
        write(dir / "expanded916.iamf", iamf_fixture::expanded_layout_stream(8, 9, 7));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
