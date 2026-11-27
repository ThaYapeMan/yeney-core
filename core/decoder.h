// Copyright (c) 2026 Jaap van Vliet
// Original implementation for the YeneY project.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Licensed under the PolyForm Noncommercial License 1.0.0. See LICENSE.
// THIS SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.

#pragma once
#include "flac_header.h"
#include "protocol.h"
#include <functional>
#include <memory>
#include <optional>
#include <string>
namespace yeney {
struct DecimationChain;
struct DecoderConfig {
    // Called by a worker when input room, output, format or completion becomes available.
    std::function<void()> notifyProgress;
    uint32_t convertToRate = 0; // opt-in native hi-res conversion, never ordinary stream rooms
    std::shared_ptr<DecimationChain> conversion;
    bool gaplessSource = false, expectSuccessor = false;
    char codec = 'p';
    // Queue-only, called on the decoder worker before the first output frame.
    // Hosts must return within one second; missing metadata keeps sealed output.
    std::function<std::optional<FlacSourceInfo>(std::optional<FlacSourceInfo>)> flacSourceInfo;
    std::function<void(const std::string &)> flacLog;
    // Proven first delivered PCM source frame, supplied by an immutable host
    // transport. A requested seek time or container header alone is not proof.
    std::function<std::optional<uint64_t>()> pcmSourceStart;
    // Exact audio-data count validated against this immutable HTTP response.
    // Missing or inconsistent container metadata keeps EOF publication.
    std::function<std::optional<uint64_t>()> pcmSourceFrames;
    // Optional validated moov payload from this exact immutable input. Queried
    // once before reading ALAC bytes; empty retains ordinary sequential parsing.
    std::function<Bytes()> mp4Metadata;
    // True only for a verified full, finite original MP3 resource at byte zero.
    std::function<bool()> mp3FromStart;
    bool finitePcmContainers = false; // queue-only: stop at validated container payload length
    bool transcoded = false;          // authoritative host/source metadata, never inferred from PCM
    uint8_t size = '1', rate = '4', channels = '2', endian = '1';
    uint32_t maxRate = 48000;
    size_t earlyMediaCap = 256ull * 1024 * 1024;
};
// One worker per track. feed/take/status never wait for input or output; a full
// queue accepts fewer bytes. finish is idempotent; destruction cancels and joins.
class Decoder {
public:
    static constexpr size_t inputCapacity = 65536, outputCapacity = 8192;
    virtual ~Decoder() = default;
    // The stream connection supplies byte credits for these decoders.
    virtual bool hasIndependentEncodedSource() const { return false; }
    virtual bool sourceStart(uint64_t &) const { return false; }
    virtual uint64_t warmupFrames() const { return 0; }
    virtual size_t feed(const uint8_t *, size_t) = 0;
    virtual void finish() = 0;
    virtual size_t take(Frame *, size_t) = 0;
    virtual bool format(Format &) const = 0;
    virtual std::optional<uint64_t> exactFrames() const { return std::nullopt; }
    virtual bool needsSuccessor() const { return false; }
    virtual void successorRequested() {}
    virtual bool processed() const { return false; }
    virtual bool done() const = 0;
    virtual std::string error() const = 0;
    virtual size_t inputBuffered() const = 0;
    virtual size_t outputBuffered() const = 0;
};
std::unique_ptr<Decoder> makeDecoder(const DecoderConfig &);
} // namespace yeney
