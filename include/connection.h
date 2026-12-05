#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <string>

#include "http_request.h"

struct PendingResponse {
    std::string payload;
    bool keepAlive = true;
};

class Connection {
public:
    int fd;
    uint64_t id;
    std::string buffer;       // 读缓冲区
    std::string writebuffer;  // 写缓冲区（待发送数据）
    bool writing;             // 当前是否已在 epoll 注册 EPOLLOUT
    bool closed;              // 连接是否已关闭
    bool stopReading;         // 收到 Connection: close 或协议错误后停止解析后续请求
    bool closeAfterWrite;     // 写缓冲区清空后主动关闭连接
    std::chrono::steady_clock::time_point lastActive;

    // 连接专属 HTTP 状态机解析器（支持半包断点续解析）
    HttpRequestParser parser;

    // HTTP/1.1 流水线保序控制：确保多线程并发处理同一连接的粘包请求时不乱序回包
    uint64_t nextRequestSeq;
    uint64_t nextSendSeq;
    std::map<uint64_t, PendingResponse> reorderResponses;

    Connection(int fd_, uint64_t id_);
};
