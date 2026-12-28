// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What is waiting to be sent to one client. When the client takes the stream too slowly and more than the allowed
// amount of IQ is waiting, all of the waiting IQ is left out at once and a Dropped message says exactly what.
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>
#include <oss/protocol.h>

namespace oss {

using Bytes = std::shared_ptr<const std::vector<uint8_t>>;

struct Item {
    Bytes bytes;
    bool iq = false;
    uint64_t index = 0;      // IQ: the block's first sample
    uint32_t count = 0;      //     and how many
    uint32_t epoch = 0;
    bool raw = false;        // goes out as it is, not in a WebSocket frame of its own
};

class ClientQueue {
public:
    explicit ClientQueue(uint64_t maxSamples) : maxSamples_(maxSamples) {}
    void setMaxSamples(uint64_t n) { maxSamples_ = n; }
    void push(Item item);
    /// The bytes to send next (the rest of the first message); {nullptr, 0} when nothing is waiting.
    std::pair<const uint8_t*, size_t> front() const;
    void consumed(size_t bytes);
    bool frontRaw() const { return !items_.empty() && items_.front().raw; }
    /// Whether the first message has begun to go out (then it is never left out).
    bool frontStarted() const { return sentOfFront_ > 0 || frontStarted_; }
    void startFront() { frontStarted_ = true; }
    bool empty() const { return items_.empty(); }
    uint64_t waitingSamples() const { return waitingSamples_; }
    size_t waitingBytes() const { return waitingBytes_; }
    size_t waitingOtherBytes() const { return waitingBytes_ - waitingIqBytes_; }      // all but the IQ
    uint64_t droppedSamples() const { return droppedSamples_; }
    uint64_t dropEvents() const { return dropEvents_; }

private:
    std::deque<Item> items_;
    size_t sentOfFront_ = 0;
    bool frontStarted_ = false;
    uint64_t maxSamples_;
    uint64_t waitingSamples_ = 0;
    size_t waitingBytes_ = 0, waitingIqBytes_ = 0;
    uint64_t droppedSamples_ = 0, dropEvents_ = 0;
};

} // namespace oss
