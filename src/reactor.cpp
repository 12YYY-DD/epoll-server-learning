#include "reactor.h"

#include "utils.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {

constexpr int kMaxEvents = 256;

size_t resolveIoThreadCount(size_t requested) {
    if (requested > 0) {
        return requested;
    }
    unsigned int hw = std::thread::hardware_concurrency();
    return hw > 0 ? static_cast<size_t>(hw) : 4;
}

std::string sysError(const std::string& what) {
    return what + " failed: " + std::strerror(errno);
}

}  // namespace

Reactor::Reactor(int port, size_t ioThreads, int connTimeoutSec)
    : port_(port),
      stats_(resolveIoThreadCount(ioThreads)) {
    sockfd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sockfd_ < 0) {
        throw std::runtime_error(sysError("socket"));
    }

    int opt = 1;
    if (::setsockopt(sockfd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        ::close(sockfd_);
        throw std::runtime_error(sysError("setsockopt(SO_REUSEADDR)"));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(sockfd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(sockfd_);
        throw std::runtime_error(sysError("bind"));
    }

    if (::listen(sockfd_, SOMAXCONN) < 0) {
        ::close(sockfd_);
        throw std::runtime_error(sysError("listen"));
    }

    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
        ::close(sockfd_);
        throw std::runtime_error(sysError("epoll_create1"));
    }

    wakeupFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd_ < 0) {
        ::close(epfd_);
        ::close(sockfd_);
        throw std::runtime_error(sysError("eventfd"));
    }

    epoll_event evListen{};
    evListen.events = EPOLLIN | EPOLLET;
    evListen.data.fd = sockfd_;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, sockfd_, &evListen) < 0) {
        ::close(wakeupFd_);
        ::close(epfd_);
        ::close(sockfd_);
        throw std::runtime_error(sysError("epoll_ctl(ADD sockfd)"));
    }

    epoll_event evWakeup{};
    evWakeup.events = EPOLLIN | EPOLLET;
    evWakeup.data.fd = wakeupFd_;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, wakeupFd_, &evWakeup) < 0) {
        ::close(wakeupFd_);
        ::close(epfd_);
        ::close(sockfd_);
        throw std::runtime_error(sysError("epoll_ctl(ADD wakeupFd)"));
    }

    // 预创建 N 个 SubReactor（One Loop Per Thread）
    subReactors_.reserve(stats_.ioThreads);
    for (size_t i = 0; i < stats_.ioThreads; ++i) {
        subReactors_.push_back(std::make_unique<SubReactor>(
            static_cast<int>(i), stats_, httpHandler_, connTimeoutSec));
    }

    logMsg(LogLevel::INFO, "Main-Sub Reactor initialized on port " + std::to_string(port_) +
                               " with " + std::to_string(stats_.ioThreads) + " SubReactor IO threads");
}

Reactor::~Reactor() {
    running_.store(false, std::memory_order_release);

    // 1. 先有序停止并 join 所有 SubReactor（确保释放全部连接与 FileHandle）
    for (auto& sub : subReactors_) {
        if (sub) {
            sub->stop();
        }
    }
    subReactors_.clear();

    // 2. 释放 Main Reactor 内核资源
    if (wakeupFd_ >= 0) {
        ::close(wakeupFd_);
        wakeupFd_ = -1;
    }
    if (sockfd_ >= 0) {
        ::close(sockfd_);
        sockfd_ = -1;
    }
    if (epfd_ >= 0) {
        ::close(epfd_);
        epfd_ = -1;
    }
    logMsg(LogLevel::INFO, "Server stopped cleanly");
}

void Reactor::setHttpHandler(HttpHandler handler) {
    httpHandler_ = std::move(handler);
}

void Reactor::stop() {
    running_.store(false, std::memory_order_release);
    wakeup();
}

void Reactor::wakeup() {
    if (wakeupFd_ < 0) {
        return;
    }
    uint64_t one = 1;
    ssize_t n = ::write(wakeupFd_, &one, sizeof(one));
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        // 信号上下文中避免复杂操作
    }
}

void Reactor::run() {
    running_.store(true, std::memory_order_release);

    // 启动所有 SubReactor IO 线程
    for (auto& sub : subReactors_) {
        sub->start();
    }

    logMsg(LogLevel::INFO, "Server started on port " + std::to_string(port_) +
                               " (Main-Sub Reactor + MinHeapTimer + sendfile + AsyncLogger)");

    epoll_event events[kMaxEvents];
    while (running_.load(std::memory_order_acquire)) {
        int n = ::epoll_wait(epfd_, events, kMaxEvents, 1000);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            logMsg(LogLevel::ERROR, sysError("Main epoll_wait"));
            break;
        }

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t evFlags = events[i].events;

            if (fd == wakeupFd_) {
                handleWakeup();
                continue;
            }

            if (fd == sockfd_) {
                if (evFlags & (EPOLLERR | EPOLLHUP)) {
                    logMsg(LogLevel::ERROR, "Listen socket error event");
                    running_.store(false, std::memory_order_release);
                    break;
                }
                handleAccept();
            }
        }
    }

    // Main Reactor 退出监听循环后立即停止所有 SubReactor
    for (auto& sub : subReactors_) {
        sub->stop();
    }
}

void Reactor::handleWakeup() {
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
        }
        break;
    }
}

void Reactor::handleAccept() {
    while (true) {
        int connfd = ::accept4(sockfd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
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

        // 关闭 Nagle 算法，避免 "send(Header) + sendfile(Body)" 两段写撞上延迟确认产生 40ms 毛刺
        int nodelay = 1;
        ::setsockopt(connfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        uint64_t connId = nextConnId_++;
        size_t idx = nextSubIdx_;
        nextSubIdx_ = (nextSubIdx_ + 1) % subReactors_.size();
        subReactors_[idx]->addConnection(connfd, connId);
    }
}
