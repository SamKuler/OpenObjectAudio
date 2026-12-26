// SPDX-License-Identifier: Apache-2.0
// Call on a dedicated worker with a host-selected render endpoint.
// A separate producer has preloaded the transport queue and continues
// to push complete AUs, retrying OUTPUT_FULL and finishing at EOF.
#include <ooa/wasapi.hpp>

#include <windows.h>
#include <atomic>

using ooa::wasapi::Output;

struct TruehdFormats {
    Output::Probe mat_1_0, mat_2_0, mat_2_1;
};

// In a COM-initialized settings worker, display each driver's answer
// independently. Confirm TrueHD support in the sink EDID before sending
// a TrueHD stream with any of the three driver descriptors.
TruehdFormats query_truehd_versions(const wchar_t* endpoint_id, ooa_transport* queue,
                                     Output::Settings settings) {
    Output output;
    using enum Output::Subformat;
    return {output.probe(endpoint_id, queue, settings, mat_1_0),
            output.probe(endpoint_id, queue, settings, mat_2_0),
            output.probe(endpoint_id, queue, settings, mat_2_1)};
}

Output::Status send_iec61937(const wchar_t* endpoint_id, ooa_transport* queue,
                             Output::Settings settings, const std::atomic_bool& cancel,
                             Output::Subformat format = Output::Subformat::standard) {
    if (cancel.load()) return {};
    const auto hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) return {Output::State::unavailable, hr};
    struct Apartment {
        ~Apartment() { CoUninitialize(); }
    } apartment;

    Output output;
    auto status = output.start_with_subformat(endpoint_id, queue, settings, format);
    while (status.state == Output::State::running) {
        if (cancel.load()) return output.stop();
        status = output.pump();
    }
    // On interruption, stop the producer before resetting the queue.
    // Refill from a new sync point and explicitly call again to reopen.
    return status;
}
