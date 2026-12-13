// Copyright (c) 2026 Jaap van Vliet
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/icy.h"
#include <cassert>
#include <random>
using namespace yeney;

static void check(unsigned interval, unsigned split, std::mt19937 &rng) {
    Icy parser(interval);
    Bytes wire, expected, actual;
    std::vector<Bytes> titles, sent;
    for (unsigned units : {0, 1, 255, 0, 2}) {
        for (unsigned i = 0; i < interval; ++i) {
            expected.push_back(rng());
            wire.push_back(expected.back());
        }
        wire.push_back(units);
        if (units) {
            titles.emplace_back(units * 16);
            for (auto &c : titles.back())
                wire.push_back(c = rng());
        }
    }
    for (size_t i = 0; i < wire.size();) {
        auto n = std::min<size_t>(wire.size() - i, 1 + rng() % split);
        Bytes chunk(wire.begin() + i, wire.begin() + i + n);
        auto count = parser.strip(chunk.data(), n, [&](const Bytes &b) { sent.push_back(b); });
        actual.insert(actual.end(), chunk.begin(), chunk.begin() + count);
        i += n;
    }
    assert(actual == expected && titles == sent && !parser.incomplete());
}

int main() {
    std::mt19937 rng(42);
    for (auto interval : {1, 7, 8192}) {
        check(interval, 1, rng);
        for (int i = 0; i < 128; ++i)
            check(interval, 1 + rng() % 16384, rng);
    }
    Icy parser(1);
    Bytes bytes(4082, 255);
    auto unexpected = [](const Bytes &) { assert(false); };
    for (size_t i = 0; i < bytes.size() - 1; ++i) {
        parser.strip(&bytes[i], 1, unexpected);
        assert(parser.incomplete());
    }
    assert(Icy().strip(bytes.data(), bytes.size(), unexpected) == bytes.size());
}
