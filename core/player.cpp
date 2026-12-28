// Copyright (c) 2026 Jaap van Vliet
// Original implementation for the YeneY project.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Licensed under the PolyForm Noncommercial License 1.0.0. See LICENSE.
// THIS SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.

#include "player.h"
#include "decimating_decoder.h"
#include "decoder.h"
#include "encoded_input.h"
#include "icy.h"
#include "play_clock.h"
#include "playback_state.h"
#include "transitions.h"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <map>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

namespace yeney {
namespace {
struct Socket {
    int fd = -1;
    ~Socket() { reset(); }
    void reset(int next = -1) {
        if (fd >= 0)
            ::close(fd);
        fd = next;
    }
};
struct Notification {
    Socket socket;
    Notification() {
        socket.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
        if (socket.fd < 0)
            throw std::runtime_error("eventfd");
    }
    void drain() const {
        uint64_t value;
        while (::read(socket.fd, &value, sizeof(value)) < 0 && errno == EINTR) {
        }
    }
};
bool writable(int fd) {
    pollfd p{fd, POLLOUT, 0};
    return ::poll(&p, 1, 0) > 0;
}
void nonblock(int fd) {
    if (::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0)
        throw std::runtime_error("fcntl");
}
sockaddr_in address(const std::string &host, uint16_t port) {
    sockaddr_in numeric{};
    numeric.sin_family = AF_INET;
    numeric.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &numeric.sin_addr) == 1)
        return numeric;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &result))
        throw std::runtime_error("cannot resolve server: " + host);
    sockaddr_in addr = *reinterpret_cast<sockaddr_in *>(result->ai_addr);
    ::freeaddrinfo(result);
    addr.sin_port = htons(port);
    return addr;
}
void connectSocket(Socket &sock, const sockaddr_in &addr) {
    sock.reset(::socket(AF_INET, SOCK_STREAM, 0));
    if (sock.fd < 0)
        throw std::runtime_error("socket");
    nonblock(sock.fd);
    int yes = 1;
    ::setsockopt(sock.fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    if (::connect(sock.fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) < 0 &&
        errno != EINPROGRESS)
        throw std::runtime_error("connect");
}
bool connected(int fd) {
    int err = 0;
    socklen_t n = sizeof(err);
    return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n) == 0 && !err;
}
bool sendBytes(int fd, Bytes &bytes) {
    if (bytes.empty())
        return true;
    ssize_t n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (n > 0)
        bytes.erase(bytes.begin(), bytes.begin() + n);
    else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return false;
    return true;
}
} // namespace
struct Player::Impl {
    using QueueMode = detail::QueueMode;
    using Track = detail::PlaybackTrack;
    using Overlap = detail::Overlap;
    std::atomic_bool statusRequested{false};
    uint32_t nextRequestedStat = 0;
    Config cfg;
    std::shared_ptr<DecimationChain> conversion = std::make_shared<DecimationChain>();
    Sink &sink;
    Socket control, http, discovery;
    std::shared_ptr<Notification> notification = std::make_shared<Notification>();
    bool notifiedStop = false;
    bool progressed = false, outputBlocked = false;
    std::shared_ptr<std::atomic_bool> sinkProgress = std::make_shared<std::atomic_bool>(false);
    LoopStats stats;
    std::function<void()> notifier() const {
        return [weak = std::weak_ptr<Notification>(notification)] {
            if (const auto wakeup = weak.lock())
                Player::notify(wakeup->socket.fd);
        };
    }
    sockaddr_in server{};
    struct Resolution {
        std::atomic_bool ready{false};
        sockaddr_in addr{};
        std::string error;
    };
    std::shared_ptr<Resolution> resolution;
    ServerParser parser;
    Bytes outbound, request;
    std::unordered_set<uint32_t> connectedReadings;
    EncodedInput input;
    Icy icy;
    Bytes pendingBody;
    Overlap overlap;
    size_t reservedWindow = 0;
    size_t outputCapacity() const {
        if (auto capacity = queue.outputCapacity())
            return *capacity;
        return cfg.outputFrames + reservedWindow * 2;
    }
    std::deque<std::shared_ptr<Track>> output, boundaries;
    std::shared_ptr<Track> fetching, audible;
    size_t queued = 0;
    uint64_t submitted = 0;
    bool paused = false, playing = false, userPaused = false, ended = true;
    uint32_t wake = 0;
    double credit = 0;
    uint64_t received = 0, skip = 0, bodyReceived = 0;
    bool cachedRun = false;
    uint64_t contentLength = std::numeric_limits<uint64_t>::max();
    std::string headers;
    bool connectionObserved = false;
    bool controlConnecting = false, httpConnecting = false, haveHeaders = false, everConnected = false;
    bool submittedSinceFlush = false;
    bool underrun = false, power = true;
    uint32_t lastTick = 0, lastStat = 0, nextConnect = 0, connectDeadline = 0, httpDeadline = 0,
             nextDiscovery = 0;
    unsigned backoff = 100;
    static constexpr uint32_t pacedOutputMs = 2;
    uint32_t nextPacedOutput = 0;
    QueueMode queue;
    explicit Impl(Config c, Sink &s)
        : cfg(std::move(c)), sink(s), input(cfg.streamBytes),
          queue(cfg, sink,
                {reservedWindow, overlap, output, boundaries, fetching, audible, queued, submitted, paused,
                 playing, userPaused, ended, wake, credit},
                {[this](const auto &s) { log(s); }, [this](const auto &s) { stat(s); },
                 [this] { clear(true); }, [this] { return reportConnected(); }}) {
        if (cfg.streamBytes < 8 || cfg.outputFrames < 256 || cfg.streamBytes > UINT32_MAX ||
            cfg.outputFrames > UINT32_MAX / 8 - Decoder::outputCapacity ||
            cfg.transitionMaxFrames > (UINT32_MAX / 8 - cfg.outputFrames - Decoder::outputCapacity) / 2)
            throw std::invalid_argument("buffer size outside supported range");
        queue.validate();
        submitted = sink.audibleFrames();
        sink.setProgressCallback([changed = sinkProgress, signal = notifier()] {
            changed->store(true);
            signal();
        });
    }
    void log(const std::string &s) {
        if (cfg.log)
            cfg.log(s);
    }
    void send(const std::string &op, const Bytes &b) {
        auto bytes = packet(op, b);
        outbound.insert(outbound.end(), bytes.begin(), bytes.end());
        log(op);
    }
    uint32_t elapsed() const {
        if (!audible)
            return 0;
        if (auto elapsed = queue.elapsed())
            return *elapsed;
        return trackElapsedMs(sink.audibleFrames(), audible->first, audible->end, audible->skipped,
                              audible->format.rate);
    }
    // LMS interpolates only after a nonzero report. A held queue start
    // needs a real zero until the speaker releases its clock.
    bool seedInterpolation(const std::string &event) const {
        if (!playing || paused || !audible || (event != "STMs" && event != "STMt"))
            return false;
        if (queue.remoteClock())
            return !sink.holdElapsedZero();
        return cfg.startOnSubmit && audible->gapless;
    }
    uint32_t stat(const std::string &event, uint32_t stamp = 0,
                  std::optional<uint32_t> reading = std::nullopt) {
        Status s;
        s.streamSize = input.capacity() + Decoder::inputCapacity;
        s.streamFull = input.size();
        if (fetching && fetching->decoder)
            s.streamFull += fetching->decoder->inputBuffered();
        s.received = received;
        s.jiffies = reading ? *reading : jiffies();
        s.outputSize = (outputCapacity() + Decoder::outputCapacity) * sizeof(Frame);
        s.outputFull = queued * sizeof(Frame);
        if (fetching && fetching->decoder)
            s.outputFull += fetching->decoder->outputBuffered() * sizeof(Frame);
        s.elapsed = elapsed();
        if (!s.elapsed && seedInterpolation(event))
            s.elapsed = 1;
        auto b = statusPacket(event, s, stamp);
        outbound.insert(outbound.end(), b.begin(), b.end());
        log(event + " jiffies=" + std::to_string(s.jiffies) + " elapsed_ms=" + std::to_string(s.elapsed));
        return s.jiffies;
    }
    uint32_t reportConnected() {
        using Clock = std::chrono::steady_clock;
        using Milliseconds = std::chrono::milliseconds;
        for (;;) {
            const auto tick = std::chrono::time_point_cast<Milliseconds>(Clock::now());
            const auto reading = uint32_t(tick.time_since_epoch().count());
            if (connectedReadings.insert(reading).second)
                return stat("STMc", 0, reading);
            std::this_thread::sleep_until(tick + Milliseconds(1));
        }
    }
    void stopStream() {
        http.reset();
        httpConnecting = false;
        input.clear();
        sink.encodedSpool(0);
        request.clear();
    }
    void clear(bool stop) {
        outputBlocked = false;
        submittedSinceFlush = false;
        stopStream();
        fetching.reset();
        output.clear();
        overlap = {};
        reservedWindow = 0;
        boundaries.clear();
        queue.reset();
        conversion->reset();
        queued = 0;
        skip = 0;
        credit = 0;
        sink.flush();
        if (stop) {
            sink.stop();
            audible.reset();
        }
        submitted = sink.audibleFrames();
        playing = false;
        paused = false;
        userPaused = false;
        wake = 0;
        ended = true;
    }
    void cancelOverlap() {
        if (!overlap.old)
            return;
        auto old = overlap.old;
        queued -= old->output.size();
        output.erase(std::remove(output.begin(), output.end(), old), output.end());
        overlap = {};
    }
    void flushStreaming() {
        outputBlocked = false;
        submittedSinceFlush = false;
        stopStream();
        cancelOverlap();
        std::shared_ptr<Track> retained;
        for (auto it = output.begin(); it != output.end();) {
            auto t = *it;
            if (t->boundary) {
                t->eof = t->decoded = true;
                t->decoder.reset();
                retained = t;
                ++it;
            } else {
                queued -= t->output.size();
                it = output.erase(it);
            }
        }
        fetching = retained;
        if (!retained) {
            if (audible && sink.audibleFrames() < submitted)
                fetching = audible;
            else {
                playing = false;
                ended = true;
            }
        }
        stat("STMf");
    }
    void disconnect() {
        control.reset();
        controlConnecting = false;
        connectionObserved = false;
        resolution.reset();
        outbound.clear();
        connectedReadings.clear();
        parser = ServerParser{};
        clear(true);
        nextConnect = jiffies() + backoff;
        log("reconnect backoff_ms=" + std::to_string(backoff));
        backoff = std::min(backoff * 2, 5000u);
    }
    void failStream(const std::string &why, uint8_t reason = 1) {
        bool connectedStream = http.fd >= 0;
        log("stream error: " + why);
        queue.streamFault(why);
        stopStream();
        if (fetching) {
            queue.markFailed(*fetching);
            fetching->eof = true;
            fetching->decoded = true;
            fetching->decoder.reset();
        }
        if (!queue.deferFault() && (!queue.defersDecoderErrors() || !received) &&
            !(cfg.queueHostFailures && sink.decodeAhead()))
            stat("STMn");
        if (connectedStream)
            send("DSCO", Bytes{reason});
    }
    void discover(uint32_t now) {
        if (discovery.fd < 0) {
            discovery.reset(::socket(AF_INET, SOCK_DGRAM, 0));
            if (discovery.fd < 0)
                return;
            nonblock(discovery.fd);
            int yes = 1;
            ::setsockopt(discovery.fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
        }
        if (due(now, nextDiscovery)) {
            const uint8_t query[] = {'e', 'N', 'A', 'M', 'E', 0,   'J', 'S', 'O', 'N', 0,
                                     'U', 'U', 'I', 'D', 0,   'V', 'E', 'R', 'S', 0};
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(3483);
            ::inet_pton(AF_INET, cfg.discoveryAddress.c_str(), &to.sin_addr);
            ::sendto(discovery.fd, query, sizeof(query), 0, reinterpret_cast<sockaddr *>(&to), sizeof(to));
            // Loopback also makes discovery usable in isolated localhost networks.
            if (cfg.discoveryAddress != "127.0.0.1") {
                to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                ::sendto(discovery.fd, query, sizeof(query), 0, reinterpret_cast<sockaddr *>(&to),
                         sizeof(to));
            }
            nextDiscovery = now + 1000;
            log("discovery");
        }
        uint8_t b[2048];
        sockaddr_in from{};
        socklen_t n = sizeof(from);
        ssize_t got = ::recvfrom(discovery.fd, b, sizeof(b), 0, reinterpret_cast<sockaddr *>(&from), &n);
        if (got > 0 && discoveryReply(b, got)) {
            cfg.server = inet_ntoa(from.sin_addr);
            discovery.reset();
            log("discovered " + cfg.server);
        }
    }
    void controlStep(uint32_t now) {
        if (cfg.server.empty()) {
            discover(now);
            return;
        }
        if (control.fd < 0) {
            if (!due(now, nextConnect))
                return;
            try {
                sockaddr_in numeric{};
                if (::inet_pton(AF_INET, cfg.server.c_str(), &numeric.sin_addr) == 1) {
                    server = address(cfg.server, cfg.port);
                } else {
                    if (!resolution) {
                        resolution = std::make_shared<Resolution>();
                        auto result = resolution;
                        auto host = cfg.server;
                        auto port = cfg.port;
                        // A detached resolver owns only its result. Neither player
                        // shutdown nor a server switch waits for system DNS timeouts.
                        std::thread([result, host, port, signal = notifier()] {
                            try {
                                result->addr = address(host, port);
                            } catch (const std::exception &e) {
                                result->error = e.what();
                            }
                            result->ready.store(true, std::memory_order_release);
                            signal();
                        }).detach();
                        return;
                    }
                    if (!resolution->ready.load(std::memory_order_acquire))
                        return;
                    if (!resolution->error.empty())
                        throw std::runtime_error(resolution->error);
                    server = resolution->addr;
                    resolution.reset();
                }
                connectSocket(control, server);
                controlConnecting = true;
                connectDeadline = now + 3000;
            } catch (const std::exception &e) {
                log("error: " + std::string(e.what()));
                disconnect();
            }
            return;
        }
        if (controlConnecting) {
            if (due(now, connectDeadline)) {
                disconnect();
                return;
            }
            if (!writable(control.fd))
                return;
            if (!connected(control.fd)) {
                disconnect();
                return;
            }
            controlConnecting = false;
            auto b = hello(cfg.mac, everConnected, received, sink.maxSampleRate(), cfg.model, cfg.modelName,
                           cfg.firmware);
            outbound.insert(outbound.end(), b.begin(), b.end());
            log("HELO reconnect=" + std::to_string(everConnected));
            everConnected = true;
            // Reset backoff only after a stable connection, not a fast disconnect loop.
            connectDeadline = now + 5000;
        } else if (due(now, connectDeadline))
            backoff = 100;
        if (!sendBytes(control.fd, outbound)) {
            disconnect();
            return;
        }
        uint8_t b[8192];
        ssize_t got = ::recv(control.fd, b, sizeof(b), 0);
        if (got == 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            disconnect();
            return;
        }
        if (got > 0) {
            try {
                for (auto &msg : parser.feed(b, got)) {
                    if (!connectionObserved) {
                        connectionObserved = true;
                        if (cfg.connectionReady) {
                            try {
                                cfg.connectionReady(inet_ntoa(server.sin_addr));
                            } catch (...) {
                                log("connection observer failed");
                            }
                        }
                    }
                    command(msg);
                    if (control.fd < 0)
                        break;
                }
            } catch (const std::exception &e) {
                log("error: " + std::string(e.what()));
                disconnect();
            }
        }
    }
    void format(Track &t, const uint8_t *p) {
        if (t.decoder)
            throw std::runtime_error("duplicate codec configuration");
        DecoderConfig c;
        c.codec = p[0];
        queue.configureDecoder(t, c);
        c.size = p[1];
        c.rate = p[2];
        c.channels = p[3];
        c.endian = p[4];
        c.maxRate = sink.maxSampleRate();
        c.convertToRate = sink.conversionRate();
        if (cfg.joinConvertedTracks) {
            c.conversion = conversion;
            c.gaplessSource = t.gapless && t.transition == 0;
            c.expectSuccessor = sink.sourceMayContinue() && t.transition == 0;
        }
        if (c.convertToRate && !c.flacLog)
            c.flacLog = [this](const auto &line) { log(line); };
        c.earlyMediaCap = cfg.earlyMediaBytes;
        c.notifyProgress = notifier();
        t.decoder = cfg.decoderFactory ? cfg.decoderFactory(c) : makeDecoder(c);
        if (!t.decoder)
            throw std::runtime_error("decoder factory returned no decoder");
    }
    void command(const Bytes &b) {
        const std::string op(b.begin(), b.begin() + 4);
        size_t n = b.size();
        if (op == "strm") {
            if (n < 28)
                throw std::runtime_error("short strm");
            uint32_t value = be32(b.data() + 18);
            if (b[4] == 's')
                queue.receivedStartCommand(b);
            queue.commandObserved(char(b[4]));
            if (b[4] == 's' && cfg.deferQueueStart && queue.repeatedStart(b))
                return;
            if (cfg.observeCommand)
                cfg.observeCommand({char(b[4]), value, playing && !paused && submittedSinceFlush});
            if (b[4] == 's' && queue.deferStart())
                return;
            if (queue.remoteCommand(char(b[4]), value))
                return;
            switch (b[4]) {
            case 't':
                stat("STMt", value);
                break;
            case 'q':
                clear(true);
                stat("STMf");
                break;
            case 'f':
                if (!queue.flush())
                    flushStreaming();
                break;
            case 'p':
                if (value)
                    sink.syncPause(uint64_t(value) * 1000000);
                else
                    sink.pause();
                paused = true;
                userPaused = !value;
                wake = value ? jiffies() + value : 0;
                credit = 0;
                if (!value)
                    stat("STMp");
                break;
            case 'u':
                userPaused = false;
                wake = value;
                paused = value && !due(jiffies(), value);
                playing = true;
                credit = 0;
                if (!paused) {
                    wake = 0;
                    outputBlocked = false;
                    sink.resume();
                }
                stat("STMr");
                break;
            case 'a':
                cancelOverlap();
                {
                    const uint64_t frames = uint64_t(value) * (audible ? audible->format.rate : 48000) / 1000;
                    sink.syncSkip(frames);
                    skip += frames;
                }
                break;
            case 's':
                if (!cfg.deferQueueStart && queue.repeatedStart(b))
                    break;
                start(b);
                break;
            default:
                log("unknown strm command");
            }
        } else if (op == "setd" && n >= 5 && b[4] == 0) {
            if (n > 5) {
                auto end = std::find(b.begin() + 5, b.end(), 0);
                cfg.name.assign(b.begin() + 5, end);
            }
            Bytes name{0};
            name.insert(name.end(), cfg.name.begin(), cfg.name.end());
            name.push_back(0);
            send("SETD", name);
        } else if (op == "audg" && n >= 22) {
            sink.volume(b[12] ? be32(b.data() + 14) : 65536, b[12] ? be32(b.data() + 18) : 65536);
            log("audg");
        } else if (op == "aude" && n >= 6) {
            power = b[4] || b[5];
            sink.power(power);
            log("aude");
        } else if (op == "cont" && n >= 9 && fetching) {
            if (cachedRun)
                return;
            icy = Icy(be32(b.data() + 4));
            if (fetching->autostart >= 2)
                fetching->autostart -= 2;
            if (haveHeaders && http.fd >= 0 && !pendingBody.empty()) {
                httpBody(pendingBody.data(), pendingBody.size());
                pendingBody.clear();
            }
        } else if (op == "codc" && n >= 9 && fetching) {
            if (cachedRun)
                return;
            try {
                format(*fetching, b.data() + 4);
            } catch (const std::exception &e) {
                failStream(e.what());
            }
        } else if (op == "serv" && n >= 8) {
            in_addr addr{};
            std::memcpy(&addr.s_addr, b.data() + 4, 4);
            cfg.server = inet_ntoa(addr);
            cfg.port = 3483;
            log("serv " + cfg.server);
            disconnect();
            nextConnect = jiffies();
        }
    }
    void start(const Bytes &b) {
        cachedRun = false;
        bool gapless = fetching &&
                       (fetching->decoded || (fetching->decoder && fetching->decoder->needsSuccessor())) &&
                       !ended;
        if (!queue.beforeStart() && fetching && !fetching->decoded)
            clear(true);
        stopStream();
        received = 0;
        bodyReceived = 0;
        contentLength = std::numeric_limits<uint64_t>::max();
        headers.clear();
        haveHeaders = false;
        icy = Icy();
        pendingBody.clear();
        const bool acknowledged = queue.resumedStartAck();
        if (!acknowledged)
            stat("STMf");
        fetching = std::make_shared<Track>();
        auto &t = *fetching;
        queue.startTrack(t);
        t.gapless = gapless;
        t.autostart = b[5] - '0';
        t.threshold = std::min(size_t(b[11]) * 1024, input.capacity());
        t.outputThreshold = b[16];
        t.replayGain = be32(b.data() + 18);
        t.transition = b[14] - '0';
        t.period = b[13];
        queue.trackIntent(t, char(b[6]));
        ended = false;
        underrun = false;
        output.push_back(fetching);
        // STMc must precede even decoder failure: LMS ignores status before it.
        if (!acknowledged)
            sink.streamConnected(t.descriptor.occurrence, reportConnected());
        else
            queue.bindConnected(t.descriptor.occurrence);
        try {
            if (auto spool = sink.encodedSpool(t.descriptor.occurrence)) {
                input.spool(spool->directory, spool->bytes, spool->allocate);
                log("queue encoded spool capacity_bytes=" + std::to_string(spool->bytes));
            }
            t.threshold = std::min(size_t(b[11]) * 1024, input.capacity());
            if (t.transition > 4)
                throw std::invalid_argument("unsupported transition type");
            log("track gain=" + std::to_string(t.replayGain) + " transition=" + std::to_string(t.transition) +
                " period=" + std::to_string(t.period));
            if (t.autostart < 0 || t.autostart > 3)
                throw std::invalid_argument("autostart");
            if (b[6] != '?')
                format(t, b.data() + 6);
            else if (t.autostart < 2)
                throw std::invalid_argument("unknown codec requires cont/codc");
            if (b[15] & 0x20)
                throw std::invalid_argument("TLS not advertised");
            sockaddr_in addr = server;
            addr.sin_port = htons(be16(b.data() + 22));
            if (be32(b.data() + 24))
                std::memcpy(&addr.sin_addr.s_addr, b.data() + 24, 4);
            request.assign(b.begin() + 28, b.end());
            connectSocket(http, addr);
            httpConnecting = true;
            httpDeadline = jiffies() + 5000;
        } catch (const std::exception &e) {
            failStream(e.what());
        }
    }
    void startCached(const Bytes &b) {
        queue.beforeStart();
        stopStream();
        cachedRun = true;
        received = bodyReceived = 0;
        contentLength = std::numeric_limits<uint64_t>::max();
        headers.clear();
        haveHeaders = false;
        icy = Icy();
        pendingBody.clear();
        sockaddr_in addr = server;
        addr.sin_port = htons(be16(b.data() + 22));
        if (be32(b.data() + 24))
            std::memcpy(&addr.sin_addr.s_addr, b.data() + 24, 4);
        request.assign(b.begin() + 28, b.end());
        try {
            connectSocket(http, addr);
            httpConnecting = true;
            httpDeadline = jiffies() + 5000;
        } catch (const std::exception &e) {
            failStream(e.what());
        }
    }
    bool waitingForCont() const { return haveHeaders && !cachedRun && fetching && fetching->autostart >= 2; }
    void eof() {
        if (icy.incomplete()) {
            failStream("truncated ICY metadata");
            return;
        }
        http.reset();
        httpConnecting = false;
        if (fetching && !cachedRun)
            fetching->eof = true;
        send("DSCO", Bytes{0});
    }
    void httpStep(uint32_t now) {
        if (http.fd < 0 || waitingForCont())
            return;
        if (httpConnecting) {
            if (due(now, httpDeadline)) {
                failStream("HTTP connect timeout", 4);
                return;
            }
            if (!writable(http.fd))
                return;
            if (!connected(http.fd)) {
                failStream("HTTP connect", 3);
                return;
            }
            httpConnecting = false;
            stat("STMe");
        }
        if (!sendBytes(http.fd, request)) {
            failStream("HTTP request");
            return;
        }
        if (!request.empty())
            return;
        uint8_t b[8192];
        size_t room = haveHeaders ? input.free() : std::min(input.capacity(), sizeof(b));
        if (!room) {
            if (input.diskBacked() && paused)
                failStream("encoded spool quota exhausted while paused");
            return;
        }
        ssize_t n = ::recv(http.fd, b, std::min(room, sizeof(b)), 0);
        if (n == 0) {
            const bool truncated = !haveHeaders || (bodyReceived < contentLength &&
                                                    contentLength != std::numeric_limits<uint64_t>::max());
            // A source-bound decoder still has its own HTTP input and EOF.
            // An error DSCO for this auxiliary stream can fail the newer LMS
            // selection before its q+s reaches the player.
            const bool independentSource =
                fetching && fetching->decoder && fetching->decoder->hasIndependentEncodedSource();
            if (truncated && !independentSource)
                failStream("truncated HTTP response");
            else
                eof();
            return;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                failStream("HTTP read", 2);
            else if (icy.incomplete() && due(now, httpDeadline))
                failStream("ICY metadata timeout");
            return;
        }
        progressed = true;
        size_t offset = 0;
        if (!haveHeaders) {
            // Consume bytewise so the remaining body never exceeds available ring space.
            while (offset < size_t(n) && !haveHeaders) {
                headers.push_back(char(b[offset++]));
                if (headers.size() > 65536) {
                    failStream("HTTP headers too large");
                    return;
                }
                if (headers.size() >= 4 && headers.compare(headers.size() - 4, 4, "\r\n\r\n") == 0)
                    haveHeaders = true;
            }
            if (!haveHeaders)
                return;
            stat("STMh");
            send("RESP", Bytes(headers.begin(), headers.end()));
            std::string lower = headers;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (lower.rfind("http/1.", 0) != 0 || lower.size() < 12 || lower[9] != '2') {
                failStream("HTTP status");
                return;
            }
            if (lower.find("transfer-encoding:") != std::string::npos) {
                failStream("HTTP transfer encoding unsupported");
                return;
            }
            auto pos = lower.find("\r\ncontent-length:");
            if (pos != std::string::npos) {
                try {
                    contentLength = std::stoull(lower.substr(pos + 17));
                } catch (...) {
                    failStream("invalid Content-Length");
                    return;
                }
            }
            if (cachedRun)
                queue.cachedConnected();
        }
        httpBody(b + offset, size_t(n) - offset);
    }
    void httpBody(uint8_t *data, size_t size) {
        size_t amount = std::min<uint64_t>(size, contentLength - bodyReceived);
        // RESP and the start of the body may arrive in the same read.
        if (waitingForCont() && amount) {
            pendingBody.assign(data, data + amount);
            return;
        }
        // Header reads are capped by ring capacity, leaving room for body bytes.
        if (amount > input.free()) {
            failStream("HTTP body exceeded input capacity");
            return;
        }
        bodyReceived += amount;
        if (!cachedRun) {
            try {
                amount = icy.strip(data, amount, [this](const Bytes &block) { send("META", block); });
                if (icy.incomplete())
                    httpDeadline = jiffies() + 15000;
                input.push(data, amount);
            } catch (const std::exception &e) {
                failStream(e.what());
                return;
            }
        }
        received += amount;
        if (bodyReceived == contentLength)
            eof();
    }
    void convertedTails() {
        for (const auto &old : output) {
            if (old == fetching || old->decoded || !old->decoder || !old->decoder->processed())
                continue;
            Frame frames[1024];
            const auto room = outputCapacity() - queued;
            auto count = old->decoder->take(frames, std::min(size_t(1024), room));
            old->output.insert(old->output.end(), frames, frames + count);
            progressed |= count != 0;
            old->produced += count;
            queued += count;
            if (!old->decoder->error().empty())
                throw std::runtime_error(old->decoder->error());
            if (old->decoder->done()) {
                old->decoded = true;
                queue.decoded(*old);
                progressed = true;
                break;
            }
            if (count)
                break;
        }
    }
    void decode() {
        if (sink.conversionRate())
            convertedTails();
        if (cachedRun || !fetching || fetching->decoded || !haveHeaders)
            return;
        auto &t = *fetching;
        if (t.autostart >= 2 || !t.decoder)
            return;
        try {
            if (!t.ready) {
                if (input.size() < t.threshold && !t.eof)
                    return;
                t.ready = true;
            }
            uint8_t bytes[8192];
            size_t n = std::min(input.size(), sizeof(bytes));
            for (size_t i = 0; i < n; ++i)
                bytes[i] = input.at(i);
            if (n) {
                const auto fed = t.decoder->feed(bytes, n);
                progressed |= fed != 0;
                input.discard(fed);
            }
            if (t.eof && !input.size() && !t.decoderFinished) {
                t.decoder->finish();
                t.decoderFinished = true;
            }
            std::string error = t.decoder->error();
            if (!error.empty() && !queue.defersDecoderErrors())
                throw std::runtime_error(error);
            if (!t.decoder->format(t.format)) {
                if (!error.empty() && t.decoder->done())
                    throw std::runtime_error(error);
                return;
            }
            if (t.transition && t.period) {
                uint64_t frames = uint64_t(t.format.rate) * t.period;
                if (t.transition == 4)
                    frames /= 2;
                t.window = std::min<uint64_t>(frames, cfg.transitionMaxFrames);
                reservedWindow = std::max(reservedWindow, size_t(t.window));
            }
            queue.describe(t);
            t.contentKnown = t.decoder->sourceStart(t.contentStart);
            t.contentWarmup = t.decoder->warmupFrames();
            Frame frames[1024];
            size_t room = outputCapacity() - queued;
            room = queue.decodeRoom(t, room);
            size_t count = t.decoder->take(frames, std::min(size_t(1024), room));
            if (count && !t.produced && sink.decodeAhead() && cfg.log)
                cfg.log("queue decode occurrence=" + std::to_string(t.descriptor.occurrence) +
                        " first audio");
            progressed |= count != 0;
            t.produced += count;
            t.output.insert(t.output.end(), frames, frames + count);
            queued += count;
            size_t target = std::min(cfg.outputFrames, size_t(t.outputThreshold) * t.format.rate / 10);
            // The native source may finish before the SlimProto HTTP body.
            // Keep draining that body and send DSCO before sealing the item
            // or reporting completion to LMS.
            const bool streamClosed =
                !t.decoder->hasIndependentEncodedSource() || (t.eof && outbound.empty());
            const bool complete = queue.decodeComplete(t, error) && streamClosed;
            if (t.autostart == 0 && (t.output.size() >= target || complete)) {
                stat("STMl");
                t.autostart = -1;
            }
            if (t.autostart == 1 && (t.output.size() >= target || complete)) {
                if (!userPaused && !wake) {
                    playing = true;
                    paused = false;
                    outputBlocked = false;
                    sink.resume();
                }
                t.autostart = -1;
            }
            if (t.decoder->needsSuccessor())
                queue.reportDecoded(t);
            if (complete) {
                t.decoded = true;
                queue.decoded(t);
                if (t.transition == 3 || t.transition == 4) {
                    t.outLength = std::min<uint64_t>(t.window, t.output.size());
                    t.outStart = t.played + t.output.size() - t.outLength;
                }
                queue.reportDecoded(t);
            }
        } catch (const std::exception &e) {
            failStream(e.what());
        }
    }
    void audibleEvents() {
        if (queue.audibleEvents())
            return;
        uint64_t position = cfg.startOnSubmit ? sink.startedFrames() : sink.audibleFrames();
        while (!boundaries.empty() && position > boundaries.front()->first) {
            audible = boundaries.front();
            boundaries.pop_front();
            stat("STMs");
        }
    }
    void boundary(const std::shared_ptr<Track> &t) {
        if (t->boundary)
            return;
        // A queued successor is only gapless when its PCM rate is unchanged.
        const auto previous = boundaries.empty() ? audible : boundaries.back();
        if (previous && previous->format.rate != t->format.rate)
            t->gapless = false;
        queue.beforeBoundary(t);
        t->first = submitted;
        t->boundary = true;
        sink.trackBoundary(submitted, t->format, t->gapless);
        boundaries.push_back(t);
        queue.afterBoundary(t);
        log("boundary frame=" + std::to_string(submitted) + " rate=" + std::to_string(t->format.rate) +
            " gapless=" + std::to_string(t->gapless) + " jiffies=" + std::to_string(jiffies()));
    }
    uint32_t envelope(const Track &t, uint64_t frame) const {
        if (t.outLength && frame >= t.outStart)
            return rampGain(frame - t.outStart, t.outLength, false);
        if (t.transition == 2 || t.transition == 4) {
            auto length = t.decoded ? std::min(t.window, t.produced) : t.window;
            return rampGain(frame, length, true);
        }
        return 65536;
    }
    uint64_t crossWindow(const Track &t) const {
        return t.decoded ? std::min<uint64_t>(t.window, t.output.size()) : t.window;
    }
    bool prepareOverlap(const std::shared_ptr<Track> &old) {
        if (overlap.old || output.size() < 2 || !old->decoded)
            return true;
        auto next = output[1];
        if (queue.waitOverlapHeader(*old, *next))
            return false;
        if (!next->ready || !next->decoder || !next->decoder->format(next->format))
            return true;
        if (next->crossChecked)
            return true;
        bool smart = queue.sameAlbum(*old, *next);
        if (next->transition != 1 || !next->window || old->format.rate != next->format.rate || smart) {
            queue.transitionRejected(*old, *next, smart);
            next->crossChecked = true;
            if (next->transition == 1 && old->format.rate != next->format.rate)
                log("crossfade disabled: sample rates differ");
            return true;
        }
        uint64_t window = crossWindow(*next);
        uint64_t length = std::min<uint64_t>(window, old->output.size());
        if (old->output.size() > window)
            return true;
        if (next->output.size() < length && !next->decoded) {
            if (queue.waitOverlapPcm(*old))
                return false;
            next->crossChecked = true;
            log("crossfade disabled: insufficient incoming PCM");
            queue.insufficientIncoming();
            return true;
        }
        length = std::min<uint64_t>(length, next->output.size());
        next->crossChecked = true;
        if (length) {
            overlap = {old, next, length, 0};
            queue.crossfade(length);
            boundary(next);
            log("crossfade start frame=" + std::to_string(submitted) + " length=" + std::to_string(length) +
                " rate=" + std::to_string(next->format.rate));
        }
        return true;
    }
    void outputStep(uint32_t now) {
        uint32_t delta = now - lastTick;
        lastTick = now;
        if (paused && wake && due(now, wake)) {
            paused = false;
            wake = 0;
            outputBlocked = false;
            sink.resume();
            credit = 0;
        }
        if (!playing || paused || !power) {
            credit = 0;
            audibleEvents();
            return;
        }
        const bool paced = sink.paced();
        const bool outputDue = !paced || due(now, nextPacedOutput);
        if (paced) {
            credit = std::min(credit + double(delta) / 1000, 0.020);
            if (outputDue && queued)
                nextPacedOutput = now + pacedOutputMs;
        }
        size_t iterations = 0;
        while (outputDue && !outputBlocked && !output.empty() && ++iterations <= 16) {
            auto t = output.front();
            if (t->output.empty()) {
                if (t->decoded) {
                    if (queue.waitSuccessor(*t))
                        break;
                    queue.outputEnded(t);
                    output.pop_front();
                    progressed = true;
                    continue;
                }
                break;
            }
            if (!t->ready)
                break;
            size_t count = std::min<size_t>(t->output.size(), 256);
            if (skip) {
                size_t n = std::min<uint64_t>(count, skip);
                for (size_t i = 0; i < n; ++i)
                    t->output.pop_front();
                queued -= n;
                skip -= n;
                t->skipped += n;
                t->played += n;
                progressed = true;
                continue;
            }
            if (sink.paced())
                count = std::min(count, size_t(std::max(0.0, std::floor(credit * t->format.rate))));
            if (!count)
                break;
            if (queue.waitSuccessor(*t)) {
                const uint64_t hold = t->decoded ? std::min(t->window, t->produced - 1) : t->window;
                if (t->output.size() <= hold)
                    break;
                count = std::min<uint64_t>(count, t->output.size() - hold);
            }
            if (!t->decoded && (t->transition == 1 || t->transition == 3 || t->transition == 4)) {
                if (t->output.size() <= t->window)
                    break;
                count = std::min<uint64_t>(count, t->output.size() - t->window);
            }
            if (!t->played && !t->decoded && (t->transition == 2 || t->transition == 4) &&
                t->output.size() < t->window)
                break;
            boundary(t);
            if (!prepareOverlap(t))
                break;
            if (overlap.old)
                count = std::min<uint64_t>(count, overlap.length - overlap.position);
            else if (output.size() > 1 && t->decoded && output[1]->transition == 1 &&
                     t->output.size() > crossWindow(*output[1]))
                count = std::min<uint64_t>(count, t->output.size() - crossWindow(*output[1]));
            Frame frames[256];
            bool processed = bool(overlap.old) || (t->decoder && t->decoder->processed()) ||
                             (t->replayGain && t->replayGain != 65536);
            for (size_t i = 0; i < count; ++i) {
                const auto gain = envelope(*t, t->played + i);
                processed = processed || gain != 65536;
                frames[i] = overlap.old
                                ? crossFrame(t->output[i], overlap.next->output[i], t->replayGain,
                                             overlap.next->replayGain, overlap.position + i, overlap.length)
                                : processFrame(t->output[i], t->replayGain, gain);
            }
            if (sink.paced()) {
                timespec stamp{};
                clock_gettime(CLOCK_MONOTONIC, &stamp);
                const uint64_t ns = uint64_t(stamp.tv_sec) * 1000000000 + stamp.tv_nsec;
                sink.playTiming(submitted, scheduledPlayNs(now, ns, credit), t->format.rate * 1000);
            }
            sink.contentPosition(t->contentStart + t->played, t->contentKnown && !overlap.old,
                                 t->contentWarmup);
            size_t accepted = sink.write(frames, count, processed);
            if (accepted > count)
                throw std::runtime_error("sink accepted more frames than offered");
            for (size_t i = 0; i < accepted; ++i)
                t->output.pop_front();
            queued -= accepted;
            t->played += accepted;
            if (overlap.old) {
                for (size_t i = 0; i < accepted; ++i)
                    overlap.next->output.pop_front();
                overlap.next->played += accepted;
                queued -= accepted;
                overlap.position += accepted;
                if (overlap.position == overlap.length) {
                    log("crossfade complete frame=" + std::to_string(submitted + accepted));
                    overlap = {};
                }
            }
            submitted += accepted;
            if (accepted) {
                // A paced write has spent this output deadline. Check for
                // immediately runnable audio only if it also freed decode room.
                if (!paced || (fetching && !fetching->decoded))
                    progressed = true;
                submittedSinceFlush = true;
            }
            if (sink.paced())
                credit -= double(accepted) / t->format.rate;
            audibleEvents();
            if (!accepted) {
                outputBlocked = sink.signalsOutputSpace();
                break;
            }
            underrun = false;
        }
        audibleEvents();
        if (queued == 0 && fetching && fetching->decoded && output.empty() && sink.drained(submitted) &&
            !ended && queue.mayDrain()) {
            sink.idle();
            stat("STMu");
            ended = true;
            playing = false;
            credit = 0;
        } else if (playing && !paused && queued == 0 && fetching && !fetching->decoded && fetching->ready &&
                   audible && submitted > audible->first && !wake && !queue.awaitingRendererEnd() &&
                   sink.outputEmpty(submitted)) {
            if (!underrun) {
                sink.idle();
                stat("STMo");
            }
            underrun = true;
            credit = 0;
        }
        if (due(now, lastStat + 1000)) {
            stat("STMt");
            lastStat = now;
        }
    }
    int waitTimeout(uint32_t now) const {
        // Legacy clients pass only a flag. Clients with a notified stop need
        // only socket, output and protocol deadlines.
        int timeout = notifiedStop ? -1 : 100;
        auto check = [&](uint32_t time) {
            const int left = due(now, time) ? 0 : int(time - now);
            timeout = timeout < 0 ? left : std::min(timeout, left);
        };
        if (cfg.server.empty()) {
            check(nextDiscovery);
        } else if (control.fd < 0) {
            if (!resolution || resolution->ready.load(std::memory_order_acquire))
                check(nextConnect);
        } else if (controlConnecting) {
            check(connectDeadline);
        } else {
            if (backoff != 100)
                check(connectDeadline);
            if (httpConnecting || (http.fd >= 0 && icy.incomplete() && input.free()))
                check(httpDeadline);
            if (paused && wake)
                check(wake);
            if (statusRequested.load())
                check(nextRequestedStat);
            if (playing && !paused && power) {
                check(lastStat + 1000);
                if (sink.paced() && !outputBlocked && (queued || !boundaries.empty()))
                    check(queued ? nextPacedOutput : lastTick + pacedOutputMs);
            }
            if (const auto clock = sink.clockPollMs())
                check(lastTick + clock);
            if (const auto deadline = queue.nextDeadline())
                check(*deadline);
        }
        return timeout;
    }
    void waitForWork(int timeout) {
        const short httpEvents = httpConnecting || !request.empty()                      ? POLLOUT
                                 : (!waitingForCont() && (!haveHeaders || input.free())) ? POLLIN
                                                                                         : 0;
        std::array<pollfd, 4> pollers{{
            {control.fd, short(POLLIN | (controlConnecting || !outbound.empty() ? POLLOUT : 0)), 0},
            {httpEvents ? http.fd : -1, httpEvents, 0},
            {discovery.fd, POLLIN, 0},
            {notification->socket.fd, POLLIN, 0},
        }};
        if (timeout && progressed)
            ++stats.timedWaitsWithWork;
        const auto result = ::poll(pollers.data(), pollers.size(), timeout);
        if (result < 0) {
            if (errno != EINTR)
                throw std::runtime_error("player poll");
            ++stats.interruptions;
        } else if (result == 0) {
            ++stats.deadlines;
        } else {
            if (pollers.back().revents)
                ++stats.workerWakeups;
            if (std::any_of(pollers.begin(), std::prev(pollers.end()),
                            [](const pollfd &entry) { return entry.revents != 0; }))
                ++stats.socketWakeups;
        }
    }
    void run(const std::atomic_bool &stop) {
        lastTick = lastStat = jiffies();
        nextConnect = nextDiscovery = nextRequestedStat = nextPacedOutput = lastTick;
        stats = {};
        for (;;) {
            notification->drain();
            if (stop.load())
                break;
            if (sinkProgress->exchange(false))
                outputBlocked = false;
            progressed = false;
            ++stats.rounds;
            queue.beginRound();
            // Check control between production rounds: one 8,192-byte HTTP
            // read and decoder feed, one 1,024-frame take from the current
            // decoder and one from a converted tail, and at most sixteen
            // 256-frame output offers.
            uint32_t now = jiffies();
            controlStep(now);
            if (sink.takePlaybackReset())
                clear(true);
            if (auto pending = queue.takeStart(); !pending.empty())
                start(pending);
            if (auto cached = queue.takeCachedStart(); !cached.empty())
                startCached(cached);
            if (control.fd >= 0 && !controlConnecting) {
                httpStep(now);
                decode();
                outputStep(now);
                if (due(now, nextRequestedStat) && statusRequested.exchange(false)) {
                    stat("STMt");
                    nextRequestedStat = now + 50;
                }
            }
            if (progressed) {
                ++stats.productiveRounds;
                continue;
            }
            waitForWork(waitTimeout(jiffies()));
        }
        clear(true);
        control.reset();
        connectedReadings.clear();
        log("shutdown");
    }
};
Player::Player(Config c, Sink &s) : impl_(std::make_unique<Impl>(std::move(c), s)) {}
Player::~Player() = default;
int Player::armStopNotification() {
    impl_->notifiedStop = true;
    return impl_->notification->socket.fd;
}
void Player::notify(int descriptor) noexcept {
    if (descriptor < 0)
        return;
    const int savedErrno = errno;
    const uint64_t value = 1;
    while (::write(descriptor, &value, sizeof(value)) < 0 && errno == EINTR) {
    }
    errno = savedErrno;
}
LoopStats Player::loopStats() const { return impl_->stats; }
void Player::requestStatus() {
    if (!impl_->statusRequested.exchange(true))
        notify(impl_->notification->socket.fd);
}
void Player::run(const std::atomic_bool &stop) { impl_->run(stop); }
} // namespace yeney
