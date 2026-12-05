// SPDX-License-Identifier: Apache-2.0
// Writes the inputs of the IAMF catalogue and MP4 C API tests: the two-presentation
// IA sequence raw and as IAMF tracks of a plain and a fragmented MP4 file, and a
// sequence whose presentations use codecs, rates and layers the reader refuses.
#include "fixtures/iamf_mp4.hpp"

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
        mp4::Options fragmented;
        fragmented.fragmented = true;
        fragmented.fragments = 2;
        fragmented.roll = -1;
        fragmented.roll_placement = mp4::RollPlacement::fragment;
        write(dir / "fragmented.mp4", mp4::write(sequence, fragmented));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
