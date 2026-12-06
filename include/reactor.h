#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "http_request.h"
#include "http_response.h"
#include "sub_reactor.h"

// 主 Reactor（Acceptor）：
// 专职监听 listenfd 接收新 TCP 连接，以 Round-Robin 轮询方式分发给各个 SubReactor 线程。
class Reactor {
public:
    using HttpHandler = SubReactor::HttpHandler;

    // ioThreads == 0 时自动使用 CPU 核心数（兜底 4）
    explicit Reactor(int port, size_t ioThreads = 0, int connTimeoutSec = 10);
    ~Reactor();

    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    void setHttpHandler(HttpHandler handler);
    const ServerStats& stats() const { return stats_; }

    void run();
    void stop();

private:
    int port_ = 8080;
    int sockfd_ = -1;
    int epfd_ = -1;
    int wakeupFd_ = -1;
    uint64_t nextConnId_ = 1;
    size_t nextSubIdx_ = 0;
    std::atomic<bool> running_{false};

    ServerStats stats_;
    HttpHandler httpHandler_;
    std::vector<std::unique_ptr<SubReactor>> subReactors_;

    void wakeup();
    void handleAccept();
    void handleWakeup();
};
