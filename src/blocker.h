// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Makes blocks of the samples a radio delivers: each with the index of its first sample, when that sample arrived,
// and the settings epoch it belongs to.
#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>
#include <oss/protocol.h>

namespace oss {

struct RawBlock {
    std::vector<cfloat> samples;
    uint64_t index = 0;
    int64_t timeNs = 0;
    uint32_t epoch = 0;
    uint32_t lostBefore = 0;
    uint8_t flags = 0;
};

class Blocker {
public:
    using Sink = std::function<void(RawBlock&&)>;
    Blocker(uint32_t rate, size_t blockSamples, uint32_t epoch, Sink sink);

    /// The radio's thread: n samples that arrived at nowNs (the clock's time, ns); `dropped` samples were lost by
    /// the radio just before them.
    void add(const cfloat* x, size_t n, uint64_t dropped, int64_t nowNs);

    /// Any thread: the samples from now on belong to `epoch`, and the next `discard` of them are thrown away (the
    /// radio settling). The block being filled is sent as it is.
    void newEpoch(uint32_t epoch, uint64_t discard);

    uint64_t samplesSeen() const { return index_; }

private:
    void flush();
    int64_t timeOf(uint64_t index) const;
    uint32_t rate_;
    size_t blockSamples_;
    Sink sink_;
    RawBlock current_;
    uint64_t index_ = 0;              // of the next sample to arrive
    uint32_t epoch_;
    uint64_t discard_ = 0;
    uint8_t nextFlags_ = IqGap;       // the first block follows nothing
    uint32_t nextLost_ = 0;
    bool haveBase_ = false;
    bool newClock_ = false;           // an epoch began: the time of sample 0 is to be judged afresh
    int64_t baseNs_ = 0;              // the time of sample 0, by the earliest arrivals
    int64_t lastNowNs_ = 0;
    std::atomic<uint64_t> pending_{0};   // (epoch << 32) | change counter; with pendingDiscard_
    std::atomic<uint64_t> pendingDiscard_{0};
    uint64_t seenPending_ = 0;
};

/// The samples in a block at this rate: the smallest power of two that lasts 10 ms or more.
size_t blockSamplesFor(uint32_t rate);

} // namespace oss
