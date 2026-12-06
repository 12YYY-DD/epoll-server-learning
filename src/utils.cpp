#include "utils.h"

#include "async_logger.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

std::atomic<int> g_logLevel{static_cast<int>(LogLevel::INFO)};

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

long currentTid() {
    thread_local long cachedTid = static_cast<long>(::syscall(SYS_gettid));
    return cachedTid;
}

}  // namespace

bool setNonBlocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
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

void initLogging(const std::string& levelStr, const std::string& logFile) {
    if (!levelStr.empty()) {
        setLogLevel(stringToLevel(levelStr));
    }
    AsyncLogger::instance().start(logFile, /*mirrorStdout=*/true, /*flushIntervalMs=*/500);
}

void initLoggingFromEnv() {
    const char* levelEnv = std::getenv("LOG_LEVEL");
    const char* fileEnv = std::getenv("LOG_FILE");
    initLogging(levelEnv ? std::string(levelEnv) : std::string("INFO"),
                fileEnv ? std::string(fileEnv) : std::string());
}

void shutdownLogging() {
    AsyncLogger::instance().stop();
}

void logMsg(LogLevel level, const std::string& msg) {
    if (static_cast<int>(level) < g_logLevel.load(std::memory_order_relaxed)) {
        return;
    }

    // 轻量时间戳（线程安全 localtime_r）+ 缓存的 Linux 线程 TID
    std::time_t now = std::time(nullptr);
    struct tm tmBuf{};
    localtime_r(&now, &tmBuf);

    char prefix[64];
    int prefixLen = std::snprintf(
        prefix, sizeof(prefix),
        "%04d-%02d-%02d %02d:%02d:%02d [%s] [tid:%ld] ",
        tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
        tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec,
        levelToString(level), currentTid());

    std::string line;
    line.reserve(static_cast<size_t>(prefixLen > 0 ? prefixLen : 0) + msg.size() + 1);
    if (prefixLen > 0) {
        line.append(prefix, static_cast<size_t>(prefixLen));
    }
    line.append(msg);
    line.push_back('\n');

    AsyncLogger::instance().append(line.data(), line.size());
}

void log(const std::string& level, const std::string& msg) {
    logMsg(stringToLevel(level), msg);
}
