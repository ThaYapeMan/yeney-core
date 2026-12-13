// Copyright (c) 2026 Jaap van Vliet
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "protocol.h"
#include <algorithm>
#include <cstring>

namespace yeney {
class Icy {
    uint32_t interval, audio;
    size_t length = 0;
    Bytes block;

public:
    explicit Icy(uint32_t n = 0) : interval(n), audio(n) {}
    bool incomplete() const { return interval && !audio; }

    // Compact audio in place. At an interval boundary expect a length byte,
    // then exactly that many 16-byte units, including any NUL padding.
    template <class Send> size_t strip(uint8_t *data, size_t size, Send send) {
        if (!interval)
            return size;
        size_t out = 0, pos = 0;
        while (pos < size) {
            if (audio) {
                size_t n = std::min<size_t>(audio, size - pos);
                std::memmove(data + out, data + pos, n);
                pos += n;
                out += n;
                audio -= n;
                continue;
            }
            if (!length)
                length = 16u * data[pos++];
            size_t n = std::min(length - block.size(), size - pos);
            block.insert(block.end(), data + pos, data + pos + n);
            pos += n;
            if (block.size() == length) {
                if (length)
                    send(block);
                block.clear();
                length = 0;
                audio = interval;
            }
        }
        return out;
    }
};
} // namespace yeney
