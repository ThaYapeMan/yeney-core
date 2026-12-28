// Copyright (c) 2026 Jaap van Vliet
// Original implementation for the YeneY project.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Licensed under the PolyForm Noncommercial License 1.0.0. See LICENSE.
// THIS SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.

#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace yeney {
struct EncodedSpool {
    std::string directory;
    uint64_t bytes = 0;
    std::function<void(uint64_t)> allocate; // shared host quota, actual file high-water bytes
};
struct Format {
    uint32_t rate = 48000;
    unsigned bits = 16, channels = 2;
    bool bigEndian = false;
};
struct Frame {
    int32_t left, right;
};
struct TrackDescriptor {
    uint64_t occurrence = 0;
    uint32_t rate = 0;
    std::optional<uint64_t> sourceFrames;
    unsigned transition = 0, period = 0;
    uint64_t transitionFrames = 0;
    char codec = '?';
};
struct ItemBoundary {
    uint64_t occurrence = 0, next = 0, frame = 0, overlap = 0;
    std::string reason;
};
struct AudibleStart {
    uint64_t occurrence = 0, frame = 0;
    // Speaker-confirmed zero is audible even before a positive PCM clock tick.
    bool confirmed = false;
};
enum class PlaybackState { Playing, Paused, Stopped };
struct AudibleState {
    uint64_t occurrence = 0;
    PlaybackState state = PlaybackState::Playing;
};
// All calls occur on the player's event-loop thread. Positions are cumulative
// stereo frames, including across format changes. stop/flush must not rewind them.
// flush discards in-flight output; callbacks must return promptly. Format describes
// the source PCM; write always receives normalized 32-bit stereo frames.
class Sink {
    std::shared_ptr<const std::function<void()>> progressCallback;

public:
    virtual void setProgressCallback(const std::function<void()> &callback) {
        std::atomic_store(&progressCallback, std::make_shared<const std::function<void()>>(callback));
    }
    // Call after publishing asynchronous playback state or freeing output space.
    void notifyProgress() const {
        if (auto callback = std::atomic_load(&progressCallback); callback && *callback)
            (*callback)();
    }
    // For sinks whose observable clock advances without a thread notification.
    // Zero means that all asynchronous changes are signalled.
    virtual unsigned clockPollMs() const { return 0; }
    // A clocked legacy sink can also expose capacity through that clock.
    virtual bool signalsOutputSpace() const { return true; }
    virtual ~Sink() = default;
    // Queue-only capability. HTTP reads and decode progress never imply audible start.
    // Optional room mode handoff; zero leaves all existing sink behavior intact.
    virtual uint64_t playbackGeneration() const { return 0; }
    virtual void playbackReady(uint64_t) {}
    virtual bool decodeAhead() const { return false; }
    virtual void trackDescriptor(const TrackDescriptor &) {}
    virtual void streamConnected(uint64_t occurrence, uint32_t jiffies) {
        (void)occurrence;
        (void)jiffies;
    }
    virtual void resolvedItemBoundary(const ItemBoundary &) {}
    virtual void coreEvent(const std::string &, uint64_t, uint64_t) {}
    virtual bool takeAudibleStart(AudibleStart &) { return false; }
    // Opt-in remote queue clock/state. Defaults preserve existing stream sinks.
    virtual bool speakerDriven() const { return false; }
    // A renderer can confirm a new row before its clock starts. LMS must
    // see zero throughout that hold so it does not interpolate between ticks.
    virtual bool holdElapsedZero() const { return false; }
    // Optional serialized remote-control owner. Return true only when the host
    // consumes this command. No status acknowledgement is fabricated by core;
    // speaker evidence remains authoritative. s may be consumed for cache reuse.
    // Reserve/release host-owned disk capacity for finite encoded source input.
    // occurrence=0 releases the previous reservation after its FIFO is closed.
    virtual std::optional<EncodedSpool> encodedSpool(uint64_t) { return std::nullopt; }
    virtual bool queueEndRequiresPlayed(uint64_t) const { return false; }
    virtual bool queueItemProduced(uint64_t) const { return true; }
    // A host may finish writing an independent row asynchronously after receiving its PCM.
    virtual bool queueItemSealed(uint64_t id) const { return queueItemProduced(id); }
    virtual bool takeQueueFailure() { return false; }
    virtual bool queueCommand(char, uint32_t) { return false; }
    // One-shot host authorization for an independent queue seek render. Only
    // decodeAhead + speakerDriven may cancel a producer without flushing assets.
    virtual bool takeQueueRefetch() { return false; }
    // Internal path handoff: discard drained playback state without HELO/reconnect.
    virtual bool takePlaybackReset() { return false; }
    // Resume an already received strm s after host selection/readiness. No CLI
    // jump or server resend is needed; only managed queue sinks opt in.
    virtual bool takeQueueStart() { return false; }
    virtual bool takeQueueCachedStart() { return false; }
    virtual bool takeAudibleState(AudibleState &) { return false; }
    virtual std::optional<uint32_t> audibleElapsedMs(uint64_t) const { return std::nullopt; }
    // Queue promise, excluding any retained predecessor prefix. Used only to
    // bound a late outgoing overlap by the actual remaining audible item time.
    virtual std::optional<uint64_t> committedItemFrames(uint64_t) const { return std::nullopt; }
    // A sealed-only host cannot announce an unknown-count item until its
    // outgoing boundary resolves. Its pre-start successor deadline is zero.
    virtual bool awaitingPublication(uint64_t) const { return false; }
    virtual uint32_t conversionRate() const { return 0; }
    virtual bool sourceMayContinue() const { return false; }
    virtual bool queuePrefixProduced(uint64_t id, uint64_t) const { return queueItemProduced(id); }
    virtual uint32_t maxSampleRate() const { return 48000; }
    virtual void trackBoundary(uint64_t frame, const Format &, bool gaplessCandidate) = 0;
    virtual size_t write(const Frame *, size_t frames) = 0;
    // Authoritative per-block DSP provenance. true means gain/envelope/mixing
    // (or a future converter) was applied; normalization alone is lossless.
    // Existing sinks need not use provenance and retain their write callback.
    virtual size_t write(const Frame *pcm, size_t frames, bool processed) {
        (void)processed;
        return write(pcm, frames);
    }
    // Optional paced-play schedule; firstFrame is the cumulative sink coordinate.
    // First source sample of the next write; false for unknown or mixed content.
    virtual void contentPosition(uint64_t, bool) {}
    // Settling amplitudes may differ for warmup output frames after a converted landing.
    virtual void contentPosition(uint64_t frame, bool known, uint64_t) { contentPosition(frame, known); }
    virtual void playTiming(uint64_t, uint64_t, uint32_t) {}
    virtual void syncPause(uint64_t) { pause(); }
    virtual void syncSkip(uint64_t) {}
    virtual void pause() = 0;
    virtual void resume() = 0;
    virtual void stop() = 0;
    virtual void flush() = 0;
    virtual uint64_t audibleFrames() const = 0;
    // Frames which have reached the output device/feeder start point.
    virtual uint64_t startedFrames() const { return audibleFrames(); }
    // Output completion is distinct from its audible clock for remote sinks.
    virtual bool drained(uint64_t submitted) const { return audibleFrames() >= submitted; }
    // Starvation must include downstream output, even when drained() reports
    // feeder completion for a remote device with a coarse audible clock.
    virtual bool outputEmpty(uint64_t submitted) const { return drained(submitted); }
    virtual void volume(uint32_t left, uint32_t right) = 0; // 16.16 gain, no PCM scaling
    virtual void power(bool enabled) = 0;
    virtual void idle() {}          // No PCM available; optional analysis silence notification.
    virtual bool paced() const = 0; // true: core supplies frames at real time
};
} // namespace yeney
