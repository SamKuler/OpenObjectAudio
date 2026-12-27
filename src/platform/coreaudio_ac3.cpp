// SPDX-License-Identifier: Apache-2.0
#include <ooa/coreaudio_ac3.hpp>

#include "hdmi_ac3.hpp"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <optional>
#include <utility>
#include <unistd.h>

namespace ooa::hdmi {
namespace {

static_assert(std::atomic<bool>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free &&
              std::atomic<double>::is_always_lock_free &&
              std::atomic<std::uint64_t>::is_always_lock_free &&
              std::atomic<CoreAudioAc3::State>::is_always_lock_free);
static_assert(kAudioFormat60958AC3 == fourcc("cac3"));

struct Property {
    AudioObjectID object;
    AudioObjectPropertyAddress address;

    Property(AudioObjectID id, AudioObjectPropertySelector selector,
             AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
        : object(id), address{selector, scope, kAudioObjectPropertyElementMain} {}
};

StreamFormat current(const AudioStreamBasicDescription& f) {
    return {f.mFormatID, f.mFormatFlags, f.mSampleRate, f.mSampleRate, f.mSampleRate,
            f.mChannelsPerFrame, f.mBitsPerChannel, f.mBytesPerFrame, f.mFramesPerPacket, f.mBytesPerPacket};
}

} // namespace

struct CoreAudioAc3::Route {
    struct Delivery : CoreAudioDelivery {
        std::atomic_flag service_restarted{};
        std::atomic<bool> running_changed{};

        void cycle(const AudioTimeStamp* now, AudioBufferList* buffers, const AudioTimeStamp* time) noexcept {
            with_callback([&]() noexcept {
                if (buffers->mNumberBuffers != 1 || buffers->mBuffers[0].mNumberChannels != 2)
                    return interrupt();
                if (!(now->mFlags & time->mFlags & kAudioTimeStampSampleTimeValid))
                    return interrupt(CoreAudioAc3::State::discontinuity);
                const auto& b = buffers->mBuffers[0];
                transfer(static_cast<std::uint8_t*>(b.mData), b.mDataByteSize, now->mSampleTime, time->mSampleTime);
            });
        }
    };

    AudioDeviceID device;
    AudioStreamID stream;
    std::shared_ptr<Delivery> output;
    AudioDeviceIOProcID proc{};
    AudioObjectPropertyListenerBlock listener{}, restart_listener{}, running_listener{};
    bool watching_service{}, started{};
    OSStatus error{};
    std::optional<double> device_sample;

    const Property service{kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted};
    const Property inputs{device, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput};
    const Property outputs{device, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput};
    Property watch[12]{
        inputs, outputs, {device, kAudioDevicePropertyDeviceIsAlive},
        {device, kAudioDevicePropertyHogMode}, {device, kAudioDevicePropertyNominalSampleRate},
        {device, kAudioDevicePropertyDeviceHasChanged}, {device, kAudioDevicePropertyIOStoppedAbnormally},
        {device, kAudioDevicePropertyDeviceIsRunning}, {device, kAudioDeviceProcessorOverload},
        {stream, kAudioStreamPropertyIsActive},
        {stream, kAudioStreamPropertyPhysicalFormat}, {stream, kAudioStreamPropertyVirtualFormat}
    };
    std::size_t registered{};

    Route(AudioDeviceID device_id, AudioStreamID stream_id, std::shared_ptr<Delivery> delivery)
        : device(device_id), stream(stream_id), output(std::move(delivery)) {}
    ~Route() {
        if (listener) Block_release(listener);
        if (restart_listener) Block_release(restart_listener);
        if (running_listener) Block_release(running_listener);
    }

    bool ok(OSStatus status) noexcept {
        if (status && !error) error = status;
        return status == noErr;
    }

    template<class T>
    bool get(Property p, T& value) noexcept {
        UInt32 size = sizeof(value);
        return ok(AudioObjectGetPropertyData(p.object, &p.address, 0, nullptr, &size, &value)) &&
               size == sizeof(value);
    }

    bool matches() noexcept {
        UInt32 type{}, alive{}, bytes{}, active{};
        pid_t owner{};
        AudioStreamID selected{};
        Float64 nominal{};
        AudioStreamBasicDescription physical{}, io{};
        // Limit the adapter to one dedicated output. Starting an IOProc on a
        // duplex device could also enable inputs or unrelated output streams.
        return get({device, kAudioDevicePropertyTransportType}, type) &&
               (type == kAudioDeviceTransportTypeHDMI || type == kAudioDeviceTransportTypeDisplayPort) &&
               get({device, kAudioDevicePropertyDeviceIsAlive}, alive) && alive &&
               get({device, kAudioDevicePropertyHogMode}, owner) && owner == getpid() &&
               ok(AudioObjectGetPropertyDataSize(device, &inputs.address, 0, nullptr, &bytes)) && !bytes &&
               ok(AudioObjectGetPropertyDataSize(device, &outputs.address, 0, nullptr, &bytes)) &&
               bytes == sizeof(selected) && get(outputs, selected) && selected == stream &&
               get({device, kAudioDevicePropertyNominalSampleRate}, nominal) &&
               get({stream, kAudioStreamPropertyIsActive}, active) && active &&
               get({stream, kAudioStreamPropertyPhysicalFormat}, physical) &&
               get({stream, kAudioStreamPropertyVirtualFormat}, io) &&
               output->accepts(nominal, current(physical), current(io));
    }

    AudioObjectPropertyListenerBlock listener_for(const Property& p) const noexcept {
        return p.address.mSelector == kAudioDevicePropertyDeviceIsRunning ? running_listener : listener;
    }

    void check_running() noexcept {
        if (output->running_changed.exchange(false) && output->can_sample_clock()) {
            UInt32 running{};
            if (!get({device, kAudioDevicePropertyDeviceIsRunning}, running) || !running)
                output->interrupt();
        }
    }

    void sample_device(bool stopping) noexcept {
        check_running();
        if (!output->can_sample_clock() || !output->status().submitted_frames ||
            (!stopping && !output->waiting_for_drain())) return;

        // AudioDeviceGetCurrentTime requires a running device. A notification
        // during the query can invalidate the clock before it is accepted.
        AudioTimeStamp time{};
        time.mFlags = kAudioTimeStampSampleTimeValid;
        // A callback during the query may have a later wakeup than the
        // sampled instant. Only prior wakeups constrain this reading.
        const auto wakeup = output->wakeup_sample();
        if (!ok(AudioDeviceGetCurrentTime(device, &time))) return output->interrupt();
        check_running();
        if (!(time.mFlags & kAudioTimeStampSampleTimeValid)) return;
        // A simultaneous IOProc may have completed the programme. A
        // rollback still invalidates its clock as evidence for resuming.
        if (!std::isfinite(time.mSampleTime) || time.mSampleTime < wakeup ||
            (device_sample && time.mSampleTime < *device_sample))
            return output->interrupt(State::discontinuity);
        if (!output->can_sample_clock()) return;
        device_sample = time.mSampleTime;
        output->confirm_drain(*device_sample);
    }

    Status poll() noexcept {
        sample_device(false);
        auto result = output->status();
        result.os_status = error;
        return result;
    }

    bool begin() {
        // HAL copies the blocks. Each one retains only this run's delivery
        // state, so a late notification cannot cancel a replacement run.
        const auto delivery = output;
        // This block is registered for exactly one system property. A
        // device's change list may also include unrelated vendor selectors.
        restart_listener = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) {
            delivery->service_restarted.test_and_set();
            delivery->interrupt();
        });
        watching_service = ok(AudioObjectAddPropertyListenerBlock(
            service.object, &service.address, nullptr, restart_listener));
        // Once a route change is known, only unwind the registrations
        // already acquired. Each new one could block recovery on removal.
        const auto interrupted = [&] {
            return delivery->service_restarted.test() || delivery->status().state != State::running;
        };
        if (!watching_service || interrupted()) return false;
        listener = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) { delivery->interrupt(); });
        // Both startup and shutdown can notify from the IO thread. Only the
        // control thread queries the current value, even if callbacks cease.
        running_listener = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) {
            delivery->running_changed.store(true);
        });
        for (const auto& p : watch) {
            if (!ok(AudioObjectAddPropertyListenerBlock(p.object, &p.address, nullptr, listener_for(p)))) return false;
            ++registered;
            if (interrupted()) return false;
        }
        if (!matches() || interrupted()) return false;
        const AudioDeviceIOBlock io = ^(const AudioTimeStamp* now, const AudioBufferList*,
                                         const AudioTimeStamp*, AudioBufferList* buffers,
                                         const AudioTimeStamp* time) noexcept
#if __has_cpp_attribute(clang::nonblocking)
                                         [[clang::nonblocking]]
#endif
        {
            delivery->cycle(now, buffers, time);
        };
        if (!ok(AudioDeviceCreateIOProcIDWithBlock(&proc, device, nullptr, io))) return false;
        if (interrupted()) return false;
        started = ok(AudioDeviceStart(device, proc));
        return started;
    }

    Result close(std::optional<ProgrammeBoundary>& boundary) noexcept {
        // Suppress new IOProcs while the last clock query is in progress.
        // Keep the listeners live to catch route changes during this call.
        const bool first_close = output->close_callbacks();
        if (first_close && started) sample_device(true);
        const auto clock = output->stop(device_sample);
        // Failed negotiation leaves the previous boundary available to
        // retry. Once delivery starts, only the new clock can authorize it.
        if (first_close && clock) boundary = output->boundary();
        // A restart notice may arrive after registrations on the new service.
        // Attempt each removal even when a reset has been reported.
        std::optional<bool> device_gone, stream_gone;
        const auto removed = [&](AudioObjectID id, OSStatus status) {
            if (ok(status)) return true;
            const auto invalid_id = [&](OSStatus code) {
                return code == kAudioHardwareBadObjectError ||
                       (id == device && code == kAudioHardwareBadDeviceError) ||
                       (id == stream && code == kAudioHardwareBadStreamError);
            };
            if (!invalid_id(status)) return false;
            // Only the service listener itself was necessarily in place
            // when this restart occurred.
            if (id == service.object) return output->service_restarted.test();

            // Check each object once per attempt. A readable class can
            // belong to a reused ID, so keep ambiguous removals pending.
            auto& gone = id == device ? device_gone : stream_gone;
            if (!gone.has_value()) {
                const Property type{id, kAudioObjectPropertyClass};
                AudioClassID value{};
                UInt32 size = sizeof(value);
                gone = invalid_id(AudioObjectGetPropertyData(id, &type.address, 0, nullptr, &size, &value));
            }
            return *gone;
        };
        if (started && ok(AudioDeviceStop(device, proc))) started = false;
        if (proc && removed(device, AudioDeviceDestroyIOProcID(device, proc))) {
            proc = nullptr;
            started = false;
        }
        // Retain only registrations that still need a matching removal.
        std::size_t pending{};
        for (std::size_t i = 0; i < registered; ++i) {
            const auto& p = watch[i];
            const auto status = AudioObjectRemovePropertyListenerBlock(p.object, &p.address, nullptr, listener_for(p));
            if (!removed(p.object, status)) watch[pending++] = p;
        }
        registered = pending;
        // Keep the service listener through failed cleanup attempts.
        if (watching_service && !proc && !registered && removed(service.object,
            AudioObjectRemovePropertyListenerBlock(service.object, &service.address, nullptr, restart_listener)))
            watching_service = false;
        auto result = output->status();
        result.os_status = error;
        result.cleanup_pending = proc || registered || watching_service;
        error = noErr;
        return {result, clock};
    }
};

struct CoreAudioAc3::Run {
    std::optional<Route> route;
    std::optional<ProgrammeBoundary> boundary;
};

CoreAudioOutput::Probe CoreAudioOutput::probe(std::uint32_t device_id, std::uint32_t stream_id,
                                             ooa_transport* queue, std::uint32_t format_id,
                                             std::optional<Eac3Programme> programme) const {
    using enum Probe::Result;
    const auto* run = output_.run_.get();
    if (run && run->route) return {busy};
    const auto* boundary = programme && run && run->boundary && run->boundary->belongs_to(queue)
        ? &*run->boundary : nullptr;
    CoreAudioAc3::Route route(device_id, stream_id, std::make_shared<CoreAudioAc3::Route::Delivery>());
    if (!route.output->inspect(queue, format_id, programme ? &*programme : nullptr, boundary, true))
        return {invalid_source};
    if (!route.matches()) return {unavailable, route.error};
    return {route.output->queue_origin_ ? match_resume : match_start};
}

CoreAudioAc3::CoreAudioAc3() = default;
CoreAudioAc3::~CoreAudioAc3() { (void)stop(); }

CoreAudioAc3::Status CoreAudioAc3::start(std::uint32_t device_id, std::uint32_t stream_id,
                                        ooa_transport* queue) {
    return start_route(device_id, stream_id, queue, kAudioFormat60958AC3);
}

CoreAudioAc3::Status CoreAudioAc3::start_route(std::uint32_t device_id, std::uint32_t stream_id,
                                              ooa_transport* queue, std::uint32_t format_id) {
    return begin(device_id, stream_id, queue, format_id).status;
}

CoreAudioAc3::Result CoreAudioAc3::start_with_clock(std::uint32_t device_id, std::uint32_t stream_id,
                                                    ooa_transport* queue) {
    return begin(device_id, stream_id, queue, kAudioFormat60958AC3);
}

CoreAudioAc3::Result CoreAudioAc3::begin(std::uint32_t device_id, std::uint32_t stream_id,
                                        ooa_transport* queue, std::uint32_t format_id) {
    return open(device_id, stream_id, queue, format_id, nullptr, false);
}

CoreAudioAc3::Result CoreAudioAc3::open(std::uint32_t device_id, std::uint32_t stream_id,
                                       ooa_transport* queue, std::uint32_t format_id,
                                       const Eac3Programme* programme, bool resume) {
    if (run_ && run_->route) {
        auto result = status();
        result.state = State::busy;
        return {result, std::nullopt};
    }
    if (!run_) run_ = std::make_unique<Run>();
    auto prepared = std::make_shared<Route::Delivery>();
    const bool primed = (!resume || run_->boundary) &&
        prepared->prime(queue, format_id, programme, resume ? &*run_->boundary : nullptr);
    if (primed && !resume) run_->boundary.reset();
    auto& route = run_->route.emplace(device_id, stream_id, std::move(prepared));
    if (!primed) {
        route.output->interrupt(State::invalid_source);
    } else if (route.begin()) {
        const auto initial = route.poll();
        if (initial.state == State::running) return {initial, std::nullopt};
    } else {
        // The service callback sets its flag before publishing the terminal state.
        route.output->interrupt(route.output->service_restarted.test() ? State::interrupted : State::unavailable);
    }
    return stop_with_clock();
}

CoreAudioAc3::Status CoreAudioAc3::status() const noexcept {
    return run_ && run_->route && !last_.cleanup_pending ? run_->route->poll() : last_;
}

CoreAudioAc3::Status CoreAudioAc3::stop() noexcept {
    return stop_with_clock().status;
}

CoreAudioAc3::Result CoreAudioAc3::stop_with_clock() noexcept {
    if (!run_ || !run_->route) return {last_, std::nullopt};
    const auto result = run_->route->close(run_->boundary);
    last_ = result.status;
    if (!last_.cleanup_pending) run_->route.reset();
    return result;
}

} // namespace ooa::hdmi
