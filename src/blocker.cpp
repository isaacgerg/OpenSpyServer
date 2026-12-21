// SPDX-License-Identifier: AGPL-3.0-only
#include "blocker.h"

#include <algorithm>
#include <limits>

namespace oss {

size_t blockSamplesFor(uint32_t rate)
{
    size_t n = 1;
    while (double(n) < double(rate) / 100.0) n <<= 1;
    return n;
}

Blocker::Blocker(uint32_t rate, size_t blockSamples, uint32_t epoch, Sink sink)
    : rate_(rate ? rate : 1), blockSamples_(blockSamples ? blockSamples : 1), sink_(std::move(sink)), epoch_(epoch) {}

void Blocker::newEpoch(uint32_t epoch, uint64_t discard)
{
    pendingDiscard_.store(discard, std::memory_order_relaxed);
    const uint64_t change = (pending_.load(std::memory_order_relaxed) + 1) & 0xFFFFFFFFull;
    pending_.store((uint64_t(epoch) << 32) | change, std::memory_order_release);
}

int64_t Blocker::timeOf(uint64_t index) const
{
    return baseNs_ + int64_t(index / rate_) * 1'000'000'000 + int64_t((index % rate_) * 1'000'000'000ull / rate_);
}

void Blocker::flush()
{
    if (current_.samples.empty()) return;
    current_.timeNs = timeOf(current_.index);
    sink_(std::move(current_));
    current_ = RawBlock{};
}

void Blocker::add(const cfloat* x, size_t n, uint64_t dropped, int64_t nowNs)
{
    const uint64_t pending = pending_.load(std::memory_order_acquire);
    if (pending != seenPending_) {
        seenPending_ = pending;
        flush();
        epoch_ = uint32_t(pending >> 32);
        discard_ = pendingDiscard_.load(std::memory_order_relaxed);
        nextFlags_ |= IqGap;
        newClock_ = true;
    }
    if (dropped) {
        flush();
        index_ += dropped;
        nextFlags_ |= IqGap | IqDeviceOverrun;
        nextLost_ = uint32_t(std::min<uint64_t>(uint64_t(nextLost_) + dropped, std::numeric_limits<uint32_t>::max()));
    }
    // A new epoch is timed from its own arrivals, starting with the first batch that has samples to keep: a retune
    // can cost the radio samples it does not count, and what follows then arrives later than the count says.
    if (newClock_ && discard_ < n) { haveBase_ = false; newClock_ = false; }
    // When sample 0 was received, judged by this batch: its last sample cannot have arrived later than now. The
    // earliest such judgement is the best one; it is let drift upward by 100 parts in a million for the radio's clock.
    const uint64_t end = index_ + n;
    const int64_t judged = nowNs - (int64_t(end / rate_) * 1'000'000'000 + int64_t((end % rate_) * 1'000'000'000ull / rate_));
    baseNs_ = haveBase_ ? std::min(judged, baseNs_ + (nowNs - lastNowNs_) / 10000) : judged;
    haveBase_ = true;
    lastNowNs_ = nowNs;

    while (n) {
        if (discard_) {
            const size_t k = size_t(std::min<uint64_t>(n, discard_));
            x += k; n -= k; index_ += k; discard_ -= k;
            continue;
        }
        if (current_.samples.empty()) {
            current_.index = index_; current_.epoch = epoch_;
            current_.flags = nextFlags_; current_.lostBefore = nextLost_;
            nextFlags_ = 0; nextLost_ = 0;
            current_.samples.reserve(blockSamples_);
        }
        const size_t k = std::min(n, blockSamples_ - current_.samples.size());
        current_.samples.insert(current_.samples.end(), x, x + k);
        x += k; n -= k; index_ += k;
        if (current_.samples.size() >= blockSamples_) flush();
    }
}

} // namespace oss
