#include "utils.h"

#include <atomic>
#include <cstdlib>
#include <errno.h>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <unistd.h>

namespace {

std::atomic<int> g_logLevel{static_cast<int>(LogLevel::INFO)};
std::mutex g_logMutex;

const char* levelToString(LogLevel level) {
    switch (level) {
        case LogLevel::DEBUG: return "DEBUG";
        case LogLevel::INFO:  return "INFO";
        case LogLevel::WARN:  return "WARN";
        case LogLevel::ERROR: return "ERROR";
    }
    return "INFO";
}

LogLevel stringToLevel(const std::string& s) {
    if (s == "DEBUG" || s == "debug") return LogLevel::DEBUG;
    if (s == "INFO"  || s == "info")  return LogLevel::INFO;
    if (s == "WARN"  || s == "warn")  return LogLevel::WARN;
    if (s == "ERROR" || s == "error") return LogLevel::ERROR;
    return LogLevel::INFO;
}

}  // namespace

bool setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool isWouldBlock() {
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

void setLogLevel(LogLevel level) {
    g_logLevel.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel getLogLevel() {
    return static_cast<LogLevel>(g_logLevel.load(std::memory_order_relaxed));
}

void initLogLevelFromEnv() {
    const char* env = std::getenv("LOG_LEVEL");
    if (env != nullptr && env[0] != '\0') {
        setLogLevel(stringToLevel(env));
    }
}

void logMsg(LogLevel level, const std::string& msg) {
    if (static_cast<int>(level) < g_logLevel.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::ostream& os = (level == LogLevel::ERROR) ? std::cerr : std::cout;
    os << "[" << levelToString(level) << "] " << msg << '\n';
    if (level == LogLevel::ERROR) {
        os.flush();
    }
}

void log(const std::string& level, const std::string& msg) {
    logMsg(stringToLevel(level), msg);
}
