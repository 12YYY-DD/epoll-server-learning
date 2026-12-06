#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

// 索引小根堆定时器：
// - 查询最近到期时间：O(1)
// - 插入 / 原地刷新超时 / 精确删除 / 弹出到期项：O(log N)
// 每个 SubReactor 独占一个实例，全程无锁操作。
class TimerHeap {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Callback = std::function<void()>;

    // 新增或刷新已有定时器（原地调整堆，绝不产生惰性删除脏节点）
    void addOrUpdate(uint64_t id, TimePoint expire, Callback cb);

    // 仅刷新已有定时器的过期时间（保留原回调）
    void refresh(uint64_t id, TimePoint newExpire);

    // 连接主动关闭时 O(log N) 精确摘除
    void remove(uint64_t id);

    // 返回距离最近一次超时还有多少毫秒（用于直接作为 epoll_wait 的 timeout 参数）
    int nextTimeoutMs(TimePoint now, int maxWaitMs) const;

    // 触发并弹出所有已到期的定时器
    void tick(TimePoint now);

    size_t size() const { return heap_.size(); }
    bool empty() const { return heap_.empty(); }
    void clear();

private:
    struct Node {
        uint64_t id = 0;
        TimePoint expire;
        Callback cb;
    };

    std::vector<Node> heap_;
    std::unordered_map<uint64_t, size_t> pos_;  // id -> heap_ 下标

    void swapNodes(size_t i, size_t j);
    void siftUp(size_t idx);
    void siftDown(size_t idx);
};
