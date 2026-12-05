#include "reactor.h"

#include "utils.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr int kMaxEvents = 1024;
constexpr int kEpollTimeoutMs = 1000;
constexpr int kConnTimeoutSec = 10;

std::string sysError(const std::string& what) {
    return what + " failed: " + std::strerror(errno);
}

}  // namespace

Reactor::Reactor(int port, size_t workerThreads)
    : stats_(workerThreads),
      lastTimeoutCheck(std::chrono::steady_clock::now()),
      pool(workerThreads) {
    sockfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sockfd < 0) {
        throw std::runtime_error(sysError("socket"));
    }

    int opt = 1;
    if (::setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        ::close(sockfd);
        throw std::runtime_error(sysError("setsockopt(SO_REUSEADDR)"));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(sockfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(sockfd);
        throw std::runtime_error(sysError("bind"));
    }

    if (::listen(sockfd, SOMAXCONN) < 0) {
        ::close(sockfd);
        throw std::runtime_error(sysError("listen"));
    }

    epfd = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        ::close(sockfd);
        throw std::runtime_error(sysError("epoll_create1"));
    }

    wakeupFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd < 0) {
        ::close(epfd);
        ::close(sockfd);
        throw std::runtime_error(sysError("eventfd"));
    }

    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = sockfd;
    if (::epoll_ctl(epfd, EPOLL_CTL_ADD, sockfd, &ev) < 0) {
        ::close(wakeupFd);
        ::close(epfd);
        ::close(sockfd);
        throw std::runtime_error(sysError("epoll_ctl(ADD sockfd)"));
    }

    epoll_event evWakeup{};
    evWakeup.events = EPOLLIN | EPOLLET;
    evWakeup.data.fd = wakeupFd;
    if (::epoll_ctl(epfd, EPOLL_CTL_ADD, wakeupFd, &evWakeup) < 0) {
        ::close(wakeupFd);
        ::close(epfd);
        ::close(sockfd);
        throw std::runtime_error(sysError("epoll_ctl(ADD wakeupFd)"));
    }

    logMsg(LogLevel::INFO, "Server started on port " + std::to_string(port) +
                               " with " + std::to_string(workerThreads) + " worker threads");
}

Reactor::~Reactor() {
    running.store(false, std::memory_order_release);
    // 1. 先停线程池并等待所有在途工作线程退出，确保不再有任何线程调用 addTask()
    pool.shutdown();

    // 2. 清空待处理任务并关闭所有活跃客户端连接
    {
        std::lock_guard<std::mutex> lock(taskMutex);
        std::queue<std::function<void()>> empty;
        std::swap(pendingTasks, empty);
    }
    for (auto& kv : conns) {
        kv.second->closed = true;
        ::close(kv.first);
    }
    conns.clear();
    stats_.activeConnections.store(0, std::memory_order_relaxed);

    // 3. 释放内核资源 fd
    if (wakeupFd >= 0) {
        ::close(wakeupFd);
        wakeupFd = -1;
    }
    if (sockfd >= 0) {
        ::close(sockfd);
        sockfd = -1;
    }
    if (epfd >= 0) {
        ::close(epfd);
        epfd = -1;
    }
    logMsg(LogLevel::INFO, "Server stopped cleanly");
}

void Reactor::setHttpHandler(HttpHandler handler) {
    httpHandler_ = std::move(handler);
}

void Reactor::stop() {
    // 仅使用无锁原子写和 async-signal-safe 的 write()，可在信号处理函数中安全调用
    running.store(false, std::memory_order_release);
    wakeup();
}

void Reactor::wakeup() {
    if (wakeupFd < 0) {
        return;
    }
    uint64_t one = 1;
    ssize_t n = ::write(wakeupFd, &one, sizeof(one));
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        // 避免在信号上下文做复杂操作
    }
}

void Reactor::recordStatusMetric(int statusCode) {
    if (statusCode >= 200 && statusCode < 300) {
        stats_.responses2xx.fetch_add(1, std::memory_order_relaxed);
    } else if (statusCode >= 400 && statusCode < 500) {
        stats_.responses4xx.fetch_add(1, std::memory_order_relaxed);
    } else if (statusCode >= 500) {
        stats_.responses5xx.fetch_add(1, std::memory_order_relaxed);
    }
}

void Reactor::run() {
    running.store(true, std::memory_order_release);
    epoll_event events[kMaxEvents];

    while (running.load(std::memory_order_acquire)) {
        int n = ::epoll_wait(epfd, events, kMaxEvents, kEpollTimeoutMs);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            logMsg(LogLevel::ERROR, sysError("epoll_wait"));
            break;
        }

        handlePendingTasks();

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t evFlags = events[i].events;

            if (fd == wakeupFd) {
                handleWakeup();
                continue;
            }

            if (fd == sockfd) {
                if (evFlags & (EPOLLERR | EPOLLHUP)) {
                    logMsg(LogLevel::ERROR, "Listen socket error event");
                    running.store(false, std::memory_order_release);
                    break;
                }
                handleAccept();
                continue;
            }

            if (evFlags & (EPOLLERR | EPOLLHUP)) {
                closeConnection(fd);
                continue;
            }

            if (evFlags & EPOLLIN) {
                handleRead(fd);
            }
            if (evFlags & EPOLLOUT) {
                handleWrite(fd);
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - lastTimeoutCheck).count() >= 1) {
            checkTimeouts();
            lastTimeoutCheck = now;
        }
    }
}

void Reactor::addTask(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(taskMutex);
        pendingTasks.push(std::move(task));
    }
    wakeup();
}

void Reactor::handleAccept() {
    while (true) {
        int connfd = ::accept4(sockfd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (connfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (isWouldBlock()) {
                break;
            }
            logMsg(LogLevel::ERROR, sysError("accept4"));
            break;
        }

        uint64_t connId = nextConnId++;
        auto conn = std::make_shared<Connection>(connfd, connId);
        epoll_event evClient{};
        evClient.events = EPOLLIN | EPOLLET;
        evClient.data.fd = connfd;

        if (::epoll_ctl(epfd, EPOLL_CTL_ADD, connfd, &evClient) < 0) {
            logMsg(LogLevel::ERROR, sysError("epoll_ctl(ADD client)"));
            ::close(connfd);
            continue;
        }

        conns[connfd] = std::move(conn);
        stats_.activeConnections.fetch_add(1, std::memory_order_relaxed);
        stats_.totalConnections.fetch_add(1, std::memory_order_relaxed);
        logMsg(LogLevel::DEBUG, "new client fd=" + std::to_string(connfd) +
                                    " id=" + std::to_string(connId));
    }
}

void Reactor::updateEpollWrite(const std::shared_ptr<Connection>& conn, bool enableWrite) {
    if (conn->closed || conn->writing == enableWrite) {
        return;
    }
    epoll_event ev{};
    ev.events = enableWrite ? (EPOLLIN | EPOLLOUT | EPOLLET) : (EPOLLIN | EPOLLET);
    ev.data.fd = conn->fd;
    if (::epoll_ctl(epfd, EPOLL_CTL_MOD, conn->fd, &ev) < 0) {
        logMsg(LogLevel::ERROR, sysError("epoll_ctl(MOD client)"));
        closeConnection(conn->fd);
        return;
    }
    conn->writing = enableWrite;
}

void Reactor::deliverResponse(const std::shared_ptr<Connection>& conn,
                              uint64_t seq,
                              std::string payload,
                              bool keepAlive) {
    if (!conn || conn->closed) {
        return;
    }

    if (seq < conn->nextSendSeq) {
        return;
    }

    if (seq == conn->nextSendSeq) {
        conn->writebuffer.append(payload);
        ++conn->nextSendSeq;
        if (!keepAlive) {
            conn->closeAfterWrite = true;
            conn->reorderResponses.clear();
        } else {
            while (!conn->reorderResponses.empty()) {
                auto it = conn->reorderResponses.find(conn->nextSendSeq);
                if (it == conn->reorderResponses.end()) {
                    break;
                }
                conn->writebuffer.append(it->second.payload);
                bool nextKeepAlive = it->second.keepAlive;
                conn->reorderResponses.erase(it);
                ++conn->nextSendSeq;
                if (!nextKeepAlive) {
                    conn->closeAfterWrite = true;
                    conn->reorderResponses.clear();
                    break;
                }
            }
        }
        flushWriteBuffer(conn);
    } else {
        // 乱序到达的流水线响应先暂存，等前面序号到齐后按请求顺序统一发送
        conn->reorderResponses[seq] = PendingResponse{std::move(payload), keepAlive};
    }
}

void Reactor::flushWriteBuffer(const std::shared_ptr<Connection>& conn) {
    if (!conn || conn->closed) {
        return;
    }

    while (!conn->writebuffer.empty()) {
        ssize_t n = ::send(conn->fd, conn->writebuffer.data(), conn->writebuffer.size(), MSG_NOSIGNAL);
        if (n > 0) {
            conn->writebuffer.erase(0, static_cast<size_t>(n));
            conn->lastActive = std::chrono::steady_clock::now();
        } else if (n == 0) {
            closeConnection(conn->fd);
            return;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (isWouldBlock()) {
                break;
            }
            closeConnection(conn->fd);
            return;
        }
    }

    if (!conn->writebuffer.empty()) {
        updateEpollWrite(conn, true);
    } else {
        if (conn->closeAfterWrite) {
            closeConnection(conn->fd);
            return;
        }
        if (conn->writing) {
            updateEpollWrite(conn, false);
        }
    }
}

void Reactor::handleWrite(int fd) {
    auto it = conns.find(fd);
    if (it == conns.end()) {
        return;
    }
    flushWriteBuffer(it->second);
}

void Reactor::handleWakeup() {
    uint64_t val = 0;
    while (true) {
        ssize_t n = ::read(wakeupFd, &val, sizeof(val));
        if (n > 0) {
            continue;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (isWouldBlock()) {
                break;
            }
            logMsg(LogLevel::ERROR, sysError("read(wakeupFd)"));
        }
        break;
    }
    handlePendingTasks();
}

void Reactor::handleRead(int fd) {
    auto it = conns.find(fd);
    if (it == conns.end()) {
        return;
    }
    auto conn = it->second;

    char buf[4096];
    while (true) {
        ssize_t len = ::recv(fd, buf, sizeof(buf), 0);
        if (len > 0) {
            if (!conn->stopReading) {
                conn->buffer.append(buf, static_cast<size_t>(len));
            }
            conn->lastActive = std::chrono::steady_clock::now();
        } else if (len == 0) {
            logMsg(LogLevel::DEBUG, "client closed fd=" + std::to_string(fd));
            closeConnection(fd);
            return;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (isWouldBlock()) {
                break;
            }
            closeConnection(fd);
            return;
        }
    }

    while (!conn->stopReading && !conn->closed) {
        HttpParseResult res = conn->parser.parse(conn->buffer);
        if (res == HttpParseResult::INCOMPLETE) {
            break;
        }

        if (res == HttpParseResult::ERROR) {
            uint64_t seq = conn->nextRequestSeq++;
            conn->stopReading = true;
            conn->buffer.clear();

            stats_.totalRequests.fetch_add(1, std::memory_order_relaxed);
            HttpResponse errResp;
            errResp.setKeepAlive(false);
            errResp.setError(conn->parser.errorStatusCode(), conn->parser.errorMessage());
            recordStatusMetric(errResp.statusCode());

            logMsg(LogLevel::DEBUG, "parse error fd=" + std::to_string(fd) +
                                        " code=" + std::to_string(errResp.statusCode()) +
                                        " msg=" + conn->parser.errorMessage());
            deliverResponse(conn, seq, errResp.toString(), false);
            return;
        }

        // HttpParseResult::COMPLETE
        HttpRequest req = conn->parser.takeRequest();
        uint64_t seq = conn->nextRequestSeq++;
        bool keepAlive = req.isKeepAlive();
        stats_.totalRequests.fetch_add(1, std::memory_order_relaxed);

        if (!keepAlive) {
            // 客户端要求短连接：不再解析该连接后续数据，待本次响应发完后由主线程关闭
            conn->stopReading = true;
            conn->buffer.clear();
        }

        logMsg(LogLevel::DEBUG, "req fd=" + std::to_string(fd) +
                                    " seq=" + std::to_string(seq) +
                                    " " + req.method + " " + req.path + " " + req.version);

        std::weak_ptr<Connection> weakConn = conn;
        pool.addTask([this, weakConn, seq, req = std::move(req), keepAlive]() {
            HttpResponse resp;
            resp.setKeepAlive(keepAlive);
            if (httpHandler_) {
                httpHandler_(req, resp);
            } else {
                resp.setError(404, "No HTTP handler registered");
            }
            bool finalKeepAlive = keepAlive && resp.isKeepAlive();
            resp.setKeepAlive(finalKeepAlive);
            recordStatusMetric(resp.statusCode());
            std::string payload = resp.toString();

            this->addTask([this, weakConn, seq, payload = std::move(payload), finalKeepAlive]() mutable {
                auto target = weakConn.lock();
                if (!target || target->closed) {
                    return;
                }
                deliverResponse(target, seq, std::move(payload), finalKeepAlive);
            });
        });
    }
}

void Reactor::handlePendingTasks() {
    std::queue<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(taskMutex);
        std::swap(tasks, pendingTasks);
    }
    while (!tasks.empty()) {
        tasks.front()();
        tasks.pop();
    }
}

void Reactor::closeConnection(int fd) {
    auto it = conns.find(fd);
    if (it == conns.end()) {
        return;
    }
    auto conn = it->second;
    if (conn->closed) {
        return;
    }
    conn->closed = true;
    logMsg(LogLevel::DEBUG, "close fd=" + std::to_string(fd) +
                                " id=" + std::to_string(conn->id));
    ::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    conns.erase(it);
    stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
}

void Reactor::checkTimeouts() {
    auto now = std::chrono::steady_clock::now();
    for (auto it = conns.begin(); it != conns.end();) {
        auto conn = it->second;
        auto duration = std::chrono::duration_cast<std::chrono::seconds>(now - conn->lastActive).count();
        if (duration > kConnTimeoutSec) {
            logMsg(LogLevel::DEBUG, "timeout fd=" + std::to_string(conn->fd) +
                                        " id=" + std::to_string(conn->id));
            int fd = it->first;
            ++it;
            closeConnection(fd);
        } else {
            ++it;
        }
    }
}
