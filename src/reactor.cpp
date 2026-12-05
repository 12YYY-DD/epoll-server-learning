#include "reactor.h"

#include "http_request.h"
#include "http_response.h"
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

namespace {

constexpr int kMaxEvents = 1024;
constexpr int kEpollTimeoutMs = 1000;
constexpr int kConnTimeoutSec = 10;

std::string sysError(const std::string& what) {
    return what + " failed: " + std::strerror(errno);
}

}  // namespace

Reactor::Reactor(int port, size_t workerThreads)
    : lastTimeoutCheck(std::chrono::steady_clock::now()),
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
        // 避免在信号上下文做复杂操作，仅作静默忽略或由主循环兜底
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

        // 先处理已就绪的跨线程任务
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

        // 节流超时扫描：最多每秒执行一次，避免高并发下每次 epoll_wait 都全表遍历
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
                break;  // 内核发送缓冲满，留给 EPOLLOUT 继续发
            }
            closeConnection(conn->fd);
            return;
        }
    }

    // 仅在必要时修改 epoll 监听状态：一次直写发完且原先未监听写事件时，零次 epoll_ctl
    if (!conn->writebuffer.empty()) {
        updateEpollWrite(conn, true);
    } else if (conn->writing) {
        updateEpollWrite(conn, false);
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
    // ET 模式下必须循环读到 EAGAIN 为止，确保彻底清除唤醒状态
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
            conn->buffer.append(buf, static_cast<size_t>(len));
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

    size_t pos = 0;
    while ((pos = conn->buffer.find("\r\n\r\n")) != std::string::npos) {
        std::string request = conn->buffer.substr(0, pos + 4);
        conn->buffer.erase(0, pos + 4);

        HttpRequest req = parseRequest(request);
        logMsg(LogLevel::DEBUG, "req fd=" + std::to_string(fd) +
                                    " " + req.method + " " + req.path + " " + req.version);

        // 捕获 weak_ptr 而非裸 fd，彻底避免异步执行期间 fd 关闭并被新连接复用导致串包（ABA 问题）
        std::weak_ptr<Connection> weakConn = conn;
        pool.addTask([this, weakConn]() {
            HttpResponse resp;
            resp.setStatus(200, "OK");
            resp.setHeader("Content-Type", "text/html");
            resp.setBody(
                "<html><body>"
                "<h1>Hello, HTTP_Server!</h1>"
                "</body></html>");
            std::string response = resp.toString();

            this->addTask([this, weakConn, response = std::move(response)]() {
                auto target = weakConn.lock();
                if (!target || target->closed) {
                    return;
                }
                target->writebuffer.append(response);
                // Fast-Path：优先在主线程直接 send，只有写缓冲满时才挂 EPOLLOUT
                flushWriteBuffer(target);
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
