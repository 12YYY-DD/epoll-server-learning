#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "connection.h"
#include "http_request.h"
#include "http_response.h"
#include "timer_heap.h"

struct ServerStats {
    std::chrono::steady_clock::time_point startTime;
    size_t ioThreads = 0;
    size_t maxConnections = 10000;
    bool accessLogEnabled = false;
    std::atomic<uint64_t> activeConnections{0};
    std::atomic<uint64_t> totalConnections{0};
    std::atomic<uint64_t> rejectedConnections{0};
    std::atomic<uint64_t> totalRequests{0};
    std::atomic<uint64_t> responses2xx{0};
    std::atomic<uint64_t> responses4xx{0};
    std::atomic<uint64_t> responses5xx{0};
    std::atomic<uint64_t> sendfileCount{0};
    std::atomic<uint64_t> sendfileBytes{0};

    ServerStats(size_t ioCount, size_t maxConns, bool accessLog)
        : startTime(std::chrono::steady_clock::now()),
          ioThreads(ioCount),
          maxConnections(maxConns),
          accessLogEnabled(accessLog) {}
};

// 从 Reactor（One Loop Per Thread）：
// 独占一个 epoll fd、一张无锁连接表 conns_ 和一个无锁索引小根堆 TimerHeap，
// 单线程本地闭环处理 recv -> FSM -> Router -> send/sendfile -> 超时清理。
class SubReactor {
public:
    using HttpHandler = std::function<void(const HttpRequest&, HttpResponse&)>;

    SubReactor(int index,
               ServerStats& stats,
               const HttpHandler& handler,
               int connTimeoutSec = 10,
               bool accessLog = false);
    ~SubReactor();

    SubReactor(const SubReactor&) = delete;
    SubReactor& operator=(const SubReactor&) = delete;

    void start();
    void stop();

    // 由 Main Reactor 跨线程分发新接收的客户端连接（activeConnections 已由 Main Reactor 预占 +1）
    void addConnection(int connfd, uint64_t connId, std::string peerIp);

    // 预留的跨线程任务投递接口
    void queueInLoop(std::function<void()> task);

private:
    struct PendingConn {
        int fd = -1;
        uint64_t id = 0;
        std::string peerIp;
    };

    int index_ = 0;
    int epfd_ = -1;
    int wakeupFd_ = -1;
    int connTimeoutSec_ = 10;
    bool accessLog_ = false;
    ServerStats& stats_;
    const HttpHandler& httpHandler_;

    std::atomic<bool> running_{false};
    std::thread thread_;

    // 以下成员仅由本 SubReactor 线程访问（完全无锁）
    std::unordered_map<int, std::shared_ptr<Connection>> conns_;
    TimerHeap timerHeap_;

    // 跨线程交接区
    std::mutex pendingMutex_;
    std::vector<PendingConn> pendingFds_;
    std::queue<std::function<void()>> pendingTasks_;

    void wakeup();
    void loop();
    void handleWakeup();
    void drainPending();
    void registerConnection(PendingConn pc);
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
