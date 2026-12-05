#include "reactor.h"
#include "router.h"
#include "utils.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::atomic<Reactor*> g_reactor{nullptr};

void handleStopSignal(int /*signum*/) {
    Reactor* r = g_reactor.load(std::memory_order_acquire);
    if (r != nullptr) {
        r->stop();
    }
}

std::string jsonEscape(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 16);
    for (unsigned char c : input) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

uint64_t readProcessRssKb() {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::istringstream ss(line.substr(6));
            uint64_t kb = 0;
            ss >> kb;
            return kb;
        }
    }
    return 0;
}

int readEnvInt(const char* name, int fallback) {
    const char* val = std::getenv(name);
    if (val == nullptr || val[0] == '\0') {
        return fallback;
    }
    int parsed = std::atoi(val);
    return parsed > 0 ? parsed : fallback;
}

}  // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    initLogLevelFromEnv();

    int port = readEnvInt("PORT", 8080);
    size_t workers = static_cast<size_t>(readEnvInt("WORKERS", 4));

    try {
        Reactor reactor(port, workers);
        Router router;

        const char* staticEnv = std::getenv("STATIC_DIR");
        if (staticEnv != nullptr && staticEnv[0] != '\0') {
            router.setStaticDir(staticEnv);
        } else if (!router.setStaticDir("./www")) {
            router.setStaticDir("../../www");
        }

        // 1. 健康检查接口（极轻量内存响应，也便于压测对比）
        router.get("/api/health", [](const HttpRequest& /*req*/, HttpResponse& resp) {
            resp.setJson(200, R"({"status":"ok","server":"cpp-epoll-server","version":"0.2"})");
        });

        // 2. 实时状态监控接口（原子指标 + Linux /proc/self/status VmRSS）
        router.get("/api/stats", [&reactor](const HttpRequest& /*req*/, HttpResponse& resp) {
            const ServerStats& st = reactor.stats();
            auto now = std::chrono::steady_clock::now();
            auto uptimeSec = std::chrono::duration_cast<std::chrono::seconds>(now - st.startTime).count();
            uint64_t rssKb = readProcessRssKb();

            std::ostringstream oss;
            oss << "{"
                << "\"server\":\"cpp-epoll-server\","
                << "\"version\":\"0.2\","
                << "\"uptime_sec\":" << uptimeSec << ","
                << "\"worker_threads\":" << st.workerThreads << ","
                << "\"active_connections\":" << st.activeConnections.load(std::memory_order_relaxed) << ","
                << "\"total_connections\":" << st.totalConnections.load(std::memory_order_relaxed) << ","
                << "\"total_requests\":" << st.totalRequests.load(std::memory_order_relaxed) << ","
                << "\"responses_2xx\":" << st.responses2xx.load(std::memory_order_relaxed) << ","
                << "\"responses_4xx\":" << st.responses4xx.load(std::memory_order_relaxed) << ","
                << "\"responses_5xx\":" << st.responses5xx.load(std::memory_order_relaxed) << ","
                << "\"rss_kb\":" << rssKb
                << "}";
            resp.setJson(200, oss.str());
        });

        // 3. POST Echo 接口：验证请求体 Body 与 URL Query 解析
        router.post("/api/echo", [](const HttpRequest& req, HttpResponse& resp) {
            std::ostringstream oss;
            oss << "{"
                << "\"method\":\"" << jsonEscape(req.method) << "\","
                << "\"path\":\"" << jsonEscape(req.path) << "\","
                << "\"query\":{";
            bool first = true;
            for (const auto& kv : req.queryParams) {
                if (!first) oss << ",";
                first = false;
                oss << "\"" << jsonEscape(kv.first) << "\":\"" << jsonEscape(kv.second) << "\"";
            }
            oss << "},"
                << "\"body_size\":" << req.body.size() << ","
                << "\"body\":\"" << jsonEscape(req.body) << "\""
                << "}";
            resp.setJson(200, oss.str());
        });

        reactor.setHttpHandler([&router](const HttpRequest& req, HttpResponse& resp) {
            router.dispatch(req, resp);
        });

        g_reactor.store(&reactor, std::memory_order_release);

        struct sigaction sa{};
        sa.sa_handler = handleStopSignal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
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
