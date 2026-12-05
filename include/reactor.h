#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <unordered_map>

#include "connection.h"
#include "threadpool.h"

class Reactor {
public:
    explicit Reactor(int port, size_t workerThreads = 4);
    ~Reactor();

    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    void run();
    void stop();
    void addTask(std::function<void()> task);

private:
    int sockfd = -1;
    int epfd = -1;
    int wakeupFd = -1;
    uint64_t nextConnId = 1;
    std::atomic<bool> running{false};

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
    void flushWriteBuffer(const std::shared_ptr<Connection>& conn);
    void updateEpollWrite(const std::shared_ptr<Connection>& conn, bool enableWrite);
    void closeConnection(int fd);
    void checkTimeouts();
};
