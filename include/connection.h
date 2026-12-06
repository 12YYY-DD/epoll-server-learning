#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <sys/types.h>

#include "http_request.h"
#include "http_response.h"

// 待发送单元：先发送内存字节（动态响应或 HTTP 响应头），再按需用 sendfile() 零拷贝发送文件内容
struct WriteChunk {
    std::string data;                  // 内存待发字节（下标 memOffset 推进，避免 erase 引发 memmove）
    size_t memOffset = 0;
    std::shared_ptr<FileHandle> file;  // 可选零拷贝文件句柄（发完弹出自动 close）
    off_t fileOffset = 0;
    size_t fileRemaining = 0;
    bool closeAfter = false;           // 本响应发送完毕后主动关闭连接（短连接 / 协议错误）

    bool empty() const {
        return memOffset >= data.size() && (file == nullptr || fileRemaining == 0);
    }
};

class Connection {
public:
    int fd;
    uint64_t id;
    std::string peerIp;                  // 客户端 IP（供 Access Log 记录）
    std::string buffer;                  // 读缓冲区
    std::deque<WriteChunk> writeQueue;   // 混合内存 + sendfile 零拷贝待发送队列
    bool writing;                        // 当前是否已在 epoll 注册 EPOLLOUT
    bool closed;                         // 连接是否已关闭
    bool stopReading;                    // 收到 Connection: close 或协议错误后停止解析后续请求
    std::chrono::steady_clock::time_point lastActive;

    // 连接专属 HTTP 状态机解析器（支持半包断点续解析）
    HttpRequestParser parser;

    Connection(int fd_, uint64_t id_, std::string peerIp_ = "");
};
