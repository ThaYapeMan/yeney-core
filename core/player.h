// Copyright (c) 2026 Jaap van Vliet
// Original implementation for the YeneY project.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Licensed under the PolyForm Noncommercial License 1.0.0. See LICENSE.
// THIS SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.

#pragma once
#include "decoder.h"
#include "protocol.h"
#include <atomic>
#include <functional>
#include <memory>
namespace yeney {
struct Command {
    char letter;
    uint32_t value; // Big-endian field decoded from opcode offset 18.
    bool playing;   // Running, not paused, and frames submitted since stop/flush.
};
struct Config {
    std::string name = "YeneY", server;
    // Empty identity fields preserve the standard HELO capabilities.
    std::string model, modelName, firmware;
    uint16_t port = 3483;
    std::string discoveryAddress = "255.255.255.255";
    std::array<uint8_t, 6> mac{0x02, 0, 0, 0, 0, 1};
    double futurePcmSeconds = 30.0;
    std::function<std::optional<FlacSourceInfo>(uint64_t, std::optional<FlacSourceInfo>)> flacSourceInfo;
    unsigned queueStartupMs = 15000;
    // Managed finite queues delay remote successor admission until near the
    // speaker-confirmed end. No effect on ordinary stream sinks.
    unsigned queueNextDelayMs = 20000;
    // A renderer host may classify failures before authorising STMn.
    bool queueHostFailures = false;
    bool queueRelativeClock = false; // LMS adds its selected seek offset itself
    std::function<bool(uint64_t)> queueRemoteSource;
    std::function<bool()> deferQueueStart; // host mode choice; retain the received request
    std::function<bool(uint64_t)> sourceIsTranscoded;
    // Optional host-provided smart rule; strm itself contains no album identity.
    std::function<bool(uint64_t, uint64_t)> smartSameAlbum;
    size_t transitionMaxFrames = 2 * 1024 * 1024; // per-track window cap
    size_t earlyMediaBytes = 256ull * 1024 * 1024;
    size_t streamBytes = 256 * 1024, outputFrames = 48000 * 8;
    std::function<void(const std::string &)> log;
    // Once after the first complete server message following HELO. Resolved
    // numeric peer address; observer must enqueue work and return immediately.
    std::function<void(const std::string &)> connectionReady;
    // Event-loop callback, before processing every complete strm command.
    // Must not block or call back into Player.
    std::function<void(const Command &)> observeCommand;
    // Network outputs can announce boundaries on submission while keeping
    // elapsed tied exclusively to the sink's audible coordinate.
    bool startOnSubmit = false;
    // Hosts can opt out of sharing filter history and lookahead between tracks.
    bool joinConvertedTracks = true;
    // Optional host codec selection; defaults to makeDecoder.
    std::function<std::unique_ptr<Decoder>(const DecoderConfig &)> decoderFactory;
};
struct LoopStats {
    uint64_t rounds = 0, productiveRounds = 0, timedWaitsWithWork = 0;
    uint64_t socketWakeups = 0, workerWakeups = 0, deadlines = 0, interruptions = 0;
};

class Player {
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    Player(Config, Sink &);
    ~Player();
    // Network operations, discovery, and backoff never block shutdown.
    // Sink callbacks and the optional logger must also remain nonblocking.
    void run(const std::atomic_bool &stop);
    // Arm shutdown notification before run(). After setting the stop flag,
    // notify this descriptor. It is owned by the Player.
    int armStopNotification();
    static void notify(int descriptor) noexcept;
    // Read after run() returns, or on the player's own callback thread.
    LoopStats loopStats() const;
    // Thread-safe; coalesced to at most one extra STMt per 50 ms.
    void requestStatus();
};
} // namespace yeney
