#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "connection.h"
#include "http_request.h"
#include "http_response.h"
#include "timer_heap.h"

struct ServerStats {
    std::chrono::steady_clock::time_point startTime;
    size_t ioThreads = 0;
    std::atomic<uint64_t> activeConnections{0};
    std::atomic<uint64_t> totalConnections{0};
    std::atomic<uint64_t> totalRequests{0};
    std::atomic<uint64_t> responses2xx{0};
    std::atomic<uint64_t> responses4xx{0};
    std::atomic<uint64_t> responses5xx{0};
    std::atomic<uint64_t> sendfileCount{0};
    std::atomic<uint64_t> sendfileBytes{0};

    explicit ServerStats(size_t ioCount)
        : startTime(std::chrono::steady_clock::now()),
          ioThreads(ioCount) {}
};

// 从 Reactor（One Loop Per Thread）：
// 独占一个 epoll fd、一张无锁连接表 conns_ 和一个无锁索引小根堆 TimerHeap，
// 单线程本地闭环处理 recv -> FSM -> Router -> send/sendfile -> 超时清理。
class SubReactor {
public:
    using HttpHandler = std::function<void(const HttpRequest&, HttpResponse&)>;

    SubReactor(int index, ServerStats& stats, const HttpHandler& handler, int connTimeoutSec = 10);
    ~SubReactor();

    SubReactor(const SubReactor&) = delete;
    SubReactor& operator=(const SubReactor&) = delete;

    void start();
    void stop();

    // 由 Main Reactor 跨线程分发新接收的客户端连接 fd
    void addConnection(int connfd, uint64_t connId);

    // 预留的跨线程任务投递接口（供慢业务计算线程池回调回原 IO 线程）
    void queueInLoop(std::function<void()> task);

private:
    int index_ = 0;
    int epfd_ = -1;
    int wakeupFd_ = -1;
    int connTimeoutSec_ = 10;
    ServerStats& stats_;
    const HttpHandler& httpHandler_;

    std::atomic<bool> running_{false};
    std::thread thread_;

    // 以下成员仅由本 SubReactor 线程访问（完全无锁）
    std::unordered_map<int, std::shared_ptr<Connection>> conns_;
    TimerHeap timerHeap_;

    // 跨线程交接区（仅在新连接到达或 queueInLoop 时加极短锁）
    std::mutex pendingMutex_;
    std::vector<std::pair<int, uint64_t>> pendingFds_;
    std::queue<std::function<void()>> pendingTasks_;

    void wakeup();
    void loop();
    void handleWakeup();
    void drainPending();
    void registerConnection(int connfd, uint64_t connId);
    void handleRead(int fd);
    void handleWrite(int fd);
    void enqueueResponse(const std::shared_ptr<Connection>& conn,
                         const HttpResponse& resp,
                         bool keepAlive);
    void flushWriteQueue(const std::shared_ptr<Connection>& conn);
    void updateEpollWrite(const std::shared_ptr<Connection>& conn, bool enableWrite);
    void refreshTimer(const std::shared_ptr<Connection>& conn);
    void recordStatusMetric(int statusCode);
    void closeConnection(int fd);
};
