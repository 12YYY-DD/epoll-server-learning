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
#include <unordered_map>

#include "connection.h"
#include "http_request.h"
#include "http_response.h"
#include "threadpool.h"

struct ServerStats {
    std::chrono::steady_clock::time_point startTime;
    size_t workerThreads = 0;
    std::atomic<uint64_t> activeConnections{0};
    std::atomic<uint64_t> totalConnections{0};
    std::atomic<uint64_t> totalRequests{0};
    std::atomic<uint64_t> responses2xx{0};
    std::atomic<uint64_t> responses4xx{0};
    std::atomic<uint64_t> responses5xx{0};

    explicit ServerStats(size_t workers)
        : startTime(std::chrono::steady_clock::now()),
          workerThreads(workers) {}
};

class Reactor {
public:
    using HttpHandler = std::function<void(const HttpRequest&, HttpResponse&)>;

    explicit Reactor(int port, size_t workerThreads = 4);
    ~Reactor();

    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    void setHttpHandler(HttpHandler handler);
    const ServerStats& stats() const { return stats_; }

    void run();
    void stop();
    void addTask(std::function<void()> task);

private:
    int sockfd = -1;
    int epfd = -1;
    int wakeupFd = -1;
    uint64_t nextConnId = 1;
    std::atomic<bool> running{false};

    ServerStats stats_;
    HttpHandler httpHandler_;

    std::unordered_map<int, std::shared_ptr<Connection>> conns;
    std::queue<std::function<void()>> pendingTasks;
    std::mutex taskMutex;
    std::chrono::steady_clock::time_point lastTimeoutCheck;

    // 声明在最后，确保即使在异常栈展开时也会最先停止工作线程，避免 UAF
    ThreadPool pool;

    void wakeup();
    void handleAccept();
    void handleRead(int fd);
    void handleWrite(int fd);
    void handleWakeup();
    void handlePendingTasks();
    void deliverResponse(const std::shared_ptr<Connection>& conn,
                         uint64_t seq,
                         std::string payload,
                         bool keepAlive);
    void flushWriteBuffer(const std::shared_ptr<Connection>& conn);
    void updateEpollWrite(const std::shared_ptr<Connection>& conn, bool enableWrite);
    void recordStatusMetric(int statusCode);
    void closeConnection(int fd);
    void checkTimeouts();
};
