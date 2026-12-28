// SPDX-License-Identifier: AGPL-3.0-only
#include "clientqueue.h"

namespace oss {

void ClientQueue::push(Item item)
{
    if (item.iq && waitingSamples_ + item.count > maxSamples_) {
        // Leave out every waiting IQ block that has not begun to be sent, and say what went.
        std::deque<Item> kept;
        DropNotice d;
        bool any = false;
        for (size_t i = 0; i < items_.size(); i++) {
            Item& it = items_[i];
            const bool inFlight = i == 0 && (sentOfFront_ > 0 || frontStarted_);
            if (!it.iq || inFlight) { kept.push_back(std::move(it)); continue; }
            if (!any) { d.firstIndex = it.index; d.epoch = it.epoch; any = true; }
            d.count += it.count;
            waitingSamples_ -= it.count;
            waitingBytes_ -= it.bytes->size();
            waitingIqBytes_ -= it.bytes->size();
        }
        items_ = std::move(kept);      // what was kept was moved there, whether or not anything went
        if (any) {
            uint8_t body[DropNoticeSize];
            writeDropNotice(body, d);
            Item notice;
            notice.bytes = std::make_shared<std::vector<uint8_t>>(message(Msg::Dropped, body, sizeof body));
            waitingBytes_ += notice.bytes->size();
            items_.push_back(std::move(notice));
            droppedSamples_ += d.count;
            dropEvents_++;
        }
    }
    waitingBytes_ += item.bytes->size();
    if (item.iq) { waitingSamples_ += item.count; waitingIqBytes_ += item.bytes->size(); }
    items_.push_back(std::move(item));
}

std::pair<const uint8_t*, size_t> ClientQueue::front() const
{
    if (items_.empty()) return {nullptr, 0};
    const auto& b = *items_.front().bytes;
    return {b.data() + sentOfFront_, b.size() - sentOfFront_};
}

void ClientQueue::consumed(size_t bytes)
{
    if (items_.empty()) return;
    sentOfFront_ += bytes;
    waitingBytes_ -= bytes;
    if (items_.front().iq) waitingIqBytes_ -= bytes;
    if (sentOfFront_ >= items_.front().bytes->size()) {
        if (items_.front().iq) waitingSamples_ -= items_.front().count;
        items_.pop_front();
        sentOfFront_ = 0;
        frontStarted_ = false;
    }
}

} // namespace oss
