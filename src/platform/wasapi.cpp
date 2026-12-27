// SPDX-License-Identifier: Apache-2.0
#include "wasapi_session.hpp"

#include <windows.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

namespace ooa::wasapi {
namespace {
using Microsoft::WRL::ComPtr;

class Client {
    ComPtr<IMMDevice> device_;
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> render_;
    ComPtr<IAudioClock> clock_;
    WAVEFORMATEXTENSIBLE_IEC61937 format_{};
    HANDLE ready_{};

public:
    static constexpr auto not_aligned = AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED;
    static constexpr auto buffer_error = AUDCLNT_E_BUFFER_ERROR;

    static Output::State failure(HRESULT hr) noexcept {
        using enum Output::State;
        if (hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) return timeout;
        switch (hr) {
        case AUDCLNT_E_UNSUPPORTED_FORMAT: return unsupported_format;
        case AUDCLNT_E_DEVICE_INVALIDATED:
        case AUDCLNT_E_RESOURCES_INVALIDATED:
        case AUDCLNT_E_SERVICE_NOT_RUNNING: return interrupted;
        default: return unavailable;
        }
    }

    HRESULT open(const wchar_t* id, const std::array<std::uint8_t, 52>& descriptor) noexcept {
        static_assert(sizeof(format_) == 52);
        std::memcpy(&format_, descriptor.data(), sizeof(format_));
        ComPtr<IMMDeviceEnumerator> devices;
        if (auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(devices.GetAddressOf()))) return hr;
        if (auto hr = devices->GetDevice(id, device_.GetAddressOf())) return hr;
        ComPtr<IMMEndpoint> endpoint;
        if (auto hr = device_.As(&endpoint)) return hr;
        EDataFlow direction{};
        if (auto hr = endpoint->GetDataFlow(&direction)) return hr;
        return direction == eRender ? reactivate() : AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    }

    HRESULT reactivate() noexcept {
        client_.Reset();
        if (auto hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(client_.GetAddressOf()))) return hr;
        return client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &format_.FormatExt.Format, nullptr);
    }

    HRESULT minimum_period(std::int64_t& period) noexcept {
        return client_->GetDevicePeriod(nullptr, &period);
    }

    HRESULT initialize(REFERENCE_TIME period) noexcept {
        return client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                   period, period, &format_.FormatExt.Format, nullptr);
    }

    HRESULT size(std::uint32_t& frames) noexcept { return client_->GetBufferSize(&frames); }

    HRESULT connect(std::uint64_t& frequency) noexcept {
        ready_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ready_) return HRESULT_FROM_WIN32(GetLastError());
        if (auto hr = client_->SetEventHandle(ready_)) return hr;
        if (auto hr = client_->GetService(IID_PPV_ARGS(render_.GetAddressOf()))) return hr;
        if (auto hr = client_->GetService(IID_PPV_ARGS(clock_.GetAddressOf()))) return hr;
        return clock_->GetFrequency(&frequency);
    }

    HRESULT get_buffer(UINT32 frames, std::uint8_t*& data) noexcept {
        return render_->GetBuffer(frames, &data);
    }

    HRESULT release_buffer(UINT32 frames) noexcept { return render_->ReleaseBuffer(frames, 0); }
    // Exclusive event mode requires a full release even on prefill failure.
    // Close this client before Start so the abandoned packet cannot play.
    HRESULT cancel_prefill(UINT32 frames) noexcept {
        return render_->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    HRESULT start() noexcept { return client_->Start(); }

    HRESULT wait(DWORD timeout_ms) noexcept {
        switch (WaitForSingleObject(ready_, timeout_ms)) {
        case WAIT_OBJECT_0: return S_OK;
        case WAIT_TIMEOUT: return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        default: return HRESULT_FROM_WIN32(GetLastError());
        }
    }

    void wait_for_clock() noexcept { Sleep(1); }

    HRESULT position(std::uint64_t& value, std::uint64_t& qpc) noexcept {
        return clock_->GetPosition(&value, &qpc);
    }

    HRESULT close(bool started) noexcept {
        const auto hr = started ? client_->Stop() : S_OK;
        clock_.Reset();
        render_.Reset();
        client_.Reset();
        if (ready_) CloseHandle(ready_);
        ready_ = nullptr;
        device_.Reset();
        return FAILED(hr) ? hr : S_OK; // Stop also succeeds on an already stopped stream.
    }
};
} // namespace

struct Output::Run {
    Client device;
    Session<Client> session{device};
};

Output::Output() : run_(std::make_unique<Run>()) {}
Output::~Output() = default;

Output::Probe Output::probe(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings,
                            Subformat format) {
    return run_->session.probe(endpoint_id, queue, settings, format);
}

Output::Status Output::start(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings) {
    return start_with_subformat(endpoint_id, queue, settings, Subformat::standard);
}

Output::Status Output::start_with_subformat(const wchar_t* endpoint_id, ooa_transport* queue,
                                            Settings settings, Subformat format) {
    return run_->session.start(endpoint_id, queue, settings, format);
}

Output::Status Output::resume_programme(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings) {
    return resume_programme_with_subformat(endpoint_id, queue, settings, Subformat::standard);
}

Output::Status Output::resume_programme_with_subformat(const wchar_t* endpoint_id, ooa_transport* queue,
                                                       Settings settings, Subformat format) {
    return run_->session.resume_programme(endpoint_id, queue, settings, format);
}

bool Output::can_retry_start() const noexcept { return run_->session.can_retry_start(); }

Output::Status Output::retry_start(const wchar_t* endpoint_id, ooa_transport* queue) {
    return run_->session.retry_start(endpoint_id, queue);
}

Output::Probe Output::probe_retry_start(const wchar_t* endpoint_id, ooa_transport* queue) {
    return run_->session.probe_retry_start(endpoint_id, queue);
}

Output::Status Output::retry_start_with_frames(const wchar_t* endpoint_id, ooa_transport* queue,
                                               std::uint32_t requested_frames) {
    return run_->session.retry_start_with_frames(endpoint_id, queue, requested_frames);
}

Output::Status Output::pump(std::uint32_t timeout_ms) noexcept { return run_->session.pump(timeout_ms); }
Output::Status Output::stop() noexcept { return run_->session.stop(); }

} // namespace ooa::wasapi
