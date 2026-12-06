#include "config.h"
#include "reactor.h"
#include "router.h"
#include "utils.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <exception>
#include <fstream>
#include <iostream>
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

}  // namespace

int main(int argc, char* argv[]) {
    ServerConfig cfg;
    std::string cfgErr;
    if (!loadServerConfig(argc, argv, cfg, cfgErr)) {
        std::cerr << "[ERROR] " << cfgErr << "\n";
        return 2;
    }
    if (cfg.showHelp) {
        printUsage(argv[0]);
        return 0;
    }
    if (cfg.showVersion) {
        std::cout << "cpp-epoll-server " << kServerVersion << "\n";
        return 0;
    }

    std::signal(SIGPIPE, SIG_IGN);
    initLogging(cfg.logLevel, cfg.logFile);

    int exitCode = 0;
    try {
        Reactor reactor(cfg.port, cfg.ioThreads, cfg.connTimeoutSec, cfg.maxConnections, cfg.accessLog);
        Router router;

        if (!router.setStaticDir(cfg.staticDir)) {
            if (cfg.staticDir == "./www") {
                router.setStaticDir("../../www");
            }
        }

        // 1. 健康检查接口
        router.get("/api/health", [](const HttpRequest& /*req*/, HttpResponse& resp) {
            resp.setJson(200, std::string(R"({"status":"ok","server":"cpp-epoll-server","version":")") +
                                  kServerVersion + R"("})");
        });

        // 2. 实时状态监控接口
        router.get("/api/stats", [&reactor](const HttpRequest& /*req*/, HttpResponse& resp) {
            const ServerStats& st = reactor.stats();
            auto now = std::chrono::steady_clock::now();
            auto uptimeSec = std::chrono::duration_cast<std::chrono::seconds>(now - st.startTime).count();
            uint64_t rssKb = readProcessRssKb();

            std::ostringstream oss;
            oss << "{"
                << "\"server\":\"cpp-epoll-server\","
                << "\"version\":\"" << kServerVersion << "\","
                << "\"architecture\":\"Main-Sub Reactor (One Loop Per Thread)\","
                << "\"uptime_sec\":" << uptimeSec << ","
                << "\"io_threads\":" << st.ioThreads << ","
                << "\"worker_threads\":" << st.ioThreads << ","
                << "\"max_connections\":" << st.maxConnections << ","
                << "\"active_connections\":" << st.activeConnections.load(std::memory_order_relaxed) << ","
                << "\"total_connections\":" << st.totalConnections.load(std::memory_order_relaxed) << ","
                << "\"rejected_connections\":" << st.rejectedConnections.load(std::memory_order_relaxed) << ","
                << "\"total_requests\":" << st.totalRequests.load(std::memory_order_relaxed) << ","
                << "\"responses_2xx\":" << st.responses2xx.load(std::memory_order_relaxed) << ","
                << "\"responses_4xx\":" << st.responses4xx.load(std::memory_order_relaxed) << ","
                << "\"responses_5xx\":" << st.responses5xx.load(std::memory_order_relaxed) << ","
                << "\"sendfile_count\":" << st.sendfileCount.load(std::memory_order_relaxed) << ","
                << "\"sendfile_bytes\":" << st.sendfileBytes.load(std::memory_order_relaxed) << ","
                << "\"access_log\":" << (st.accessLogEnabled ? "true" : "false") << ","
                << "\"rss_kb\":" << rssKb
                << "}";
            resp.setJson(200, oss.str());
        });

        // 3. POST Echo 接口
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
        exitCode = 1;
    }

    shutdownLogging();
    return exitCode;
}
