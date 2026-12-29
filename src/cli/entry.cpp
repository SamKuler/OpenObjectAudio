// SPDX-License-Identifier: Apache-2.0
#include <iostream>
#include <string_view>

int ooa_truehd_probe_main(int, char**);
int ooa_truehd_decode_main(int, char**);
int ooa_truehd_seek_main(int, char**);
#ifdef OOA_TRUEHD_RENDER_COMMAND
int ooa_truehd_render_main(int, char**);
#endif
#ifdef OOA_STREAM_COMMANDS
int ooa_streams_main(int, char**);
namespace cli { int container_command(int, char**); }
int ooa_hdmi_main(int, char**);
#endif
#ifdef OOA_FILE_COMMANDS
int ooa_files_main(int, char**);
#else
extern "C" int ooa_print_capabilities(int show_path);
#ifdef OOA_EAC3_STREAM_COMMAND
namespace cli { int eac3_stream(int, char**); }
#endif
#endif

namespace {
void usage(std::ostream& out) {
    out << "OpenObjectAudio " OOA_VERSION "\n\n"
           "Usage: ooa COMMAND [options]\n\n"
           "  capabilities       Report the loaded library and available features\n"
           "  probe              Inspect TrueHD headers and object metadata\n"
           "  truehd             Probe, decode or seek on the TrueHD timeline\n"
#ifdef OOA_STREAM_COMMANDS
#ifndef OOA_FILE_COMMANDS
           "  tracks             List audio tracks in MP4, MOV and Matroska\n"
#endif
           "  extract            Copy a coded audio track to an elementary stream\n"
           "  streams            Inspect, decode or extract elementary streams\n"
           "  pack, unpack       Write or read IEC 61937 bursts\n"
           "  hdmi               Inspect carriers and display audio capabilities\n"
#endif
#ifdef OOA_FILE_COMMANDS
           "  tracks, programmes List tracks and presentations in a file\n"
#ifdef OOA_CLI_DTS
           "  markers            List DTS-HD branch points by presentation and sample range\n"
#endif
           "  transports         List ADM transports\n"
           "  inspect, decode    Read metadata or decode audio files\n"
           "  check              Try a render target on each E-AC-3/JOC frame\n"
           "  render             Render a scene to WAVE\n"
#elif defined(OOA_EAC3_STREAM_COMMAND)
           "  decode             Decode AC-3 / E-AC-3 files to float PCM\n"
#ifdef OOA_EAC3_RENDER_COMMAND
           "  render             Render JOC files to WAVE\n"
#endif
#endif
           "\nUse ooa COMMAND --help for details.\n";
}

int truehd(int argc, char** argv) {
    const std::string_view action = argc > 1 ? argv[1] : "";
    if (action == "probe") return ooa_truehd_probe_main(argc - 1, argv + 1);
    if (action == "decode") return ooa_truehd_decode_main(argc - 1, argv + 1);
    if (action == "seek") return ooa_truehd_seek_main(argc - 1, argv + 1);
#ifdef OOA_TRUEHD_RENDER_COMMAND
    if (action == "render") return ooa_truehd_render_main(argc - 1, argv + 1);
#endif
    const bool help = action == "--help" || action == "-h";
    (help ? std::cout : std::cerr) << "Usage: ooa truehd {probe|decode|seek"
#ifdef OOA_TRUEHD_RENDER_COMMAND
        "|render"
#endif
        "} [options]\n";
    return help ? 0 : 2;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage(std::cerr);
        return 2;
    }
    const std::string_view command = argv[1];
    if (command == "--help" || command == "-h" || command == "help") {
        usage(std::cout);
        return 0;
    }
    if (command == "--version") {
        std::cout << "OpenObjectAudio " OOA_VERSION "\n";
        return 0;
    }
    if (command == "truehd") return truehd(argc - 1, argv + 1);
    if (command == "probe") return ooa_truehd_probe_main(argc - 1, argv + 1);
#ifdef OOA_STREAM_COMMANDS
    if (command == "extract") return cli::container_command(argc, argv);
#ifndef OOA_FILE_COMMANDS
    if (command == "tracks") return cli::container_command(argc, argv);
#endif
    if (command == "hdmi") return ooa_hdmi_main(argc - 1, argv + 1);
    if (command == "streams") return ooa_streams_main(argc - 1, argv + 1);
    if (command == "pack" || command == "unpack") {
        if (argc == 3 && std::string_view(argv[2]) == "--help")
            return ooa_streams_main(argc - 1, argv + 1);
        return ooa_streams_main(argc, argv);
    }
#endif
#ifdef OOA_FILE_COMMANDS
    return ooa_files_main(argc, argv);
#else
#ifdef OOA_EAC3_STREAM_COMMAND
    if (command == "decode") return cli::eac3_stream(argc, argv);
#ifdef OOA_EAC3_RENDER_COMMAND
    if (command == "render") return cli::eac3_stream(argc, argv);
#endif
#endif
    if (command == "capabilities") {
        if (argc == 2 || (argc == 3 && std::string_view(argv[2]) == "--library-path"))
            return ooa_print_capabilities(argc == 3);
        if (argc == 3 && std::string_view(argv[2]) == "--help") {
            std::cout << "Usage: ooa capabilities [--library-path]\n";
            return 0;
        }
        std::cerr << "Usage: ooa capabilities [--library-path]\n";
        return 2;
    }
    std::cerr << "Unknown command for this build: " << command << "\n";
    usage(std::cerr);
    return 2;
#endif
}
