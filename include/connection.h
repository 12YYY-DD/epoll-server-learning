#pragma once

#include <chrono>
#include <cstdint>
#include <string>

class Connection {
public:
    int fd;
    uint64_t id;
    std::string buffer;       // 读缓冲区
    std::string writebuffer;  // 写缓冲区（待发送数据）
    bool writing;             // 当前是否已在 epoll 注册 EPOLLOUT
    bool closed;              // 连接是否已关闭，用于配合 weak_ptr 防止异步回调误操作
    std::chrono::steady_clock::time_point lastActive;

    Connection(int fd_, uint64_t id_);
};
