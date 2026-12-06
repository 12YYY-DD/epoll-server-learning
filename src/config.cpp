#include "config.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>

namespace {

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string stripQuotes(const std::string& s) {
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

bool parseIntStrict(const std::string& s, int minVal, int maxVal, int& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    long long v = std::strtoll(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') return false;
    if (v < minVal || v > maxVal) return false;
    out = static_cast<int>(v);
    return true;
}

bool parseSizeStrict(const std::string& s, size_t minVal, size_t maxVal, size_t& out) {
    if (s.empty() || s[0] == '-') return false;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') return false;
    if (v < minVal || v > maxVal) return false;
    out = static_cast<size_t>(v);
    return true;
}

bool parseBool(const std::string& s, bool& out) {
    if (s == "1" || s == "true" || s == "TRUE" || s == "yes" || s == "on") {
        out = true;
        return true;
    }
    if (s == "0" || s == "false" || s == "FALSE" || s == "no" || s == "off") {
        out = false;
        return true;
    }
    return false;
}

bool applyKeyValue(const std::string& key, const std::string& val, ServerConfig& cfg, std::string& err) {
    if (key == "port") {
        if (!parseIntStrict(val, 1, 65535, cfg.port)) {
            err = "Invalid port: " + val + " (expected 1..65535)";
            return false;
        }
    } else if (key == "io_threads" || key == "threads") {
        if (!parseSizeStrict(val, 0, 256, cfg.ioThreads)) {
            err = "Invalid io_threads: " + val + " (expected 0..256)";
            return false;
        }
    } else if (key == "timeout" || key == "conn_timeout") {
        if (!parseIntStrict(val, 1, 86400, cfg.connTimeoutSec)) {
            err = "Invalid timeout: " + val + " (expected 1..86400 seconds)";
            return false;
        }
    } else if (key == "max_conns" || key == "max_connections") {
        if (!parseSizeStrict(val, 1, 1000000, cfg.maxConnections)) {
            err = "Invalid max_conns: " + val + " (expected 1..1000000)";
            return false;
        }
    } else if (key == "static_dir") {
        cfg.staticDir = val;
    } else if (key == "log_level") {
        cfg.logLevel = val;
    } else if (key == "log_file") {
        cfg.logFile = val;
    } else if (key == "access_log") {
        if (!parseBool(val, cfg.accessLog)) {
            err = "Invalid access_log boolean: " + val;
            return false;
        }
    } else {
        err = "Unknown config key: " + key;
        return false;
    }
    return true;
}

bool loadConfigFile(const std::string& path, ServerConfig& cfg, std::string& err) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        err = "Failed to open config file: " + path;
        return false;
    }
    std::string rawLine;
    int lineNo = 0;
    while (std::getline(ifs, rawLine)) {
        ++lineNo;
        // 去掉行内 # 注释
        size_t hashPos = rawLine.find('#');
        if (hashPos != std::string::npos) {
            rawLine = rawLine.substr(0, hashPos);
        }
        std::string line = trim(rawLine);
        if (line.empty()) {
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            err = "Config syntax error at " + path + ":" + std::to_string(lineNo);
            return false;
        }
        std::string key = trim(line.substr(0, eq));
        std::string val = stripQuotes(trim(line.substr(eq + 1)));
        if (!applyKeyValue(key, val, cfg, err)) {
            err += " (at " + path + ":" + std::to_string(lineNo) + ")";
            return false;
        }
    }
    return true;
}

void applyEnvOverrides(ServerConfig& cfg) {
    auto readEnv = [](const char* name) -> std::string {
        const char* v = std::getenv(name);
        return (v != nullptr) ? std::string(v) : std::string();
    };

    std::string dummyErr;
    if (std::string v = readEnv("PORT"); !v.empty()) applyKeyValue("port", v, cfg, dummyErr);
    if (std::string v = readEnv("IO_THREADS"); !v.empty()) {
        applyKeyValue("io_threads", v, cfg, dummyErr);
    } else if (std::string w = readEnv("WORKERS"); !w.empty()) {
        applyKeyValue("io_threads", w, cfg, dummyErr);
    }
    if (std::string v = readEnv("CONN_TIMEOUT"); !v.empty()) applyKeyValue("timeout", v, cfg, dummyErr);
    if (std::string v = readEnv("MAX_CONNS"); !v.empty()) applyKeyValue("max_conns", v, cfg, dummyErr);
    if (std::string v = readEnv("STATIC_DIR"); !v.empty()) cfg.staticDir = v;
    if (std::string v = readEnv("LOG_LEVEL"); !v.empty()) cfg.logLevel = v;
    if (std::string v = readEnv("LOG_FILE"); !v.empty()) cfg.logFile = v;
    if (std::string v = readEnv("ACCESS_LOG"); !v.empty()) applyKeyValue("access_log", v, cfg, dummyErr);
}

}  // namespace

void printUsage(const char* progName) {
    std::cout
        << "cpp-epoll-server v" << kServerVersion << " - High-Performance Linux C++17 HTTP/1.1 Server\n\n"
        << "Usage: " << progName << " [options]\n\n"
        << "Options:\n"
        << "  -c, --config <path>      Load key=value configuration file\n"
        << "  -p, --port <1..65535>    Listening port (default: 8080)\n"
        << "  -t, --threads <0..256>   SubReactor IO threads, 0=auto CPU cores (default: 0)\n"
        << "      --timeout <sec>      Idle connection timeout in seconds (default: 10)\n"
        << "      --max-conns <n>      Max concurrent active connections (default: 10000)\n"
        << "  -d, --static-dir <dir>   Static resource root directory (default: ./www)\n"
        << "      --log-level <lvl>    DEBUG | INFO | WARN | ERROR (default: INFO)\n"
        << "      --log-file <path>    Async rolling log file path (default: stdout only)\n"
        << "      --access-log         Enable Nginx-style async HTTP access log\n"
        << "      --no-access-log      Disable HTTP access log (default)\n"
        << "  -v, --version            Show version information\n"
        << "  -h, --help               Show this help message\n\n"
        << "Precedence: CLI flags > Environment variables > Config file > Defaults\n";
}

bool loadServerConfig(int argc, char* argv[], ServerConfig& out, std::string& errMsg) {
    // 1. 预扫描 --help / --version / --config
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            out.showHelp = true;
            return true;
        }
        if (arg == "-v" || arg == "--version") {
            out.showVersion = true;
            return true;
        }
        if (arg == "-c" || arg == "--config") {
            if (i + 1 >= argc) {
                errMsg = "Option " + arg + " requires a file path";
                return false;
            }
            out.configPath = argv[++i];
        }
    }

    // 2. 加载配置文件（如指定）
    if (!out.configPath.empty()) {
        if (!loadConfigFile(out.configPath, out, errMsg)) {
            return false;
        }
    }

    // 3. 环境变量覆盖配置文件
    applyEnvOverrides(out);

    // 4. 命令行参数最高优先级覆盖
    auto requireValue = [&](int& idx, const std::string& opt, std::string& val) -> bool {
        if (idx + 1 >= argc) {
            errMsg = "Option " + opt + " requires an argument";
            return false;
        }
        val = argv[++idx];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string val;
        if (arg == "-c" || arg == "--config") {
            ++i;  // 已在步骤 2 加载
        } else if (arg == "-p" || arg == "--port") {
            if (!requireValue(i, arg, val) || !applyKeyValue("port", val, out, errMsg)) return false;
        } else if (arg == "-t" || arg == "--threads") {
            if (!requireValue(i, arg, val) || !applyKeyValue("io_threads", val, out, errMsg)) return false;
        } else if (arg == "--timeout") {
            if (!requireValue(i, arg, val) || !applyKeyValue("timeout", val, out, errMsg)) return false;
        } else if (arg == "--max-conns") {
            if (!requireValue(i, arg, val) || !applyKeyValue("max_conns", val, out, errMsg)) return false;
        } else if (arg == "-d" || arg == "--static-dir") {
            if (!requireValue(i, arg, val)) return false;
            out.staticDir = val;
        } else if (arg == "--log-level") {
            if (!requireValue(i, arg, val)) return false;
            out.logLevel = val;
        } else if (arg == "--log-file") {
            if (!requireValue(i, arg, val)) return false;
            out.logFile = val;
        } else if (arg == "--access-log") {
            out.accessLog = true;
        } else if (arg == "--no-access-log") {
            out.accessLog = false;
        } else {
            errMsg = "Unknown argument: " + arg + " (use --help for usage)";
            return false;
        }
    }

    return true;
}
