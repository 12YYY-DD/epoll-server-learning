#include "timer_heap.h"

#include <algorithm>
#include <utility>

void TimerHeap::swapNodes(size_t i, size_t j) {
    if (i == j) {
        return;
    }
    std::swap(heap_[i], heap_[j]);
    pos_[heap_[i].id] = i;
    pos_[heap_[j].id] = j;
}

void TimerHeap::siftUp(size_t idx) {
    while (idx > 0) {
        size_t parent = (idx - 1) / 2;
        if (heap_[idx].expire < heap_[parent].expire) {
            swapNodes(idx, parent);
            idx = parent;
        } else {
            break;
        }
    }
}

void TimerHeap::siftDown(size_t idx) {
    size_t n = heap_.size();
    while (true) {
        size_t left = idx * 2 + 1;
        size_t right = left + 1;
        size_t smallest = idx;
        if (left < n && heap_[left].expire < heap_[smallest].expire) {
            smallest = left;
        }
        if (right < n && heap_[right].expire < heap_[smallest].expire) {
            smallest = right;
        }
        if (smallest != idx) {
            swapNodes(idx, smallest);
            idx = smallest;
        } else {
            break;
        }
    }
}

void TimerHeap::addOrUpdate(uint64_t id, TimePoint expire, Callback cb) {
    auto it = pos_.find(id);
    if (it != pos_.end()) {
        size_t idx = it->second;
        TimePoint oldExpire = heap_[idx].expire;
        heap_[idx].expire = expire;
        heap_[idx].cb = std::move(cb);
        if (expire < oldExpire) {
            siftUp(idx);
        } else if (expire > oldExpire) {
            siftDown(idx);
        }
        return;
    }

    size_t idx = heap_.size();
    heap_.push_back(Node{id, expire, std::move(cb)});
    pos_[id] = idx;
    siftUp(idx);
}

void TimerHeap::refresh(uint64_t id, TimePoint newExpire) {
    auto it = pos_.find(id);
    if (it == pos_.end()) {
        return;
    }
    size_t idx = it->second;
    TimePoint oldExpire = heap_[idx].expire;
    heap_[idx].expire = newExpire;
    if (newExpire < oldExpire) {
        siftUp(idx);
    } else if (newExpire > oldExpire) {
        siftDown(idx);
    }
}

void TimerHeap::remove(uint64_t id) {
    auto it = pos_.find(id);
    if (it == pos_.end()) {
        return;
    }
    size_t idx = it->second;
    size_t last = heap_.size() - 1;
    if (idx != last) {
        swapNodes(idx, last);
    }
    pos_.erase(id);
    heap_.pop_back();
    if (idx < heap_.size()) {
        siftDown(idx);
        siftUp(idx);
    }
}

int TimerHeap::nextTimeoutMs(TimePoint now, int maxWaitMs) const {
    if (heap_.empty()) {
        return maxWaitMs;
    }
    const auto& earliest = heap_.front().expire;
    if (earliest <= now) {
        return 0;
    }
    auto diffMs = std::chrono::duration_cast<std::chrono::milliseconds>(earliest - now).count();
    if (diffMs > maxWaitMs) {
        return maxWaitMs;
    }
    // 至少等待 1ms，避免亚毫秒截断为 0 导致忙等空转
    return diffMs <= 0 ? 1 : static_cast<int>(diffMs);
}

void TimerHeap::tick(TimePoint now) {
    while (!heap_.empty() && heap_.front().expire <= now) {
        // 先安全弹出节点与回调，再执行回调（避免回调内增删定时器破坏堆结构）
        uint64_t id = heap_.front().id;
        Callback cb = std::move(heap_.front().cb);
        remove(id);
        if (cb) {
            cb();
        }
    }
}

void TimerHeap::clear() {
    heap_.clear();
    pos_.clear();
}
