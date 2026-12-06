#include "reactor.h"

#include "utils.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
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

constexpr char kServiceUnavailableResp[] =
    "HTTP/1.1 503 Service Unavailable\r\n"
    "Server: cpp-epoll-server/1.0\r\n"
    "Content-Type: text/plain; charset=utf-8\r\n"
    "Connection: close\r\n"
    "Content-Length: 31\r\n\r\n"
    "503 Too Many Active Connections";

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

Reactor::Reactor(int port,
                 size_t ioThreads,
                 int connTimeoutSec,
                 size_t maxConnections,
                 bool accessLog)
    : port_(port),
      maxConnections_(maxConnections > 0 ? maxConnections : 10000),
      stats_(resolveIoThreadCount(ioThreads), maxConnections_, accessLog) {
    // 预留一个 /dev/null 占位 fd，防止遭遇 EMFILE 时无法 accept 导致监听队列活锁
    idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);

    sockfd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sockfd_ < 0) {
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("socket"));
    }

    int opt = 1;
    if (::setsockopt(sockfd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("setsockopt(SO_REUSEADDR)"));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(sockfd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("bind"));
    }

    if (::listen(sockfd_, SOMAXCONN) < 0) {
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("listen"));
    }

    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("epoll_create1"));
    }

    wakeupFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd_ < 0) {
        ::close(epfd_);
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("eventfd"));
    }

    epoll_event evListen{};
    evListen.events = EPOLLIN | EPOLLET;
    evListen.data.fd = sockfd_;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, sockfd_, &evListen) < 0) {
        ::close(wakeupFd_);
        ::close(epfd_);
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("epoll_ctl(ADD sockfd)"));
    }

    epoll_event evWakeup{};
    evWakeup.events = EPOLLIN | EPOLLET;
    evWakeup.data.fd = wakeupFd_;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, wakeupFd_, &evWakeup) < 0) {
        ::close(wakeupFd_);
        ::close(epfd_);
        ::close(sockfd_);
        if (idleFd_ >= 0) ::close(idleFd_);
        throw std::runtime_error(sysError("epoll_ctl(ADD wakeupFd)"));
    }

    subReactors_.reserve(stats_.ioThreads);
    for (size_t i = 0; i < stats_.ioThreads; ++i) {
        subReactors_.push_back(std::make_unique<SubReactor>(
            static_cast<int>(i), stats_, httpHandler_, connTimeoutSec, accessLog));
    }

    logMsg(LogLevel::INFO, "Main-Sub Reactor initialized on port " + std::to_string(port_) +
                               " | io_threads=" + std::to_string(stats_.ioThreads) +
                               " | timeout=" + std::to_string(connTimeoutSec) + "s" +
                               " | max_conns=" + std::to_string(maxConnections_) +
                               " | access_log=" + (accessLog ? "on" : "off"));
}

Reactor::~Reactor() {
    running_.store(false, std::memory_order_release);

    for (auto& sub : subReactors_) {
        if (sub) {
            sub->stop();
        }
    }
    subReactors_.clear();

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
    if (idleFd_ >= 0) {
        ::close(idleFd_);
        idleFd_ = -1;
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
        sockaddr_in peerAddr{};
        socklen_t peerLen = sizeof(peerAddr);
        int connfd = ::accept4(sockfd_,
                               reinterpret_cast<sockaddr*>(&peerAddr),
                               &peerLen,
                               SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (connfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (isWouldBlock()) {
                break;
            }
            if (errno == EMFILE || errno == ENFILE) {
                // Idle FD 腾挪术：释放预留占位 fd，接出并关闭新连接再占回，避免 epoll 活锁
                logMsg(LogLevel::ERROR, "EMFILE reached: shedding connection via idle fd");
                if (idleFd_ >= 0) {
                    ::close(idleFd_);
                    int tmp = ::accept4(sockfd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (tmp >= 0) {
                        ::close(tmp);
                        stats_.rejectedConnections.fetch_add(1, std::memory_order_relaxed);
                    }
                    idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                }
                break;
            }
            logMsg(LogLevel::ERROR, sysError("accept4"));
            break;
        }

        // 精准最大连接数限流：超限时快速返回 503 并关闭，保护系统资源与 ulimit -n
        if (stats_.activeConnections.load(std::memory_order_acquire) >= maxConnections_) {
            ssize_t ignored = ::send(connfd, kServiceUnavailableResp,
                                     sizeof(kServiceUnavailableResp) - 1, MSG_NOSIGNAL);
            (void)ignored;
            ::shutdown(connfd, SHUT_WR);
            ::close(connfd);
            stats_.rejectedConnections.fetch_add(1, std::memory_order_relaxed);
            stats_.responses5xx.fetch_add(1, std::memory_order_relaxed);
            logMsg(LogLevel::WARN, "Connection rejected: max_conns (" +
                                       std::to_string(maxConnections_) + ") reached");
            continue;
        }

        int nodelay = 1;
        ::setsockopt(connfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        char ipBuf[INET_ADDRSTRLEN] = "unknown";
        ::inet_ntop(AF_INET, &peerAddr.sin_addr, ipBuf, sizeof(ipBuf));

        // 由 Main Reactor 预占 activeConnections，确保突发高并发下限流精准不超发
        stats_.activeConnections.fetch_add(1, std::memory_order_acq_rel);
        stats_.totalConnections.fetch_add(1, std::memory_order_relaxed);

        uint64_t connId = nextConnId_++;
        size_t idx = nextSubIdx_;
        nextSubIdx_ = (nextSubIdx_ + 1) % subReactors_.size();
        subReactors_[idx]->addConnection(connfd, connId, std::string(ipBuf));
    }
}
