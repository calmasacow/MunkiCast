// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Core Audio output side: monitoring playback (AudioQueue), output device listing, and
// system/browser audio capture through process taps (macOS 14.2+).
#include <lcapture/audio.hpp>

#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <deque>
#include <mutex>
#include <unistd.h>

namespace {
using namespace munkicast::capture;

AudioObjectPropertyAddress address(AudioObjectPropertySelector selector,
                                   AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return {selector, scope, kAudioObjectPropertyElementMain};
}
std::string string_property(AudioObjectID object, AudioObjectPropertySelector selector) {
    CFStringRef value = nullptr;
    UInt32 size = sizeof(value);
    const auto where = address(selector);
    if (AudioObjectGetPropertyData(object, &where, 0, nullptr, &size, &value) != noErr || !value) return {};
    NSString* text = CFBridgingRelease(value);
    return text.UTF8String ? text.UTF8String : "";
}
/// Output-capable hardware devices, excluding the private tap aggregates this process makes.
std::vector<AudioObjectID> output_devices() {
    const auto where = address(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &where, 0, nullptr, &size) != noErr) return {};
    std::vector<AudioObjectID> all(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &where, 0, nullptr, &size, all.data()) != noErr) return {};
    all.resize(size / sizeof(AudioObjectID));
    std::erase_if(all, [](AudioObjectID device) {
        const auto streams = address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
        UInt32 bytes = 0;
        return AudioObjectGetPropertyDataSize(device, &streams, 0, nullptr, &bytes) != noErr || bytes == 0 ||
               string_property(device, kAudioDevicePropertyDeviceUID).starts_with("com.munkicast.tap.");
    });
    return all;
}
AudioObjectID find_output(const std::string& uid) {
    for (const auto device : output_devices())
        if (string_property(device, kAudioDevicePropertyDeviceUID) == uid) return device;
    return kAudioObjectUnknown;
}
AudioObjectID process_object(pid_t pid) {
    AudioObjectID object = kAudioObjectUnknown;
    UInt32 size = sizeof(object);
    const auto where = address(kAudioHardwarePropertyTranslatePIDToProcessObject);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &where, sizeof(pid), &pid, &size, &object);
    return object;
}

/// A private process tap read through a private aggregate device resampled to 48 kHz stereo.
struct Tap {
    AudioObjectID tap = kAudioObjectUnknown, device = kAudioObjectUnknown;
    AudioDeviceIOProcID proc = nullptr;
    AudioCapture::Callback callback;
    ~Tap() {
        if (proc) { AudioDeviceStop(device, proc); AudioDeviceDestroyIOProcID(device, proc); }
        if (device != kAudioObjectUnknown) AudioHardwareDestroyAggregateDevice(device);
        if (tap != kAudioObjectUnknown) AudioHardwareDestroyProcessTap(tap);
    }
};
}

namespace munkicast::capture::detail {
/// `id`: "default" or "" taps every process but this one (the renderer, so its own monitor
/// output never feeds back); "process:<pid>" taps one process and silences it locally (browser
/// sources); otherwise an output device UID, everything but this process playing on it.
std::shared_ptr<void> open_audio_tap(const std::string& id, AudioCapture::Callback callback,
                                     std::string& error) {
    @autoreleasepool {
        CATapDescription* description = nil;
        const AudioObjectID self = process_object(getpid());
        NSArray<NSNumber*>* others = self == kAudioObjectUnknown ? @[] : @[@(self)];
        if (id.empty() || id == "default") {
            description = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:others];
        } else if (id.starts_with("process:")) {
            pid_t pid = 0;
            const char* begin = id.data() + 8;
            const auto parsed = std::from_chars(begin, id.data() + id.size(), pid);
            const AudioObjectID process = parsed.ec == std::errc{} && parsed.ptr == id.data() + id.size() && pid > 0
                                              ? process_object(pid) : kAudioObjectUnknown;
            if (process == kAudioObjectUnknown) { error = "The audio process is not running."; return {}; }
            description = [[CATapDescription alloc] initStereoMixdownOfProcesses:@[@(process)]];
            description.muteBehavior = CATapMuted;
        } else {
            if (find_output(id) == kAudioObjectUnknown) { error = "The selected audio output is disconnected."; return {}; }
            description = [[CATapDescription alloc] initExcludingProcesses:others
                                                             andDeviceUID:@(id.c_str()) withStream:0];
            description.mixdown = YES;
        }
        description.privateTap = YES;
        auto tap = std::make_shared<Tap>();
        tap->callback = std::move(callback);
        if (AudioHardwareCreateProcessTap(description, &tap->tap) != noErr) {
            tap->tap = kAudioObjectUnknown;
            error = "System audio recording permission is required. Allow MunkiCast in System Settings > "
                    "Privacy & Security > Screen & System Audio Recording.";
            return {};
        }
        NSDictionary* aggregate = @{
            @kAudioAggregateDeviceNameKey: @"MunkiCast tap",
            @kAudioAggregateDeviceUIDKey: [@"com.munkicast.tap." stringByAppendingString:NSUUID.UUID.UUIDString],
            @kAudioAggregateDeviceIsPrivateKey: @YES,
            @kAudioAggregateDeviceTapAutoStartKey: @YES,
            @kAudioAggregateDeviceTapListKey: @[@{@kAudioSubTapUIDKey: description.UUID.UUIDString,
                                                  @kAudioSubTapDriftCompensationKey: @YES}]};
        Float64 rate = 48000;
        const auto nominal = address(kAudioDevicePropertyNominalSampleRate);
        Tap* raw = tap.get();
        if (AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)aggregate, &tap->device) != noErr) {
            tap->device = kAudioObjectUnknown;
            error = "Cannot create the system audio capture device.";
            return {};
        }
        if (AudioObjectSetPropertyData(tap->device, &nominal, 0, nullptr, sizeof(rate), &rate) != noErr ||
            AudioDeviceCreateIOProcIDWithBlock(&tap->proc, tap->device, nullptr,
                ^(const AudioTimeStamp*, const AudioBufferList* input, const AudioTimeStamp*, AudioBufferList*,
                  const AudioTimeStamp*) {
                    if (!input || input->mNumberBuffers < 1) return;
                    const auto& buffer = input->mBuffers[0];
                    if (buffer.mNumberChannels == 2 && buffer.mData && buffer.mDataByteSize % (2 * sizeof(float)) == 0)
                        raw->callback({static_cast<const float*>(buffer.mData), buffer.mDataByteSize / sizeof(float)});
                }) != noErr ||
            AudioDeviceStart(tap->device, tap->proc) != noErr) {
            error = "Cannot start system audio capture.";
            return {};
        }
        // ponytail: a tapped output device unplugged mid-capture goes silent rather than
        // reporting; listen for kAudioDevicePropertyDeviceIsAlive if users need the warning.
        return tap;
    }
}
} // namespace munkicast::capture::detail

namespace munkicast::capture {
std::vector<AudioDevice> list_audio_sinks(std::string& error) {
    error.clear();
    std::vector<AudioDevice> result;
    for (const auto device : output_devices())
        result.push_back({string_property(device, kAudioDevicePropertyDeviceUID),
                          string_property(device, kAudioObjectPropertyName), true, {}});
    return result;
}

struct AudioMonitor::State {
    AudioQueueRef queue = nullptr;
    std::mutex mutex;
    std::deque<float> pending;
    ~State() { if (queue) AudioQueueDispose(queue, true); }
};
AudioMonitor::AudioMonitor(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioMonitor::~AudioMonitor() = default;
std::unique_ptr<AudioMonitor> AudioMonitor::open(std::string& error, const std::string& device) {
    error.clear();
    if (device.size() > 1024 || device.find('\0') != std::string::npos) {
        error = "invalid monitoring output identity";
        return {};
    }
    if (!device.empty() && find_output(device) == kAudioObjectUnknown) {
        error = "selected monitoring output unavailable";
        return {};
    }
    auto state = std::make_unique<State>();
    constexpr UInt32 frames = 480;  // 10 ms blocks, three in flight: the Linux 20 ms target.
    AudioStreamBasicDescription format{48000, kAudioFormatLinearPCM,
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0};
    const auto fill = [](void* data, AudioQueueRef queue, AudioQueueBufferRef buffer) {
        auto& self = *static_cast<State*>(data);
        auto* out = static_cast<float*>(buffer->mAudioData);
        {
            std::lock_guard lock(self.mutex);
            const auto count = std::min<std::size_t>(self.pending.size(), frames * 2);
            std::copy_n(self.pending.begin(), count, out);
            std::fill(out + count, out + frames * 2, 0.0f);
            self.pending.erase(self.pending.begin(), self.pending.begin() + static_cast<std::ptrdiff_t>(count));
        }
        buffer->mAudioDataByteSize = frames * 2 * sizeof(float);
        AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
    };
    if (AudioQueueNewOutput(&format, fill, state.get(), nullptr, nullptr, 0, &state->queue) != noErr) {
        state->queue = nullptr;
        error = "cannot open monitor output";
        return {};
    }
    if (!device.empty()) {
        CFStringRef uid = (__bridge CFStringRef)@(device.c_str());
        if (AudioQueueSetProperty(state->queue, kAudioQueueProperty_CurrentDevice, &uid, sizeof(uid)) != noErr) {
            error = "selected monitoring output unavailable";
            return {};
        }
    }
    for (int i = 0; i < 3; ++i) {
        AudioQueueBufferRef buffer = nullptr;
        if (AudioQueueAllocateBuffer(state->queue, frames * 2 * sizeof(float), &buffer) != noErr) {
            error = "cannot open monitor output";
            return {};
        }
        fill(state.get(), state->queue, buffer);
    }
    if (AudioQueueStart(state->queue, nullptr) != noErr) {
        error = "cannot open monitor output";
        return {};
    }
    return std::unique_ptr<AudioMonitor>(new AudioMonitor(std::move(state)));
}
void AudioMonitor::write(std::span<const float> samples) {
    std::lock_guard lock(state_->mutex);
    for (float sample : samples)
        state_->pending.push_back(std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0);
    while (state_->pending.size() > 9600) state_->pending.pop_front();
}

// Browser sources tap their own process instead of a private sink (see munkicast-source).
struct AudioSink::State {};
AudioSink::AudioSink(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioSink::~AudioSink() = default;
std::unique_ptr<AudioSink> AudioSink::open(const std::string&, std::string& error) {
    error = "Private audio sinks are not used on macOS.";
    return {};
}
} // namespace munkicast::capture
