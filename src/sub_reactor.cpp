#include "sub_reactor.h"

#include "utils.h"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr int kMaxEvents = 1024;
constexpr int kMaxEpollWaitMs = 1000;

std::string sysError(const std::string& what) {
    return what + " failed: " + std::strerror(errno);
}

}  // namespace

SubReactor::SubReactor(int index,
                       ServerStats& stats,
                       const HttpHandler& handler,
                       int connTimeoutSec,
                       bool accessLog)
    : index_(index),
      connTimeoutSec_(connTimeoutSec),
      accessLog_(accessLog),
      stats_(stats),
      httpHandler_(handler) {
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
        throw std::runtime_error(sysError("SubReactor epoll_create1"));
    }

    wakeupFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd_ < 0) {
        ::close(epfd_);
        epfd_ = -1;
        throw std::runtime_error(sysError("SubReactor eventfd"));
    }

    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = wakeupFd_;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, wakeupFd_, &ev) < 0) {
        ::close(wakeupFd_);
        ::close(epfd_);
        wakeupFd_ = -1;
        epfd_ = -1;
        throw std::runtime_error(sysError("SubReactor epoll_ctl(ADD wakeupFd)"));
    }
}

SubReactor::~SubReactor() {
    stop();
    if (wakeupFd_ >= 0) {
        ::close(wakeupFd_);
        wakeupFd_ = -1;
    }
    if (epfd_ >= 0) {
        ::close(epfd_);
        epfd_ = -1;
    }
}

void SubReactor::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    thread_ = std::thread(&SubReactor::loop, this);
}

void SubReactor::stop() {
    if (running_.exchange(false, std::memory_order_acq_rel)) {
        wakeup();
    }
    if (thread_.joinable()) {
        thread_.join();
    }

    // 清理尚未接手的 pendingFds_，并回滚由 Main Reactor 预占的 activeConnections
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        for (const auto& item : pendingFds_) {
            ::close(item.fd);
            stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
        }
        pendingFds_.clear();
        std::queue<std::function<void()>> empty;
        std::swap(pendingTasks_, empty);
    }

    for (auto& kv : conns_) {
        kv.second->closed = true;
        kv.second->writeQueue.clear();
        ::close(kv.first);
        stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
    }
    conns_.clear();
    timerHeap_.clear();
}

void SubReactor::wakeup() {
    if (wakeupFd_ < 0) {
        return;
    }
    uint64_t one = 1;
    ssize_t n = ::write(wakeupFd_, &one, sizeof(one));
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        logMsg(LogLevel::ERROR, sysError("SubReactor write(wakeupFd)"));
    }
}

void SubReactor::addConnection(int connfd, uint64_t connId, std::string peerIp) {
    if (!running_.load(std::memory_order_acquire)) {
        ::close(connfd);
        stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!running_.load(std::memory_order_relaxed)) {
            ::close(connfd);
            stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        pendingFds_.push_back(PendingConn{connfd, connId, std::move(peerIp)});
    }
    wakeup();
}

void SubReactor::queueInLoop(std::function<void()> task) {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        pendingTasks_.push(std::move(task));
    }
    wakeup();
}

void SubReactor::recordStatusMetric(int statusCode) {
    if (statusCode >= 200 && statusCode < 300) {
        stats_.responses2xx.fetch_add(1, std::memory_order_relaxed);
    } else if (statusCode >= 400 && statusCode < 500) {
        stats_.responses4xx.fetch_add(1, std::memory_order_relaxed);
    } else if (statusCode >= 500) {
        stats_.responses5xx.fetch_add(1, std::memory_order_relaxed);
    }
}

void SubReactor::loop() {
    logMsg(LogLevel::DEBUG, "SubReactor#" + std::to_string(index_) + " loop started");
    epoll_event events[kMaxEvents];

    while (running_.load(std::memory_order_acquire)) {
        int waitMs = timerHeap_.nextTimeoutMs(TimerHeap::Clock::now(), kMaxEpollWaitMs);
        int n = ::epoll_wait(epfd_, events, kMaxEvents, waitMs);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            logMsg(LogLevel::ERROR, sysError("SubReactor epoll_wait"));
            break;
        }

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t evFlags = events[i].events;

            if (fd == wakeupFd_) {
                handleWakeup();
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

        drainPending();
        timerHeap_.tick(TimerHeap::Clock::now());
    }

    logMsg(LogLevel::DEBUG, "SubReactor#" + std::to_string(index_) + " loop exited");
}

void SubReactor::handleWakeup() {
    uint64_t val = 0;
    while (true) {
        ssize_t n = ::read(wakeupFd_, &val, sizeof(val));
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
            logMsg(LogLevel::ERROR, sysError("SubReactor read(wakeupFd)"));
        }
        break;
    }
    drainPending();
}

void SubReactor::drainPending() {
    std::vector<PendingConn> newFds;
    std::queue<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!pendingFds_.empty()) {
            newFds.swap(pendingFds_);
        }
        if (!pendingTasks_.empty()) {
            std::swap(tasks, pendingTasks_);
        }
    }

    for (auto& item : newFds) {
        registerConnection(std::move(item));
    }

    while (!tasks.empty()) {
        tasks.front()();
        tasks.pop();
    }
}

void SubReactor::registerConnection(PendingConn pc) {
    auto conn = std::make_shared<Connection>(pc.fd, pc.id, std::move(pc.peerIp));
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = pc.fd;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, pc.fd, &ev) < 0) {
        logMsg(LogLevel::ERROR, sysError("SubReactor epoll_ctl(ADD client)"));
        ::close(pc.fd);
        stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
        return;
    }

    conns_[pc.fd] = conn;

    auto expireAt = TimerHeap::Clock::now() + std::chrono::seconds(connTimeoutSec_);
    std::weak_ptr<Connection> weakConn = conn;
    timerHeap_.addOrUpdate(conn->id, expireAt, [this, weakConn]() {
        if (auto c = weakConn.lock(); c && !c->closed) {
            logMsg(LogLevel::DEBUG, "SubReactor#" + std::to_string(index_) +
                                        " timeout fd=" + std::to_string(c->fd) +
                                        " id=" + std::to_string(c->id));
            closeConnection(c->fd);
        }
    });
}

void SubReactor::refreshTimer(const std::shared_ptr<Connection>& conn) {
    auto now = TimerHeap::Clock::now();
    conn->lastActive = now;
    timerHeap_.refresh(conn->id, now + std::chrono::seconds(connTimeoutSec_));
}

void SubReactor::updateEpollWrite(const std::shared_ptr<Connection>& conn, bool enableWrite) {
    if (conn->closed || conn->writing == enableWrite) {
        return;
    }
    epoll_event ev{};
    ev.events = enableWrite ? (EPOLLIN | EPOLLOUT | EPOLLET) : (EPOLLIN | EPOLLET);
    ev.data.fd = conn->fd;
    if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, conn->fd, &ev) < 0) {
        logMsg(LogLevel::ERROR, sysError("SubReactor epoll_ctl(MOD client)"));
        closeConnection(conn->fd);
        return;
    }
    conn->writing = enableWrite;
}

void SubReactor::enqueueResponse(const std::shared_ptr<Connection>& conn,
                                 const HttpResponse& resp,
                                 bool keepAlive) {
    WriteChunk chunk;
    if (resp.hasFile()) {
        chunk.data = resp.toHeaderString();
        chunk.file = resp.fileHandle();
        chunk.fileOffset = 0;
        chunk.fileRemaining = resp.fileSize();
    } else {
        chunk.data = resp.toString();
    }
    chunk.closeAfter = !keepAlive;
    conn->writeQueue.push_back(std::move(chunk));
}

void SubReactor::flushWriteQueue(const std::shared_ptr<Connection>& conn) {
    if (!conn || conn->closed) {
        return;
    }

    while (!conn->writeQueue.empty()) {
        WriteChunk& chunk = conn->writeQueue.front();

        while (chunk.memOffset < chunk.data.size()) {
            const char* ptr = chunk.data.data() + chunk.memOffset;
            size_t remain = chunk.data.size() - chunk.memOffset;
            ssize_t n = ::send(conn->fd, ptr, remain, MSG_NOSIGNAL);
            if (n > 0) {
                chunk.memOffset += static_cast<size_t>(n);
                refreshTimer(conn);
            } else if (n == 0) {
                closeConnection(conn->fd);
                return;
            } else {
                if (errno == EINTR) {
                    continue;
                }
                if (isWouldBlock()) {
                    updateEpollWrite(conn, true);
                    return;
                }
                closeConnection(conn->fd);
                return;
            }
        }

        if (chunk.file != nullptr && chunk.fileRemaining > 0) {
            bool counted = (chunk.fileOffset > 0);
            while (chunk.fileRemaining > 0) {
                ssize_t n = ::sendfile(conn->fd, chunk.file->fd(), &chunk.fileOffset, chunk.fileRemaining);
                if (n > 0) {
                    if (!counted) {
                        stats_.sendfileCount.fetch_add(1, std::memory_order_relaxed);
                        counted = true;
                    }
                    stats_.sendfileBytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
                    chunk.fileRemaining -= static_cast<size_t>(n);
                    refreshTimer(conn);
                } else if (n == 0) {
                    closeConnection(conn->fd);
                    return;
                } else {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (isWouldBlock()) {
                        updateEpollWrite(conn, true);
                        return;
                    }
                    closeConnection(conn->fd);
                    return;
                }
            }
        }

        bool shouldClose = chunk.closeAfter;
        conn->writeQueue.pop_front();
        if (shouldClose) {
            closeConnection(conn->fd);
            return;
        }
    }

    if (conn->writing) {
        updateEpollWrite(conn, false);
    }
}

void SubReactor::handleWrite(int fd) {
    auto it = conns_.find(fd);
    if (it == conns_.end()) {
        return;
    }
    flushWriteQueue(it->second);
}

void SubReactor::handleRead(int fd) {
    auto it = conns_.find(fd);
    if (it == conns_.end()) {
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
            refreshTimer(conn);
        } else if (len == 0) {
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

    bool produced = false;
    while (!conn->stopReading && !conn->closed) {
        HttpParseResult res = conn->parser.parse(conn->buffer);
        if (res == HttpParseResult::INCOMPLETE) {
            break;
        }

        if (res == HttpParseResult::ERROR) {
            conn->stopReading = true;
            conn->buffer.clear();
            stats_.totalRequests.fetch_add(1, std::memory_order_relaxed);

            HttpResponse errResp;
            errResp.setKeepAlive(false);
            errResp.setError(conn->parser.errorStatusCode(), conn->parser.errorMessage());
            recordStatusMetric(errResp.statusCode());
            if (accessLog_) {
                logMsg(LogLevel::INFO, "ACCESS " + conn->peerIp + " \"INVALID\" " +
                                           std::to_string(errResp.statusCode()) + " " +
                                           std::to_string(errResp.contentLength()) + "B 0us");
            }
            enqueueResponse(conn, errResp, false);
            produced = true;
            break;
        }

        auto reqStart = accessLog_ ? std::chrono::steady_clock::now()
                                   : std::chrono::steady_clock::time_point{};

        HttpRequest req = conn->parser.takeRequest();
        bool keepAlive = req.isKeepAlive();
        stats_.totalRequests.fetch_add(1, std::memory_order_relaxed);

        if (!keepAlive) {
            conn->stopReading = true;
            conn->buffer.clear();
        }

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

        if (accessLog_) {
            auto costUs = std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - reqStart)
                              .count();
            logMsg(LogLevel::INFO, "ACCESS " + conn->peerIp + " \"" + req.method + " " +
                                       req.rawTarget + " " + req.version + "\" " +
                                       std::to_string(resp.statusCode()) + " " +
                                       std::to_string(resp.contentLength()) + "B " +
                                       std::to_string(costUs) + "us");
        }

        enqueueResponse(conn, resp, finalKeepAlive);
        produced = true;
    }

    if (produced && !conn->closed) {
        flushWriteQueue(conn);
    }
}

void SubReactor::closeConnection(int fd) {
    auto it = conns_.find(fd);
    if (it == conns_.end()) {
        return;
    }
    auto conn = it->second;
    if (conn->closed) {
        return;
    }
    conn->closed = true;
    conn->writeQueue.clear();
    timerHeap_.remove(conn->id);
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    conns_.erase(it);
    stats_.activeConnections.fetch_sub(1, std::memory_order_relaxed);
}
