#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Muduo 风格双缓冲异步日志器：
// 前端线程只在极短临界区内向内存块 memcpy，后端线程通过指针 swap 无锁批量刷盘。
class AsyncLogger {
public:
    static constexpr size_t kBufferSize = 64 * 1024;           // 单块 64 KB
    static constexpr size_t kDefaultRollBytes = 10 * 1024 * 1024;  // 10 MB 滚动切分

    static AsyncLogger& instance();

    void start(const std::string& filePath = "",
               bool mirrorStdout = true,
               int flushIntervalMs = 1000,
               size_t rollBytes = kDefaultRollBytes);
    void stop();
    void append(const char* data, size_t len);
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

private:
    struct FixedBuffer {
        char data[kBufferSize];
        size_t len = 0;

        size_t avail() const { return kBufferSize - len; }
        void append(const char* src, size_t n);
        void reset() { len = 0; }
    };

    using BufferPtr = std::unique_ptr<FixedBuffer>;

    AsyncLogger() = default;
    ~AsyncLogger();

    void backendLoop();
    void writeChunks(const std::vector<BufferPtr>& chunks,
                     std::FILE*& fp,
                     size_t& writtenBytes,
                     size_t& rollIndex);

    std::string filePath_;
    bool mirrorStdout_ = true;
    int flushIntervalMs_ = 1000;
    size_t rollBytes_ = kDefaultRollBytes;

    std::atomic<bool> running_{false};
    std::mutex mutex_;
    std::condition_variable cv_;

    BufferPtr currentBuffer_;
    BufferPtr nextBuffer_;
    std::vector<BufferPtr> fullBuffers_;
    std::thread worker_;
};
