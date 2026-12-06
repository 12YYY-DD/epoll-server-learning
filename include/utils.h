#pragma once

#include <string>

enum class LogLevel {
    DEBUG = 0,
    INFO = 1,
    WARN = 2,
    ERROR = 3
};

bool setNonBlocking(int fd);
bool isWouldBlock();

void setLogLevel(LogLevel level);
LogLevel getLogLevel();
void initLoggingFromEnv();
void shutdownLogging();
void logMsg(LogLevel level, const std::string& msg);
void log(const std::string& level, const std::string& msg);
