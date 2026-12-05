#include "reactor.h"
#include "utils.h"

#include <atomic>
#include <csignal>
#include <exception>
#include <iostream>

namespace {

std::atomic<Reactor*> g_reactor{nullptr};

void handleStopSignal(int /*signum*/) {
    Reactor* r = g_reactor.load(std::memory_order_acquire);
    if (r != nullptr) {
        r->stop();
    }
}

}  // namespace

int main() {
    // 忽略 SIGPIPE，防止向已断开的客户端写数据时触发内核杀死整个服务端进程
    std::signal(SIGPIPE, SIG_IGN);
    initLogLevelFromEnv();

    try {
        Reactor reactor(8080);
        g_reactor.store(&reactor, std::memory_order_release);

        struct sigaction sa{};
        sa.sa_handler = handleStopSignal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;  // 不设置 SA_RESTART，使 epoll_wait 收到信号后立刻返回 EINTR
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);

        reactor.run();
        g_reactor.store(nullptr, std::memory_order_release);
    } catch (const std::exception& ex) {
        g_reactor.store(nullptr, std::memory_order_release);
        logMsg(LogLevel::ERROR, std::string("Fatal error: ") + ex.what());
        return 1;
    }
    return 0;
}
