#pragma once

#include <cstddef>
#include <string>

struct ServerConfig {
    int port = 8080;
    size_t ioThreads = 0;          // 0 表示自动匹配 CPU 核心数
    int connTimeoutSec = 10;
    size_t maxConnections = 10000;
    std::string staticDir = "./www";
    std::string logLevel = "INFO";
    std::string logFile = "";
    bool accessLog = false;
    std::string configPath = "";

    // 控制标志：命中 --help 或 --version 时主程序打印后以 0 退出
    bool showHelp = false;
    bool showVersion = false;
};

constexpr const char* kServerVersion = "1.0.0";

// 解析优先级：命令行参数 > 环境变量 > 配置文件 > 默认值
bool loadServerConfig(int argc, char* argv[], ServerConfig& out, std::string& errMsg);
void printUsage(const char* progName);
