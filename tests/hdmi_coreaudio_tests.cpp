// SPDX-License-Identifier: Apache-2.0
// This executable links against the transport ABI only. The declarations
// come from Apple's SDK, and every HAL entry used by the adapter is defined
// below. Any new HAL dependency requires a matching test double to link.
#include <ooa/coreaudio.hpp>
#include "../src/platform/hdmi_ac3.hpp"
#include "fixtures/ffmpeg/dependent_frame.hpp"
#include "fixtures/hdmi_mat.hpp"
#include "../examples/coreaudio_ac3.cpp"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>

namespace {
using ooa::hdmi::CoreAudioAc3;
using ooa::hdmi::CoreAudioOutput;
using State = CoreAudioAc3::State;
using Match = CoreAudioOutput::Probe::Result;
using Bytes = std::vector<std::uint8_t>;

void check(bool ok, const char* expr, int line) {
    if (ok) return;
    std::cerr << line << ": " << expr << '\n';
    std::abort();
}
#define CHECK(expr) check((expr), #expr, __LINE__)

constexpr AudioDeviceID device = 111;
constexpr AudioStreamID stream = 333;
struct Registration {
    AudioObjectID id;
    AudioObjectPropertyAddress address;
    AudioObjectPropertyListenerBlock listener;
};
struct {
    AudioDeviceIOBlock cycle{};
    std::vector<Registration> listeners;
    AudioObjectPropertyListenerBlock changed{}, restart{}, deferred{};
    bool restart_during_create{}, delay_notification{}, halt_during_start{};
    bool change_during_add{}, change_during_read{};
    bool device_gone{}, stream_gone{};
    AudioObjectPropertySelector restart_during_add{}, fail_remove{};
    UInt32 inputs{}, outputs{1}, type{kAudioDeviceTransportTypeHDMI};
    AudioStreamID selected{stream};
    pid_t owner{getpid()};
    Float64 nominal{48000.0};
    AudioStreamBasicDescription physical{48000.0, kAudioFormat60958AC3, 0x4c, 6144, 1536, 4, 2, 16, 0};
    AudioStreamBasicDescription io{physical};
    unsigned stops{}, starts{}, destroys{}, registrations{}, fail_listener{}, stale_removals{};
    UInt32 running{}, running_reads{};
    OSStatus running_error{}, format_error{};
    AudioTimeStamp current{};
    unsigned clock_reads{};
    OSStatus clock_error{};
    std::function<void()> on_clock;
    OSStatus start_error{}, stop_error{}, destroy_error{}, remove_error{};
} hal;

void running_changed(UInt32 value) {
    hal.running = value;
    for (const auto& entry : hal.listeners) {
        if (entry.id == device && entry.address.mSelector == kAudioDevicePropertyDeviceIsRunning)
            entry.listener(1, &entry.address);
    }
}

void notify_restart(AudioObjectPropertyListenerBlock callback) {
    const AudioObjectPropertyAddress properties[]{
        {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioHardwarePropertyServiceRestarted, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}
    };
    callback(2, properties);
}

void reset_service(bool reuse_ids = false) {
    auto callback = Block_copy(hal.restart);
    if (hal.cycle) Block_release(hal.cycle);
    for (const auto& entry : hal.listeners) Block_release(entry.listener);
    hal.cycle = nullptr;
    hal.changed = hal.restart = nullptr;
    hal.listeners.clear();
    hal.device_gone = hal.stream_gone = !reuse_ids;
    if (hal.delay_notification) {
        hal.deferred = callback;
        return;
    }
    notify_restart(callback);
    Block_release(callback);
}

void deliver_restart() {
    CHECK(hal.deferred);
    notify_restart(hal.deferred);
    Block_release(hal.deferred);
    hal.deferred = nullptr;
}

// A stream can be replaced on a live device. Unplugging also removes the
// device and its IOProc. Both events leave the HAL service running.
void remove_output(bool unplug) {
    const auto selector = unplug ? kAudioDevicePropertyDeviceIsAlive : kAudioDevicePropertyStreams;
    for (const auto& entry : hal.listeners) {
        if (entry.address.mSelector == selector &&
            (unplug || entry.address.mScope == kAudioObjectPropertyScopeOutput))
            entry.listener(1, &entry.address);
    }
    hal.stream_gone = true;
    hal.changed = nullptr;
    if (unplug) {
        hal.device_gone = true;
        Block_release(hal.cycle);
        hal.cycle = nullptr;
    }
    std::erase_if(hal.listeners, [&](const auto& entry) {
        if (entry.id != stream && !(unplug && entry.id == device)) return false;
        Block_release(entry.listener);
        return true;
    });
}
} // namespace

OSStatus AudioObjectGetPropertyDataSize(AudioObjectID id, const AudioObjectPropertyAddress* p,
                                        UInt32, const void*, UInt32* size) {
    CHECK(id == device && p->mSelector == kAudioDevicePropertyStreams);
    *size = (p->mScope == kAudioObjectPropertyScopeOutput ? hal.outputs : hal.inputs) * sizeof(AudioStreamID);
    return noErr;
}

OSStatus AudioObjectGetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress* p,
                                    UInt32, const void*, UInt32* size, void* data) {
    CHECK(id == device || id == stream);
    const auto put = [&](auto value) {
        CHECK(*size == sizeof(value));
        std::memcpy(data, &value, *size);
        return noErr;
    };
    switch (p->mSelector) {
    case kAudioObjectPropertyClass:
        if (id == device && hal.device_gone) return kAudioHardwareBadObjectError;
        if (id == stream && hal.stream_gone) return kAudioHardwareBadStreamError;
        if (id == device) return put(AudioClassID{kAudioDeviceClassID});
        return put(AudioClassID{kAudioStreamClassID});
    case kAudioDevicePropertyTransportType: return put(hal.type);
    case kAudioDevicePropertyHogMode: return put(hal.owner);
    case kAudioDevicePropertyStreams: return put(hal.selected);
    case kAudioDevicePropertyNominalSampleRate: return put(hal.nominal);
    case kAudioDevicePropertyDeviceIsRunning:
        ++hal.running_reads;
        if (hal.running_error) return hal.running_error;
        return put(hal.running);
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioStreamPropertyIsActive: return put(UInt32{1});
    case kAudioStreamPropertyPhysicalFormat:
        if (hal.format_error) return hal.format_error;
        return put(hal.physical);
    case kAudioStreamPropertyVirtualFormat:
        if (hal.change_during_read) hal.changed(1, p);
        return put(hal.io);
    default: std::abort();
    }
}

OSStatus AudioObjectAddPropertyListenerBlock(AudioObjectID id, const AudioObjectPropertyAddress* p,
                                             dispatch_queue_t, AudioObjectPropertyListenerBlock listener) {
    ++hal.registrations;
    if (hal.listeners.size() + 1 == hal.fail_listener) return -99;
    if (p->mSelector == hal.restart_during_add) reset_service(true);
    hal.listeners.push_back({id, *p, Block_copy(listener)});
    if (p->mSelector == kAudioHardwarePropertyServiceRestarted) {
        CHECK(id == kAudioObjectSystemObject && !hal.restart);
        hal.restart = hal.listeners.back().listener;
    }
    if (p->mSelector == kAudioStreamPropertyVirtualFormat) hal.changed = hal.listeners.back().listener;
    if (hal.change_during_add && p->mSelector == kAudioDevicePropertyHogMode) listener(1, p);
    return noErr;
}

OSStatus AudioObjectRemovePropertyListenerBlock(AudioObjectID id, const AudioObjectPropertyAddress* p,
                                                dispatch_queue_t, AudioObjectPropertyListenerBlock listener) {
    auto found = std::find_if(hal.listeners.begin(), hal.listeners.end(), [&](const Registration& r) {
        return r.id == id && r.listener == listener && r.address.mSelector == p->mSelector &&
               r.address.mScope == p->mScope && r.address.mElement == p->mElement;
    });
    if (found == hal.listeners.end()) {
        ++hal.stale_removals;
        if (id == device) return kAudioHardwareBadDeviceError;
        if (id == stream) return kAudioHardwareBadStreamError;
        return kAudioHardwareBadObjectError;
    }
    if (p->mSelector == hal.fail_remove) return hal.remove_error;
    if (p->mSelector == kAudioHardwarePropertyServiceRestarted) {
        CHECK(hal.restart == listener);
        hal.restart = nullptr;
    }
    if (p->mSelector == kAudioStreamPropertyVirtualFormat) {
        CHECK(hal.changed == listener);
        hal.changed = nullptr;
    }
    Block_release(found->listener);
    hal.listeners.erase(found);
    return noErr;
}

OSStatus AudioDeviceCreateIOProcIDWithBlock(AudioDeviceIOProcID* proc, AudioObjectID id, dispatch_queue_t,
                                            AudioDeviceIOBlock callback) {
    CHECK(id == device && !hal.cycle);
    if (hal.restart_during_create) reset_service(true);
    hal.cycle = Block_copy(callback);
    *proc = reinterpret_cast<AudioDeviceIOProcID>(1); // Opaque token for block registration.
    return noErr;
}

OSStatus AudioDeviceStart(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == device && proc);
    ++hal.starts;
    if (!hal.start_error) running_changed(1);
    if (hal.halt_during_start) {
        for (double t : {100., 612.}) {
            Bytes bytes(512 * 4);
            AudioBufferList input{}, buffers{1, {{2, 512 * 4, bytes.data()}}};
            AudioTimeStamp wake{}, output{};
            output.mFlags = wake.mFlags = kAudioTimeStampSampleTimeValid;
            wake.mSampleTime = t - 128;
            output.mSampleTime = t;
            hal.cycle(&wake, &input, &wake, &buffers, &output);
        }
        running_changed(0);
    }
    return hal.start_error;
}

OSStatus AudioDeviceGetCurrentTime(AudioObjectID id, AudioTimeStamp* timestamp) {
    CHECK(id == device && hal.running && hal.cycle);
    CHECK(timestamp->mFlags == kAudioTimeStampSampleTimeValid);
    ++hal.clock_reads;
    if (hal.on_clock) hal.on_clock();
    *timestamp = hal.current;
    return hal.clock_error;
}

OSStatus AudioDeviceStop(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == device && proc);
    ++hal.stops;
    if (!hal.cycle) return kAudioHardwareBadDeviceError;
    if (!hal.stop_error) hal.running = 0;
    return hal.stop_error;
}

OSStatus AudioDeviceDestroyIOProcID(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == device && proc);
    ++hal.destroys;
    if (!hal.cycle) return kAudioHardwareBadDeviceError;
    if (hal.destroy_error) return hal.destroy_error;
    Block_release(hal.cycle);
    hal.cycle = nullptr;
    return noErr;
}

namespace {

void worker_timeouts(unsigned type, const std::vector<Bytes>& units, AudioFormatID id, const Bytes& wire) {
    using namespace std::chrono;
    std::vector<std::span<const std::uint8_t>> views(units.begin(), units.end());
    auto expected = wire;
    if (id == kAudioFormat60958AC3) {
        // More than eight periods forces the producer to retry after a callback.
        for (unsigned i = 1; i < 11; ++i) {
            views.push_back(units.front());
            expected.insert(expected.end(), wire.begin(), wire.end());
        }
    }
    constexpr double origin = 8128.5;
    struct Step {
        unsigned delay_ms;
        UInt32 frames{};
        bool cancel{};
    };
    struct Script {
        std::span<const Step> steps;
        const Bytes& wire;
        std::atomic_bool& cancel;
        steady_clock::time_point time{};
        UInt32 scheduled{}, submitted{};
        double last_wake{};

        auto now() const { return time; }
        void wait() {
            CHECK(!steps.empty());
            const auto step = steps.front();
            steps = steps.subspan(1);
            time += milliseconds(step.delay_ms);
            cancel = step.cancel;
            if (!step.frames) return;

            AudioTimeStamp wake{}, out{};
            wake.mFlags = out.mFlags = kAudioTimeStampSampleTimeValid;
            out.mSampleTime = origin + scheduled;
            last_wake = wake.mSampleTime = out.mSampleTime - 256;
            Bytes bytes(4 * step.frames, 0xa5);
            AudioBufferList input{}, output{1, {{2, 4 * step.frames, bytes.data()}}};
            hal.cycle(&wake, &input, &wake, &output, &out);
            const auto count = std::min(bytes.size(), wire.size() - 4 * submitted);
            CHECK(!std::memcmp(bytes.data(), wire.data() + 4 * submitted, count));
            CHECK(std::all_of(bytes.begin() + count, bytes.end(), [](auto b) { return b == 0xa5; }));
            scheduled += step.frames;
            submitted += count / 4;
        }
    };

    CoreAudioOutput sink;
    const auto run = [&](std::initializer_list<Step> script, State state) {
        std::atomic_bool cancel{};
        Script clock{script, expected, cancel};
        const auto [status, position] = send_units(sink, type, views, cancel, {200, 40, 100},
            [&](ooa_transport* handle) { return sink.start_with_clock(device, stream, handle, id); }, clock);
        CHECK(position.has_value() == (clock.submitted != 0));
        if (position) {
            CHECK(position->wakeup_sample == clock.last_wake);
            const auto elapsed = clock.last_wake > origin ? static_cast<UInt32>(clock.last_wake - origin) : 0u;
            CHECK(position->elapsed_frames == std::min(elapsed, clock.submitted));
        }
        CHECK(clock.steps.empty() && status.state == state);
        CHECK(status.submitted_frames == clock.submitted && status.carrier_rate_hz == hal.nominal);
        CHECK(status.first_output_sample == (clock.submitted ? origin : 0.));
        CHECK(status.os_status == hal.destroy_error && status.cleanup_pending == bool(hal.destroy_error));
        if (status.cleanup_pending) {
            hal.destroy_error = noErr;
            const auto retry = sink.stop_with_clock();
            CHECK(!retry.status.cleanup_pending && retry.clock && position);
            CHECK(retry.clock->wakeup_sample == position->wakeup_sample);
            CHECK(retry.clock->elapsed_frames == position->elapsed_frames);
        }
        CHECK(!hal.cycle && hal.listeners.empty());
    };
    // A stopped endpoint can notify after prefill but before AudioDeviceStart
    // returns. In this case start itself cleans up the run.
    hal.halt_during_start = true;
    const auto initial = send_iec_with_clock(sink, device, stream, type, id, views, std::atomic_bool{});
    hal.halt_during_start = false;
    CHECK(initial.status.state == State::interrupted && initial.status.submitted_frames == 1024);
    CHECK(initial.clock && initial.clock->elapsed_frames == 384 && initial.clock->wakeup_sample == 484);
    CHECK(hal.listeners.empty() && !hal.cycle);

    run({{199}, {1}}, State::interrupted);
    hal.destroy_error = -21;
    run({{199, 257}, {39}, {1}}, State::interrupted);
    run({{199, 257}, {40, 0, true}}, State::stopped);
    // Split a MAT frame, then end in the middle of the last HAL buffer.
    // Two wakeups still precede the end of the submitted interval.
    const auto half = static_cast<UInt32>(expected.size() / 8);
    const Step last{39, half - 257 + 128};
    run({{199, 257}, {39, half}, last, {60, 16}, {39, 128}, {1}}, State::interrupted);
    run({{199, 257}, {39, half}, last, {60, 16}, {38, 128}, {1, 257}}, State::drained);
}

void negotiated_output(const ooa_transport_api_v1& api, unsigned type, const std::vector<Bytes>& units,
                       AudioStreamBasicDescription format, AudioFormatID alternate) {
    ooa_transport* handle{};
    CHECK(api.create(type, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 4) == OOA_TRANSPORT_OK);
    Bytes wire;
    ooa_transport_result result{};
    const auto append = [&] {
        for (unsigned i = 0; i < result.burst_count; ++i) {
            const auto& burst = result.bursts[i];
            CHECK(burst.byte_count == format.mBytesPerPacket);
            wire.insert(wire.end(), burst.bytes, burst.bytes + burst.byte_count);
        }
    };
    const auto preload = [&] {
        wire.clear();
        for (const auto& unit : units) {
            CHECK(api.push(handle, unit.data(), static_cast<UInt32>(unit.size()), &result) == OOA_TRANSPORT_OK);
            append();
        }
        CHECK(api.finish(handle, &result) == OOA_TRANSPORT_OK);
        append();
    };
    preload();
    CHECK(!wire.empty());

    const auto id = format.mFormatID;
    hal.nominal = format.mSampleRate;
    hal.physical = hal.io = format;
    CoreAudioOutput sink;
    const auto starts = hal.starts;
    const auto start = [&] { return sink.start(device, stream, handle, id); };
    const auto probe = [&] { return sink.probe(device, stream, handle, id); };
    const auto registrations = hal.registrations;
    hal.format_error = -71;
    const auto failed = probe();
    CHECK(failed.result == Match::unavailable && failed.os_status == -71);
    hal.format_error = noErr;
    hal.owner = -1;
    CHECK(probe().result == Match::unavailable);
    hal.owner = getpid();
    CHECK(probe().result == Match::match_start);
    CHECK(hal.registrations == registrations && sink.status().state == State::stopped);
    if (id != kAudioFormat60958AC3) {
        CHECK(CoreAudioAc3{}.start(device, stream, handle).state == State::invalid_source);
        CHECK(sink.start(device, stream, handle, alternate).state == State::unavailable);
        hal.io.mFormatID = alternate;
        CHECK(probe().result == Match::unavailable);
        CHECK(start().state == State::unavailable);
        hal.physical.mFormatID = alternate;
        CHECK(start().state == State::unavailable); // Both sides agree, host selected another ID.
        hal.physical = hal.io = format;
    }
    hal.nominal /= 4;
    CHECK(start().state == State::unavailable);
    hal.nominal = format.mSampleRate;
    hal.io.mFormatFlags = 0x0c;
    CHECK(start().state == State::unavailable);
    hal.io = format;
    hal.physical.mFramesPerPacket /= 2;
    CHECK(start().state == State::unavailable);
    hal.physical = format;
    CHECK(hal.starts == starts && !hal.cycle && hal.listeners.empty());
    CHECK(start().state == State::running && hal.starts == starts + 1 && hal.cycle);
    CHECK(probe().result == Match::busy);
    ooa_transport_period head{};
    CHECK(api.peek_output(handle, &head) == OOA_TRANSPORT_OK && !head.first_carrier_frame);
    CHECK(head.carrier_rate_hz * (head.carrier_channels / 2u) == format.mSampleRate);

    AudioTimeStamp now{}, out{};
    AudioBufferList input{};
    now.mFlags = out.mFlags = kAudioTimeStampSampleTimeValid;
    if (type == OOA_TRANSPORT_TRUEHD_MAT) {
        // The last IOProc ended inside a MAT carrier frame. Only the running
        // property changes; no further callback or abnormal-stop notice.
        for (const OSStatus error : {0, -52}) {
            now.mSampleTime = 8000;
            out.mSampleTime = 8128;
            Bytes block(257 * 4);
            AudioBufferList output{1, {{2, 257 * 4, block.data()}}};
            hal.cycle(&now, &input, &now, &output, &out);
            CHECK(!std::memcmp(block.data(), wire.data(), block.size()));
            CHECK(api.peek_output(handle, &head) == OOA_TRANSPORT_OK && head.first_carrier_frame == 384);
            const auto reads = hal.running_reads;
            hal.running_error = error;
            running_changed(0);
            CHECK(hal.running_reads == reads);
            const auto halted = sink.status();
            CHECK(halted.state == State::interrupted && halted.os_status == error);
            CHECK(halted.submitted_frames == 257 && halted.first_output_sample == 8128);
            CHECK(hal.running_reads == reads + 1);
            const auto stopped = sink.stop();
            CHECK(stopped.os_status == error && !stopped.cleanup_pending && hal.listeners.empty());
            hal.running_error = noErr;
            CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
            preload();
            CHECK(start().state == State::running);
        }
    }
    constexpr double origin = 1024.25;
    std::size_t sent{};
    const auto transfer = [&](UInt32 frames, double wake, double first) {
        Bytes bytes(4 * frames, 0xa5);
        AudioBufferList output{1, {{2, 4 * frames, bytes.data()}}};
        now.mSampleTime = wake;
        out.mSampleTime = first;
        hal.cycle(&now, &input, &now, &output, &out);
        const auto count = std::min(bytes.size(), wire.size() - sent);
        CHECK(output.mBuffers[0].mDataByteSize == bytes.size());
        CHECK(!std::memcmp(bytes.data(), wire.data() + sent, count));
        CHECK(std::all_of(bytes.data() + count, bytes.data() + bytes.size(), [](auto b) { return b == 0xa5; }));
        sent += count;
        const auto status = sink.status();
        CHECK(status.carrier_rate_hz == format.mSampleRate && status.submitted_frames == sent / 4);
        CHECK(status.first_output_sample == origin);
        return status.state;
    };

    // Split a MAT carrier frame, cross packet boundaries and leave a
    // partial final buffer. The wakeup trails the output by 128 HAL frames.
    double scheduled = origin;
    for (unsigned n = 0; sink.status().state == State::running; ++n) {
        const UInt32 frames = n % 2 ? 262 : 257;
        const auto state = transfer(frames, scheduled - 128, scheduled);
        CHECK(state == (scheduled - 128 >= origin + wire.size() / 4 ? State::drained : State::running));
        scheduled += frames;
    }
    CHECK(sent == wire.size() && sink.stop().state == State::drained);
    CHECK(hal.listeners.empty() && !hal.cycle);

    // Resume only past complete periods. The last 257 frames in the
    // first period can be scheduled a quarter frame early or late.
    for (const double shift : {-0.25, 0.25}) {
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        preload();
        CHECK(start().state == State::running);
        sent = 0;
        const auto period = format.mFramesPerPacket;
        const double nominal = origin + period;
        CHECK(transfer(period - 257, origin - 128, origin) == State::running);
        CHECK(transfer(257, nominal - 385, nominal - 257 + shift) == State::running);
        const auto wake = std::min(nominal, nominal + shift);
        const auto terminal = transfer(64, wake, nominal + 0.25);
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == (terminal == State::running ? State::stopped : State::drained));
        CHECK(clock && clock->wakeup_sample == wake);
        CHECK(clock->elapsed_frames == period - (shift > 0 ? 1 : 0));
        CHECK(stopped.submitted_frames >= period);
    }

    // An accepted sub-frame offset on the final buffer shifts the drain
    // boundary. Test an exact fill (EOF on the next call) and a short fill.
    for (const double shift : {-0.25, 0.25}) {
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        preload();
        CHECK(start().state == State::running);
        sent = 0;
        const auto total = static_cast<UInt32>(wire.size() / 4);
        constexpr UInt32 tail = 257;
        for (auto left = total - tail; left;) {
            const auto frames = std::min(512u, left);
            const double first = origin + sent / 4;
            CHECK(transfer(frames, first - 128, first) == State::running);
            left -= frames;
        }
        const auto nominal = origin + total;
        const auto end = nominal + shift;
        CHECK(transfer(tail + (shift > 0 ? 128 : 0), end - tail - 128, end - tail) == State::running);
        if (shift < 0) CHECK(transfer(128, nominal - 128, nominal) == State::running);
        const auto state = transfer(257, std::min(nominal, end), nominal + 128);
        CHECK(state == (shift < 0 ? State::drained : State::running));
        if (shift > 0) CHECK(transfer(257, nominal + 257, nominal + 385) == State::drained);
        CHECK(sent == wire.size() && sink.stop().state == State::drained);
    }
    // No further IOProc after the final data buffer. The device clock
    // must cross the actual end of the prefix, including a fractional shift.
    for (const UInt32 extra : {0u, 128u}) {
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        preload();
        CHECK(start().state == State::running);
        sent = 0;
        const auto total = static_cast<UInt32>(wire.size() / 4);
        const auto end = origin + total + (extra ? -0.25 : 0.25);
        const auto last_wake = end - 257 - 128;
        CHECK(transfer(total - 257, origin - 128, origin) == State::running);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = std::nextafter(end, 0.);
        CHECK(transfer(257 + extra, last_wake, end - 257) == State::running);
        hal.current.mSampleTime = end;
        CHECK(sink.status().state == State::drained);
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == State::drained && !stopped.os_status);
        CHECK(stopped.submitted_frames == total && sent == wire.size());
        CHECK(clock && clock->wakeup_sample == last_wake && clock->elapsed_frames == total);
        hal.current = {};
    }
    api.destroy(handle);
    worker_timeouts(type, units, id, wire);
}

void eac3_programmes(const ooa_transport_api_v1& api) {
    using eac3_fixture::five_channel_frame;
    using eac3_fixture::seven_channel_frame;
    using ooa::hdmi::Eac3Programme;
    using ooa::hdmi::fourcc;
    constexpr UInt32 period = 6144;
    constexpr Eac3Programme plain{0xf800, false}, paired{0xf800, true};
    constexpr auto cec3 = fourcc("cec3"), cc = fourcc("cc+3"), cd = fourcc("cd+3");
    ooa_transport* queue{};
    CHECK(api.create(OOA_TRANSPORT_AC3, &queue) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(queue, 6) == OOA_TRANSPORT_OK);
    Bytes wire, received;
    const auto push = [&](const Bytes& unit) {
        ooa_transport_result result{};
        CHECK(api.push(queue, unit.data(), static_cast<UInt32>(unit.size()), &result) == OOA_TRANSPORT_OK);
        CHECK(result.burst_count == 1 && result.bursts[0].byte_count == 4 * period);
        const auto& b = result.bursts[0];
        wire.insert(wire.end(), b.bytes, b.bytes + b.byte_count);
    };
    const auto head = [&](std::uint64_t frame) {
        ooa_transport_period_info info{};
        CHECK(api.peek_output_info(queue, &info) == OOA_TRANSPORT_OK);
        CHECK(info.period.first_carrier_frame == frame);
        return info;
    };
    const auto select = [&](AudioFormatID id) {
        hal.nominal = 192000;
        hal.io = hal.physical = {hal.nominal, id, 0x4c, 4 * period, period, 4, 2, 16, 0};
    };
    const auto cycle = [&](double first, UInt32 frames, UInt32 valid) {
        AudioTimeStamp wake{}, out{};
        wake.mFlags = out.mFlags = kAudioTimeStampSampleTimeValid;
        wake.mSampleTime = first - 128;
        out.mSampleTime = first;
        Bytes block(4 * frames, 0xa5);
        AudioBufferList input{}, output{1, {{2, 4 * frames, block.data()}}};
        hal.cycle(&wake, &input, &wake, &output, &out);
        CHECK(output.mBuffers[0].mDataByteSize == block.size());
        CHECK(std::all_of(block.begin() + 4 * valid, block.end(), [](auto b) { return b == 0xa5; }));
        received.insert(received.end(), block.begin(), block.begin() + 4 * valid);
    };

    // Changes 1 and 4 keep the speaker map. Change 3 moves a pair from
    // rear to height with identical Pc, Pd, channel count and evidence.
    push(five_channel_frame(true, false));
    push(five_channel_frame(true, true, 1));
    push(five_channel_frame(true, true, 2));
    push(seven_channel_frame(false, true, 3));
    push(seven_channel_frame(true, true, 4));
    push(seven_channel_frame(true, false, 5));
    ooa_transport_result result{};
    CHECK(api.finish(queue, &result) == OOA_TRANSPORT_OK);
    struct Programme { Eac3Programme request; UInt32 periods; AudioFormatID id; };
    constexpr Programme programmes[]{
        {plain, 1, cec3}, {paired, 2, cc}, {{0xfa00, true}, 1, cd},
        {{0xf810, true}, 1, cd}, {{0xf810, false}, 1, cec3}
    };
    CoreAudioOutput sink;
    for (unsigned i = 0; i < std::size(programmes); ++i) {
        const auto [request, count, id] = programmes[i];
        const auto open = [&](Eac3Programme programme) {
            return i ? sink.resume_programme(device, stream, queue, id, programme)
                     : sink.start_programme(device, stream, queue, id, programme);
        };
        select(id);
        const auto previous = received.size() / 4;
        const auto next = head(previous);
        CHECK(next.eac3_channel_map == request.channel_map);
        CHECK(bool(next.flags & OOA_TRANSPORT_EAC3_JOC_AUX) == request.joc_aux);
        if (!i) CHECK(next.flags == OOA_TRANSPORT_EAC3_TYPE_A);
        const auto starts = hal.starts;
        const auto probe = [&](Eac3Programme programme) { return sink.probe(device, stream, queue, id, programme); };
        const auto old_state = sink.status().state;
        const auto registrations = hal.registrations;
        CHECK(probe(i ? programmes[i - 1].request : paired).result == Match::invalid_source);
        CHECK(probe(request).result == (i ? Match::match_resume : Match::match_start));
        CHECK(hal.registrations == registrations && sink.status().state == old_state);
        CHECK(open(i ? programmes[i - 1].request : paired).status.state == State::invalid_source);
        if (i) {
            CHECK(sink.probe(device, stream, queue, id).result == Match::invalid_source);
            CHECK(sink.start_programme(device, stream, queue, id, request).status.state == State::invalid_source);
            hal.io.mFormatID = id == cec3 ? cd : cec3;
            CHECK(probe(request).result == Match::unavailable);
            CHECK(open(request).status.state == State::unavailable);
            select(id);
        }
        CHECK(hal.starts == starts && !hal.cycle && hal.listeners.empty());
        // The candidate with the wrong negotiated ID must never register.
        const NegotiatedRoute routes[]{{device, stream, id == cec3 ? cd : cec3}, {device, stream, id}};
        const auto before = hal.registrations;
        const auto started = try_eac3_programme(sink, queue, request, routes);
        CHECK(started && started->status.state == State::running && !started->status.submitted_frames && !started->clock);
        CHECK(hal.registrations == before + hal.listeners.size());
        CHECK(open(request).status.state == State::busy);
        head(previous);
        const auto total = count * period;
        const double origin = 8192.5 - i * 1024.;
        const double last = origin + 257 + (i % 2 ? 0.25 : -0.25);
        cycle(origin, 257, 257);
        cycle(last, total - 257 + (i % 2 ? 0 : 257), total - 257);
        const auto end = last + total - 257;
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = std::nextafter(end, 0.);
        const auto pending = sink.status();
        CHECK(pending.state == State::running && pending.submitted_frames == total);
        CHECK(pending.first_output_sample == origin && pending.carrier_rate_hz == 192000);
        hal.current.mSampleTime = end;
        CHECK(sink.status().state == State::drained);
        if (!i) hal.destroy_error = -21;
        auto stopped = sink.stop_with_clock();
        CHECK(stopped.status.state == State::drained && stopped.clock && stopped.clock->elapsed_frames == total);
        if (!i) {
            CHECK(stopped.status.cleanup_pending && stopped.status.os_status == -21);
            CHECK(sink.probe(device, stream, queue, cc, paired).result == Match::busy);
            CHECK(sink.resume_programme(device, stream, queue, cc, paired).status.state == State::busy);
            hal.destroy_error = noErr;
            stopped = sink.stop_with_clock();
            CHECK(stopped.clock && stopped.clock->elapsed_frames == total);
        }
        CHECK(!stopped.status.cleanup_pending && !hal.cycle && hal.listeners.empty());
        CHECK(!sink.stop_with_clock().clock);
        hal.current = {};
    }
    CHECK(received == wire);
    ooa_transport_period_info eof{};
    CHECK(api.peek_output_info(queue, &eof) == OOA_TRANSPORT_END);

    const auto finish_pair = [&] {
        cycle(512, period, period);
        cycle(512 + period + 0.25, 256, 0);
        cycle(512 + period + 256, 256, 0);
        CHECK(sink.stop().state == State::drained && received == wire);
    };

    // A device reading can predate a callback that overlaps the query.
    // The next query must cover that callback, even if its reading is
    // newer than the previous device reading.
    for (const bool complete : {false, true})
    for (const bool rollback : {true, false}) {
        CHECK(api.reset(queue) == OOA_TRANSPORT_OK);
        wire.clear();
        received.clear();
        push(five_channel_frame(true, false));
        push(five_channel_frame(true, true, 7));
        CHECK(api.finish(queue, &result) == OOA_TRANSPORT_OK);
        select(cec3);
        CHECK(sink.start_programme(device, stream, queue, cec3, plain).status.state == State::running);
        constexpr double origin = 1024.25, end = origin + period, wake = end - 128;
        cycle(origin, period, period);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = origin - 128;
        hal.on_clock = [&] { cycle(end, 256, 0); };
        CHECK(sink.status().state == State::running);
        hal.on_clock = [&] { if (complete) cycle(end + 256, 256, 0); };
        hal.current.mSampleTime = rollback ? std::nextafter(wake, 0.) : wake;
        const auto before_stop = sink.status();
        hal.on_clock = {};
        CHECK(before_stop.state == (complete ? State::drained :
                                    rollback ? State::discontinuity : State::running));
        hal.current.mSampleTime = end;
        const auto [stopped, clock] = sink.stop_with_clock();
        hal.current = {};
        CHECK(stopped.state == (rollback && !complete ? State::discontinuity : State::drained));
        CHECK(clock && clock->wakeup_sample == (complete ? wake + 256 : wake));
        CHECK(clock->elapsed_frames == (rollback && !complete ? period - 128 : period));
        CHECK(received.size() == 4 * period && std::equal(received.begin(), received.end(), wire.begin()));
        select(cc);
        CHECK(sink.probe(device, stream, queue, cc, paired).result ==
              (rollback ? Match::invalid_source : Match::match_resume));
        const auto resume = sink.resume_programme(device, stream, queue, cc, paired);
        head(period);
        if (rollback) {
            CHECK(resume.status.state == State::invalid_source);
            continue;
        }
        CHECK(resume.status.state == State::running);
        finish_pair();
    }

    // Dual mono has a channel count but no unambiguous programme map.
    CHECK(api.reset(queue) == OOA_TRANSPORT_OK);
    const std::array<std::optional<std::uint8_t>, 5> blocks{};
    push(eac3_fixture::channel_frame(0, false, 0, false, {}, {}, {.later_dynrng = blocks, .dither_only = true}));
    CHECK(!head(0).eac3_channel_map);
    CHECK(sink.start_programme(device, stream, queue, cec3, {}).status.state == State::invalid_source);

    // A refilled queue can be resumed only when the old clock has covered
    // the entire period. The producer can publish before or after stop.
    enum Case { switch_at_stop, refill_during_stop, refill_after_stop, early, prefetched, interrupted, moved };
    for (auto event : {switch_at_stop, refill_during_stop, refill_after_stop, early, prefetched, interrupted, moved}) {
        CHECK(api.reset(queue) == OOA_TRANSPORT_OK);
        received.clear();
        wire.clear();
        select(cec3);
        push(five_channel_frame(true, false));
        CHECK(sink.start_programme(device, stream, queue, cec3, plain).status.state == State::running);
        constexpr double origin = 1024.25;
        const auto submitted = event == prefetched ? period - 257 : period;
        cycle(origin, submitted, submitted);
        if (event != prefetched && event != switch_at_stop) {
            cycle(origin + period, 256, 0);
            CHECK(sink.status().state == State::underrun);
        }
        const auto refill = [&] {
            push(five_channel_frame(true, true, 7));
            CHECK(api.finish(queue, &result) == OOA_TRANSPORT_OK);
        };
        if (event == refill_during_stop || event == switch_at_stop) hal.on_clock = refill;
        else if (event != refill_after_stop) refill();
        if (event == interrupted) {
            cycle(origin + period + 256, 256, 0);
            running_changed(0);
        }
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = event == early ? std::nextafter(origin + period, 0.) : origin + period;
        const auto [status, clock] = sink.stop_with_clock();
        hal.on_clock = {};
        hal.current = {};
        CHECK(status.state == (event == prefetched ? State::stopped :
                               event == switch_at_stop ? State::drained : State::underrun));
        CHECK(clock && clock->elapsed_frames == (event == early ? period - 1 : submitted));
        if (event == refill_after_stop) refill();
        head(period);
        if (event == moved) {
            std::uint8_t word_pair[4];
            ooa_transport_delivery d{};
            CHECK(api.read_output(queue, word_pair, 4, &d) == OOA_TRANSPORT_OK);
        }
        select(cc);
        if (event == refill_after_stop) {
            // The same absolute head on another queue is insufficient.
            ooa_transport* other{};
            CHECK(api.create(OOA_TRANSPORT_AC3, &other) == OOA_TRANSPORT_OK);
            CHECK(api.prepare_output(other, 2) == OOA_TRANSPORT_OK);
            const auto unit = five_channel_frame(true, true, 7);
            for (unsigned i = 0; i < 2; ++i)
                CHECK(api.push(other, unit.data(), static_cast<UInt32>(unit.size()), &result) == OOA_TRANSPORT_OK);
            Bytes skip(period * 4);
            ooa_transport_delivery d{};
            CHECK(api.read_output(other, skip.data(), 4 * period, &d) == OOA_TRANSPORT_OK && d.carrier_frames == period);
            CHECK(sink.probe(device, stream, other, cc, paired).result == Match::invalid_source);
            CHECK(sink.resume_programme(device, stream, other, cc, paired).status.state == State::invalid_source);
            api.destroy(other);
        }
        const auto resumed = sink.resume_programme(device, stream, queue, cc, paired);
        if (event != switch_at_stop && event != refill_during_stop && event != refill_after_stop) {
            CHECK(resumed.status.state == State::invalid_source && !hal.cycle && hal.listeners.empty());
            head(period + (event == moved));
            continue;
        }
        CHECK(resumed.status.state == State::running);
        finish_pair();
    }
    api.destroy(queue);
}

void stop_during_validation(const ooa_transport_api_v1& api, ooa_transport* queue) {
    struct Delivery : ooa::hdmi::CoreAudioDelivery {
        using CoreAudioDelivery::transfer;
        using CoreAudioDelivery::with_callback;
    };
    const auto frames = eac3_fixture::numbered_ac3_mono(2);
    enum Event { valid, missing_time, overlap };
    for (auto event : {valid, missing_time, overlap}) {
        ooa_transport_result r{};
        CHECK(api.reset(queue) == OOA_TRANSPORT_OK);
        CHECK(api.push(queue, frames[0].data(), static_cast<UInt32>(frames[0].size()), &r) == OOA_TRANSPORT_OK);
        Delivery out;
        CHECK(out.prime(queue));
        Bytes block(1536 * 4);
        out.render(block.data(), 1536 * 4, 896, 1024);
        out.render(block.data(), 128 * 4, 2432, 2560);
        CHECK(out.status().state == State::underrun);
        CHECK(api.push(queue, frames[1].data(), static_cast<UInt32>(frames[1].size()), &r) == OOA_TRANSPORT_OK);

        // Pause after admission, before validating the time. An overlapping
        // callback can retire this clock only while admission is open.
        std::atomic<bool> entered{};
        std::thread io([&] {
            out.with_callback([&] {
                if (event == overlap) out.render(block.data(), 128 * 4, 2560, 2688);
                entered = true;
                while (!out.closing()) std::this_thread::yield();
                out.render(nullptr, 0, 0, 0);
                if (event == missing_time) return out.interrupt(State::discontinuity);
                out.transfer(block.data(), 128 * 4, 2560, 2688);
            });
        });
        while (!entered.load()) std::this_thread::yield();
        out.close_callbacks();
        const auto usable = out.can_sample_clock();
        const auto clock = out.stop();
        io.join();
        CHECK(usable == (event == valid) && out.status().state == State::underrun);
        CHECK(clock && clock->wakeup_sample == (event == valid ? 2560 : 2432));
        CHECK(clock->elapsed_frames == (event == valid ? 1536 : 1408));
        ooa_transport_period next{};
        CHECK(api.peek_output(queue, &next) == OOA_TRANSPORT_OK && next.first_carrier_frame == 1536);
    }
}

// Unplug the HDMI device mid-stream, then follow the documented recovery:
// stop until cleanup completes, reset the queue, refill from the AU holding
// the last sample time the HAL reported as current and start the
// reconnected device. Received bytes before that AU plus the new run must
// equal the uninterrupted carrier. Each AC-3 frame is independent.
void unplug_recovery(const ooa_transport_api_v1& api) {
    constexpr unsigned units = 4, period = 1536, block_frames = 512, latency = 128;
    auto frames = eac3_fixture::numbered_ac3_mono(units);
    ooa_transport* handle{};
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, units) == OOA_TRANSPORT_OK);
    Bytes full;
    const auto refill = [&](unsigned from, Bytes* wire) {
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        ooa_transport_result r{};
        for (unsigned i = from; i < frames.size(); ++i) {
            CHECK(api.push(handle, frames[i].data(), static_cast<UInt32>(frames[i].size()), &r) == OOA_TRANSPORT_OK);
            for (unsigned b = 0; wire && b < r.burst_count; ++b)
                wire->insert(wire->end(), r.bursts[b].bytes, r.bursts[b].bytes + r.bursts[b].byte_count);
        }
        CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && !r.burst_count);
    };
    refill(0, &full);
    CHECK(full.size() == 4u * units * period);

    AudioTimeStamp now{}, out{};
    now.mFlags = out.mFlags = kAudioTimeStampSampleTimeValid;
    AudioBufferList input{};
    const auto cycle = [&](CoreAudioAc3& sink, unsigned n, double start, unsigned total, Bytes& received,
                           State expected = State::running, unsigned extra_lead = 0) {
        Bytes block(4 * block_frames, 0xcc);
        AudioBufferList output{1, {{2, static_cast<UInt32>(block.size()), block.data()}}};
        now.mSampleTime = start + n * block_frames;
        out.mSampleTime = now.mSampleTime + latency;
        now.mSampleTime -= extra_lead;
        hal.cycle(&now, &input, &now, &output, &out);
        const auto copied = std::min(block.size(), 4 * total - received.size());
        received.insert(received.end(), block.begin(), block.begin() + copied);
        CHECK(std::all_of(block.begin() + copied, block.end(), [](auto b) { return b == 0xcc; }));
        const auto status = sink.status();
        CHECK(status.submitted_frames == received.size() / 4);
        if (expected == State::running && n * block_frames >= total + latency) expected = State::drained;
        CHECK(status.state == expected);
    };
    const auto verify_resume = [&](CoreAudioAc3& sink, Bytes& received, CoreAudioAc3::Clock clock) {
        const auto resume = static_cast<unsigned>(clock.elapsed_frames / period);
        received.resize(4 * resume * period);
        refill(resume, nullptr);
        hal.device_gone = hal.stream_gone = false; // Reconnected, reusing both IDs.
        CHECK(sink.start(device, stream, handle).state == State::running);
        const auto remaining = (static_cast<unsigned>(frames.size()) - resume) * period;
        Bytes resumed;
        for (unsigned n = 0; sink.status().state == State::running; ++n)
            cycle(sink, n, 0, remaining, resumed);
        const auto [drained, end] = sink.stop_with_clock();
        CHECK(drained.state == State::drained && drained.submitted_frames == remaining);
        CHECK(end && end->elapsed_frames == drained.submitted_frames && end->wakeup_sample == now.mSampleTime);
        CHECK(drained.first_output_sample == latency && !drained.cleanup_pending && hal.listeners.empty());
        received.insert(received.end(), resumed.begin(), resumed.end());
        CHECK(received == full);
    };

    // Stop between callbacks after scheduling part of AU 2. The queue has
    // already supplied two AUs. The last callback only confirmed 1408 frames.
    constexpr double origin = 4096.5;
    const auto submit = [&](CoreAudioAc3& sink, std::array<double, 4> shifts = {}) {
        refill(0, nullptr);
        hal.device_gone = hal.stream_gone = false;
        CHECK(sink.start(device, stream, handle).state == State::running);
        Bytes received;
        for (unsigned n = 0; n < shifts.size(); ++n) cycle(sink, n, origin + shifts[n], units * period, received);
        CHECK(received.size() == 2048 * 4);
        CHECK(std::equal(received.begin(), received.end(), full.begin()));
        ooa_transport_period head{};
        CHECK(api.peek_output(handle, &head) == OOA_TRANSPORT_OK && head.first_carrier_frame == 3072);
        return received;
    };

    for (const double offset : {-0.25, 0., 0.25}) {
        CoreAudioAc3 sink;
        auto received = submit(sink);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = origin + latency + period + offset;
        // A callback arriving during the final HAL query must leave AU 2 alone.
        hal.on_clock = [&] {
            AudioTimeStamp wake = now, next = out;
            wake.mSampleTime += block_frames;
            next.mSampleTime += block_frames;
            Bytes block(4 * block_frames, 0xcc);
            AudioBufferList buffers{1, {{2, 4 * block_frames, block.data()}}};
            hal.cycle(&wake, &input, &wake, &buffers, &next);
            // A late callback cannot invalidate the clock being sampled.
            wake.mFlags = 0;
            hal.cycle(&wake, &input, &wake, &buffers, &next);
            buffers.mNumberBuffers = 0;
            hal.cycle(&wake, &input, &wake, &buffers, &next);
            CHECK(std::all_of(block.begin(), block.end(), [](auto b) { return b == 0xcc; }));
        };
        hal.destroy_error = -21;
        const auto [stopped, clock] = sink.stop_with_clock();
        hal.on_clock = {};
        CHECK(stopped.state == State::stopped && stopped.cleanup_pending && stopped.os_status == -21);
        CHECK(clock && clock->wakeup_sample == origin + 1536 && stopped.submitted_frames == 2048);
        CHECK(clock->elapsed_frames == (offset < 0 ? 1535 : 1536));
        hal.destroy_error = noErr;
        const auto reads = hal.clock_reads;
        hal.current.mSampleTime += period;
        const auto retry = sink.stop_with_clock();
        CHECK(!retry.status.cleanup_pending && retry.clock && hal.clock_reads == reads);
        CHECK(retry.clock->elapsed_frames == clock->elapsed_frames);
        hal.current = {};

        verify_resume(sink, received, *clock);
    }

    // Resume at AU 2 as soon as the third write has elapsed, even when
    // the second write had a larger scheduling delay.
    for (const double shift : {-0.25, 0., 0.125}) {
        const auto end = origin + latency + period + shift;
        for (const double sample : {std::nextafter(end, 0.), end, std::nextafter(end, end + 1)}) {
            CoreAudioAc3 sink;
            auto received = submit(sink, {0., 0.25, shift, 0.});
            hal.current.mFlags = kAudioTimeStampSampleTimeValid;
            hal.current.mSampleTime = sample;
            const auto [stopped, clock] = sink.stop_with_clock();
            CHECK(stopped.state == State::stopped && stopped.submitted_frames == 2048);
            CHECK(clock && clock->elapsed_frames == (sample < end ? period - 1 : period));
            hal.current = {};
            verify_resume(sink, received, *clock);
        }
    }

    // Two whole periods queued to HAL. The first period uses its own
    // phase, including when the next AU has a later output phase.
    const auto first_end = origin + latency + period - 0.25;
    for (double sample : {std::nextafter(first_end, 0.), first_end, first_end + 0.25}) {
        CoreAudioAc3 sink;
        refill(0, nullptr);
        CHECK(sink.start(device, stream, handle).state == State::running);
        Bytes received;
        for (unsigned n = 0; n < 7; ++n) {
            const auto shift = n == 2 ? -0.25 : n == 5 ? 0.25 : 0.;
            cycle(sink, n, origin + shift, units * period, received, State::running, 2 * period);
        }
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = sample;
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == State::stopped && stopped.submitted_frames == 7 * block_frames);
        CHECK(clock && clock->elapsed_frames == (sample < first_end ? period - 1 : period));
        hal.current = {};
        verify_resume(sink, received, *clock);
    }

    enum Fault { halted, during_query, failed, invalid, rollback, unavailable };
    for (const auto fault : {halted, during_query, failed, invalid, rollback, unavailable}) {
        CoreAudioAc3 sink;
        submit(sink);
        hal.current.mFlags = fault == unavailable ? 0 : kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = fault == invalid ? std::numeric_limits<double>::quiet_NaN() : origin + 2048;
        if (fault == rollback) hal.current.mSampleTime = now.mSampleTime - 1;
        hal.clock_error = fault == failed ? OSStatus{kAudioHardwareNotRunningError} : noErr;
        if (fault == during_query) hal.on_clock = [] { running_changed(0); };
        if (fault == halted) running_changed(0);
        const auto reads = hal.clock_reads;
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == (fault == invalid || fault == rollback ? State::discontinuity :
                                fault == unavailable ? State::stopped : State::interrupted));
        CHECK(stopped.os_status == hal.clock_error && !stopped.cleanup_pending);
        CHECK(hal.clock_reads == reads + (fault == halted ? 0 : 1));
        CHECK(clock && clock->elapsed_frames == 1408 && clock->wakeup_sample == origin + 1536);
        hal.current = {};
        hal.clock_error = noErr;
        hal.on_clock = {};
    }

    // Polling can confirm more frames than the last IOProc wakeup.
    // Keep that progress if a later device reading fails or moves back.
    for (bool failed_read : {false, true}) {
        CoreAudioAc3 sink;
        auto received = submit(sink);
        for (unsigned n = 4; n < units * period / block_frames; ++n)
            cycle(sink, n, origin, units * period, received);
        CHECK(received == full);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = origin + latency + units * period - 0.25;
        CHECK(sink.status().state == State::running);
        if (failed_read) hal.clock_error = kAudioHardwareNotRunningError;
        else hal.current.mSampleTime -= 128;
        CHECK(sink.status().state == (failed_read ? State::interrupted : State::discontinuity));
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.os_status == hal.clock_error && clock && clock->elapsed_frames == units * period - 1);
        CHECK(clock->wakeup_sample == now.mSampleTime);
        hal.current = {};
        hal.clock_error = noErr;
    }

    // An empty callback leaves the final 128 frames of AU 1 still in flight.
    // A replacement route's clock cannot confirm them.
    const auto starve = [&](CoreAudioAc3& sink) {
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        ooa_transport_result r{};
        CHECK(api.push(handle, frames[0].data(), static_cast<UInt32>(frames[0].size()), &r) == OOA_TRANSPORT_OK);
        CHECK(sink.start(device, stream, handle).state == State::running);
        Bytes received;
        for (unsigned n = 0; n < 3; ++n) cycle(sink, n, origin, period, received);
        cycle(sink, 3, origin, period, received, State::underrun);
        CHECK(received.size() == 4 * period && std::equal(received.begin(), received.end(), full.begin()));
        return received;
    };

    enum class Route { live, stopped, replaced, during_query, failed };
    for (const auto route : {Route::live, Route::stopped, Route::replaced, Route::during_query, Route::failed}) {
        CoreAudioAc3 sink;
        auto received = starve(sink);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = origin + latency + period;
        if (route == Route::stopped) running_changed(0);
        if (route == Route::replaced) remove_output(false);
        if (route == Route::during_query) hal.on_clock = [] { remove_output(false); };
        if (route == Route::failed) hal.clock_error = kAudioHardwareNotRunningError;
        // Keep the live device running across a cleanup retry.
        if (route == Route::live) hal.stop_error = hal.destroy_error = -21;
        const auto reads = hal.clock_reads;
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == State::underrun && stopped.submitted_frames == period);
        CHECK(clock && clock->wakeup_sample == origin + period);
        CHECK(clock->elapsed_frames == (route == Route::live ? period : period - latency));
        CHECK(hal.clock_reads == reads + (route != Route::stopped && route != Route::replaced));
        if (route == Route::failed) CHECK(stopped.os_status == hal.clock_error);
        if (route == Route::live) {
            CHECK(stopped.cleanup_pending);
            hal.stop_error = hal.destroy_error = noErr;
            const auto retry = sink.stop_with_clock();
            CHECK(!retry.status.cleanup_pending && retry.clock && retry.clock->elapsed_frames == period);
            CHECK(hal.clock_reads == reads + 1);
        }
        hal.current = {};
        hal.clock_error = noErr;
        hal.on_clock = {};
        verify_resume(sink, received, *clock);
    }

    // HAL can run more cycles before the control thread stops. A continuous
    // cycle confirms AU 1 before the route changes. A missed frame retires
    // that clock, even if the device later reports a time beyond the AU.
    for (const bool skip : {false, true}) {
        CoreAudioAc3 sink;
        auto received = starve(sink);
        ooa_transport_result r{};
        CHECK(api.push(handle, frames[1].data(), static_cast<UInt32>(frames[1].size()), &r) == OOA_TRANSPORT_OK);
        const auto reads = hal.clock_reads;
        cycle(sink, 4, origin + (skip ? 1 : 0), period, received, State::underrun);
        if (!skip) remove_output(false);
        cycle(sink, 5, origin, period, received, State::underrun);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = origin + 6 * block_frames;
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == State::underrun && stopped.submitted_frames == period);
        CHECK(clock && clock->wakeup_sample == origin + (skip ? 3 : 4) * block_frames);
        CHECK(clock->elapsed_frames == (skip ? period - latency : period));
        CHECK(hal.clock_reads == reads && !stopped.cleanup_pending);
        ooa_transport_period queued{};
        CHECK(api.peek_output(handle, &queued) == OOA_TRANSPORT_OK && queued.first_carrier_frame == period);
        hal.current = {};
        verify_resume(sink, received, *clock);
    }

    // A late END confirms an exact fill. An open queue or an unsubmitted
    // suffix in the prefetch buffer still requires a manual stop.
    enum Tail { open_queue, buffered, finished };
    for (auto tail : {open_queue, buffered, finished}) {
        CoreAudioAc3 sink;
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        ooa_transport_result r{};
        CHECK(api.push(handle, frames[0].data(), static_cast<UInt32>(frames[0].size()), &r) == OOA_TRANSPORT_OK);
        CHECK(sink.start(device, stream, handle).state == State::running);
        Bytes received;
        const unsigned blocks = tail == buffered ? 2 : 3;
        for (unsigned n = 0; n < blocks; ++n) cycle(sink, n, origin, period, received);
        if (tail != open_queue) CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK);
        hal.current.mFlags = kAudioTimeStampSampleTimeValid;
        hal.current.mSampleTime = origin + latency + period;
        hal.destroy_error = -21;
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == (tail == finished ? State::drained : State::stopped));
        CHECK(clock && clock->elapsed_frames == blocks * block_frames);
        CHECK(stopped.submitted_frames == clock->elapsed_frames && stopped.cleanup_pending);
        if (tail == open_queue) CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK);
        hal.destroy_error = noErr;
        CHECK(sink.stop().state == stopped.state);
        hal.current = {};
    }

    for (const unsigned before : {1u, 6u, 11u}) {
        CoreAudioAc3 sink;
        refill(0, nullptr);
        hal.device_gone = hal.stream_gone = false;
        CHECK(sink.start(device, stream, handle).state == State::running);
        Bytes received;
        constexpr double start = 2048.5;
        for (unsigned n = 0; n < before; ++n) cycle(sink, n, start, units * period, received);
        const double current = now.mSampleTime;
        remove_output(true);
        CHECK(sink.status().state == State::interrupted);
        const auto [stopped, clock] = sink.stop_with_clock();
        CHECK(stopped.state == State::interrupted && !stopped.cleanup_pending);
        CHECK(clock && clock->wakeup_sample == current);
        CHECK(!sink.stop_with_clock().clock);
        CHECK(stopped.submitted_frames == before * block_frames && received.size() == 4 * stopped.submitted_frames);
        CHECK(!std::memcmp(received.data(), full.data(), received.size()));
        CHECK(!hal.cycle && hal.listeners.empty() && !hal.restart);

        CHECK(stopped.first_output_sample == start + latency);
        const auto confirmed = before > 1 ? (before - 1) * block_frames - latency : 0;
        CHECK(clock->elapsed_frames == confirmed);
        verify_resume(sink, received, *clock);
    }

    // The final AU changes phase every frame, evicting the first AU
    // from the write history. Also span more than 64 IEC boundaries.
    const auto early_end = origin + period - 0.25;
    for (const unsigned queued : {3u, 129u}) {
        frames = eac3_fixture::numbered_ac3_mono(queued + 1);
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        CHECK(api.prepare_output(handle, queued + 1) == OOA_TRANSPORT_OK);
        full.clear();
        for (bool unplug : {false, true}) {
            for (double sample : {std::nextafter(early_end, 0.), early_end, std::nextafter(early_end, early_end + 1)}) {
                CoreAudioAc3 sink;
                refill(0, full.empty() ? &full : nullptr);
                CHECK(sink.start(device, stream, handle).state == State::running);
                // On unplug only the last wakeup supplies a clock. A manual
                // stop samples the device one frame after the last wakeup.
                const auto last = queued * period - (unplug ? 1u : 0u);
                Bytes received(queued * period * 4);
                for (unsigned i = 0, index = 0; i < queued * period; ++index) {
                    const unsigned length = i < 2 * period || i >= (queued - 1) * period ? 1 : period;
                    AudioBufferList output{1, {{2, 4 * length, received.data() + 4 * i}}};
                    now.mSampleTime = sample - (last - i);
                    out.mSampleTime = origin + i + (!index ? 0. : index % 2 ? -0.25 : 0.25);
                    hal.cycle(&now, &input, &now, &output, &out);
                    i += length;
                }
                CHECK(std::equal(received.begin(), received.end(), full.begin()));
                if (unplug) remove_output(true);
                else {
                    hal.current.mFlags = kAudioTimeStampSampleTimeValid;
                    hal.current.mSampleTime = sample;
                }
                const auto [status, clock] = sink.stop_with_clock();
                CHECK(status.state == (unplug ? State::interrupted : State::stopped));
                CHECK(status.submitted_frames == queued * period && clock && clock->wakeup_sample == now.mSampleTime);
                CHECK(clock->elapsed_frames == (sample < early_end ? period - 1 : period));
                hal.current = {};
                verify_resume(sink, received, *clock);
            }
        }
    }
    api.destroy(handle);
}

} // namespace

int main() {
    CoreAudioAc3 sink;
    ooa_transport_api_v1 api{};
    ooa_transport* handle{};
    CHECK(ooa_transport_get_api(1, 5, sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 1) == OOA_TRANSPORT_OK);
    auto unit = eac3_fixture::ac3_mono();
    Bytes expected;
    const auto start = [&] {
        CHECK(hal.listeners.empty() && !hal.changed && !hal.cycle);
        hal.device_gone = hal.stream_gone = false;
        ooa_transport_result r{};
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        CHECK(api.push(handle, unit.data(), static_cast<UInt32>(unit.size()), &r) == OOA_TRANSPORT_OK);
        expected.assign(r.bursts[0].bytes, r.bursts[0].bytes + r.bursts[0].byte_count);
        CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK);
        return sink.start(device, stream, handle);
    };

    CHECK(sink.start(device, stream, handle).state == State::invalid_source);
    hal.inputs = 1;
    CHECK(start().state == State::unavailable);
    hal.inputs = 0;
    hal.outputs = 2;
    CHECK(start().state == State::unavailable);
    hal.outputs = 1;
    hal.type = kAudioDeviceTransportTypeUSB;
    CHECK(start().state == State::unavailable);
    hal.type = kAudioDeviceTransportTypeDisplayPort;
    hal.owner = -1;
    CHECK(start().state == State::unavailable);
    hal.owner = getpid();
    hal.selected = stream + 1;
    CHECK(start().state == State::unavailable);
    hal.selected = stream;
    hal.io.mFormatID = kAudioFormatLinearPCM;
    CHECK(start().state == State::unavailable);
    hal.io.mFormatID = kAudioFormat60958AC3;
    hal.fail_listener = 5;
    CHECK(start().os_status == -99 && !hal.starts);
    hal.fail_listener = 0;
    hal.start_error = -2;
    CHECK(start().os_status == -2 && hal.starts == 1 && hal.destroys == 1 && !hal.stops);
    hal.start_error = noErr;

    CHECK(start().state == State::running && hal.changed && hal.cycle);
    CHECK(sink.start(device, stream, handle).state == State::busy);
    const auto old_cycle = Block_copy(hal.cycle);
    const auto old_change = Block_copy(hal.changed);
    AudioTimeStamp now{}, out{};
    now.mFlags = out.mFlags = kAudioTimeStampSampleTimeValid;
    Bytes block(512 * 4);
    AudioBufferList input{}, buffers{1, {{2, static_cast<UInt32>(block.size()), block.data()}}};
    const auto cycle = [&](unsigned n, AudioDeviceIOBlock callback) {
        now.mSampleTime = n * 512;
        out.mSampleTime = now.mSampleTime + 128;
        std::fill(block.begin(), block.end(), 0);
        callback(&now, &input, &now, &buffers, &out);
        CHECK(buffers.mBuffers[0].mDataByteSize == block.size());
    };
    cycle(0, hal.cycle);
    CHECK(!std::memcmp(expected.data(), block.data(), block.size()) && sink.status().submitted_frames == 512);
    const AudioObjectPropertyAddress property{kAudioStreamPropertyVirtualFormat,
                                               kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    hal.changed(1, &property);
    cycle(1, hal.cycle);
    CHECK(block == Bytes(block.size()) && sink.status().state == State::interrupted);
    hal.stop_error = -42;
    CHECK(sink.stop().os_status == -42);
    hal.stop_error = noErr;

    // A copied callback or property notification can outlive its registration.
    hal.type = kAudioDeviceTransportTypeHDMI;
    CHECK(start().state == State::running);
    old_change(1, &property);
    cycle(1, old_cycle);
    CHECK(block == Bytes(block.size()) && sink.status().state == State::running);
    for (unsigned n = 0; n < 3; ++n) {
        cycle(n, hal.cycle);
        CHECK(!std::memcmp(expected.data() + n * block.size(), block.data(), block.size()));
    }
    cycle(3, hal.cycle);
    CHECK(sink.status().state == State::running);
    cycle(4, hal.cycle);
    CHECK(sink.status().state == State::drained);
    CHECK(sink.stop().submitted_frames == 1536 && hal.listeners.empty() && !hal.cycle);
    CHECK(hal.starts == 3 && hal.stops == 2 && hal.destroys == 3);

    // A stopped IOProc and a listener can fail to unregister independently.
    CHECK(start().state == State::running);
    hal.destroy_error = -21;
    hal.fail_remove = kAudioStreamPropertyVirtualFormat;
    hal.remove_error = -22;
    CHECK(sink.stop().os_status == -21 && sink.status().cleanup_pending);
    CHECK(hal.cycle && hal.changed && hal.restart && hal.listeners.size() == 2);
    cycle(0, hal.cycle);
    CHECK(block == Bytes(block.size()) && sink.status().submitted_frames == 0);
    CHECK(sink.start(device, stream, handle).state == State::busy);
    hal.destroy_error = noErr;
    CHECK(sink.stop().os_status == -22 && sink.status().cleanup_pending);
    CHECK(!hal.cycle && hal.changed && hal.restart && hal.listeners.size() == 2 && hal.stops == 3);
    hal.fail_remove = 0;
    hal.remove_error = noErr;
    CHECK(!sink.stop().cleanup_pending && sink.status().os_status == noErr);
    CHECK(hal.listeners.empty() && !hal.changed && hal.destroys == 5);

    // A running notification can already be pending when AudioDeviceStart
    // succeeds. The first failed query owns the error, even if cleanup fails.
    hal.running_error = -52;
    hal.destroy_error = -21;
    const auto lost_at_start = start();
    CHECK(lost_at_start.state == State::interrupted && lost_at_start.os_status == hal.running_error);
    CHECK(lost_at_start.cleanup_pending && hal.cycle && hal.restart);
    CHECK(sink.start(device, stream, handle).state == State::busy);
    hal.running_error = hal.destroy_error = noErr;
    CHECK(!sink.stop().cleanup_pending && !hal.cycle && hal.listeners.empty());

    // A route notification can arrive while registering the watches or
    // reading the current format. A later registration that fails to unwind
    // would needlessly block the replacement route.
    for (const bool during_add : {true, false}) {
        hal.change_during_add = during_add;
        hal.change_during_read = !during_add;
        hal.fail_remove = during_add ? kAudioStreamPropertyVirtualFormat : 0;
        hal.remove_error = -22;
        hal.destroy_error = during_add ? noErr : -21;
        const auto interrupted = start();
        CHECK(interrupted.state == State::interrupted && !interrupted.cleanup_pending);
        CHECK(interrupted.os_status == noErr && !hal.cycle && hal.listeners.empty());
        hal.change_during_add = hal.change_during_read = false;
        hal.fail_remove = 0;
        hal.remove_error = hal.destroy_error = noErr;
        CHECK(start().state == State::running);
        cycle(0, hal.cycle);
        CHECK(!std::memcmp(expected.data(), block.data(), block.size()));
        CHECK(!sink.stop().cleanup_pending);
    }

    // Failed setup also needs a way to retry incomplete cleanup.
    hal.start_error = -2;
    hal.destroy_error = -21;
    CHECK(start().cleanup_pending && sink.status().os_status == -2);
    CHECK(hal.cycle && hal.listeners.size() == 1 && hal.restart);
    hal.start_error = hal.destroy_error = noErr;
    CHECK(!sink.stop().cleanup_pending && !hal.cycle);
    CHECK(start().state == State::running && !sink.stop().cleanup_pending);
    // A service reset expires the entire registration set. Even a reused
    // device ID belongs to a new session. Late blocks stay with the old one.
    CHECK(start().state == State::running);
    const auto stale_io = Block_copy(hal.cycle);
    const auto stale_restart = Block_copy(hal.restart);
    const auto stops = hal.stops;
    const auto registered = hal.listeners.size();
    reset_service();
    CHECK(sink.status().state == State::interrupted);
    CHECK(!sink.stop().cleanup_pending && hal.stops == stops + 1 && hal.stale_removals == registered);
    CHECK(start().state == State::running);
    const AudioObjectPropertyAddress restart{kAudioHardwarePropertyServiceRestarted,
                                             kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    stale_restart(1, &restart);
    cycle(0, stale_io);
    CHECK(block == Bytes(block.size()) && sink.status().state == State::running);
    cycle(0, hal.cycle);
    CHECK(!std::memcmp(expected.data(), block.data(), block.size()));

    // An error code alone does not prove a service reset. Keep listening
    // while cleanup is pending so a later reset can retire the stale IOProc.
    hal.destroy_error = kAudioHardwareBadDeviceError;
    CHECK(sink.stop().cleanup_pending && hal.restart);
    reset_service();
    CHECK(!sink.stop().cleanup_pending && hal.stale_removals == registered + 1);

    // Retrying must release the new registrations. Stale removals still
    // report invalid IDs, but the new service has reused both numbers.
    const auto retry_after_reuse = [&] {
        const auto retry = sink.stop();
        CHECK(!hal.cycle && hal.listeners.empty());
        CHECK(retry.cleanup_pending && retry.os_status == kAudioHardwareBadDeviceError);
        CHECK(sink.start(device, stream, handle).state == State::busy);
        hal.device_gone = hal.stream_gone = true;
        CHECK(!sink.stop().cleanup_pending);
    };

    // A queued notice cannot tell which registrations survived the reset.
    // This IOProc was created on the new service and has already started.
    hal.delay_notification = hal.restart_during_create = true;
    CHECK(start().state == State::running && hal.cycle && hal.deferred);
    deliver_restart();
    const auto stop_count = hal.stops;
    hal.destroy_error = kAudioHardwareBadDeviceError;
    const auto first = sink.stop();
    CHECK(first.state == State::interrupted && first.cleanup_pending && first.os_status == hal.destroy_error);
    CHECK(hal.cycle && hal.stops == stop_count + 1);
    cycle(0, hal.cycle);
    CHECK(block == Bytes(block.size()));
    hal.destroy_error = noErr;
    retry_after_reuse();
    CHECK(hal.stops == stop_count + 1);

    // Synchronous restart during creation also leaves a live IOProc.
    hal.delay_notification = false;
    hal.destroy_error = -21;
    CHECK(start().cleanup_pending && hal.cycle && hal.stale_removals);
    hal.restart_during_create = false;
    hal.destroy_error = noErr;
    retry_after_reuse();

    // Reset halfway through listener registration. The previously added
    // listeners are stale, the remaining ones must be removed individually.
    hal.delay_notification = true;
    constexpr AudioObjectPropertySelector selectors[]{kAudioDevicePropertyHogMode, kAudioStreamPropertyVirtualFormat};
    for (const auto selector : selectors) {
        hal.restart_during_add = selector;
        CHECK(start().state == State::running && hal.deferred);
        deliver_restart();
        hal.fail_remove = selector;
        hal.remove_error = selector == kAudioStreamPropertyVirtualFormat ? kAudioHardwareBadObjectError : -22;
        CHECK(sink.stop().cleanup_pending && !hal.cycle && hal.listeners.size() == 1);
        CHECK(hal.listeners.front().address.mSelector == selector);
        hal.fail_remove = hal.restart_during_add = 0;
        retry_after_reuse();
    }
    hal.delay_notification = false;

    // The system listener itself may remain live until explicitly removed.
    CHECK(start().state == State::running);
    notify_restart(hal.restart);
    hal.fail_remove = kAudioHardwarePropertyServiceRestarted;
    hal.remove_error = -23;
    CHECK(sink.stop().cleanup_pending && hal.restart && hal.listeners.size() == 1);
    hal.fail_remove = 0;
    hal.remove_error = noErr;
    CHECK(!sink.stop().cleanup_pending && !hal.restart && hal.listeners.empty());

    // Only the stream has vanished. An invalid-ID error for a registration
    // on the still-live device must leave that registration retryable.
    CHECK(start().state == State::running);
    remove_output(false);
    hal.fail_remove = kAudioDevicePropertyHogMode;
    hal.remove_error = kAudioHardwareBadObjectError;
    auto stopped = sink.stop();
    CHECK(stopped.state == State::interrupted && stopped.cleanup_pending);
    CHECK(!hal.cycle && hal.restart && hal.listeners.size() == 2);
    hal.fail_remove = 0;
    hal.remove_error = noErr;
    CHECK(!sink.stop().cleanup_pending && hal.listeners.empty());

    // A replacement stream or reconnected device can already have
    // the old ID by the time the control thread calls stop.
    for (const bool unplug : {false, true}) {
        CHECK(start().state == State::running);
        remove_output(unplug);
        hal.device_gone = hal.stream_gone = false;
        stopped = sink.stop();
        CHECK(stopped.cleanup_pending && hal.restart);
        CHECK(stopped.os_status == (unplug ? kAudioHardwareBadDeviceError : kAudioHardwareBadStreamError));
        CHECK(sink.start(device, stream, handle).state == State::busy);
        hal.device_gone = unplug;
        hal.stream_gone = true;
        CHECK(!sink.stop().cleanup_pending && hal.listeners.empty());
    }

    CHECK(start().state == State::running);
    cycle(0, hal.cycle);
    remove_output(true);
    CHECK(hal.restart && hal.listeners.size() == 1);
    stopped = sink.stop();
    CHECK(stopped.state == State::interrupted && stopped.submitted_frames == 512);
    CHECK(stopped.os_status == kAudioHardwareBadDeviceError && !stopped.cleanup_pending);
    CHECK(hal.listeners.empty() && !hal.restart);
    CHECK(start().state == State::running);
    cycle(0, hal.cycle);
    CHECK(!std::memcmp(expected.data(), block.data(), block.size()));
    CHECK(!sink.stop().cleanup_pending);
    unplug_recovery(api);
    stop_during_validation(api, handle);

    api.destroy(handle);
    cycle(0, stale_io);
    CHECK(block == Bytes(block.size()));
    Block_release(stale_io);
    Block_release(stale_restart);
    cycle(1, old_cycle);
    Block_release(old_cycle);
    Block_release(old_change);

    negotiated_output(api, OOA_TRANSPORT_AC3, {unit}, hal.physical, 0);
    constexpr AudioFormatID cec3 = 0x63656333, cc_plus = 0x63632b33, cd_plus = 0x63642b33;
    for (const auto id : {cec3, cc_plus, cd_plus})
        negotiated_output(api, OOA_TRANSPORT_AC3,
                          {eac3_fixture::mono_frame(6, false, false).bytes, eac3_fixture::mono_with_joc_oamd()},
                          {192000, id, 0x4c, 24576, 6144, 4, 2, 16, 0}, id == cec3 ? cc_plus : cec3);
    constexpr AudioFormatID mtct = 0x6d746374, mtc_plus = 0x6d74632b;
    for (const auto id : {mtct, mtc_plus})
        negotiated_output(api, OOA_TRANSPORT_TRUEHD_MAT, hdmi_fixture::mat_units(),
                          {768000, id, 0x4c, 61440, 15360, 4, 2, 16, 0}, id == mtct ? mtc_plus : mtct);
    eac3_programmes(api);
}
