#include "async_logger.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

void AsyncLogger::FixedBuffer::append(const char* src, size_t n) {
    if (n > avail()) {
        n = avail();
    }
    if (n > 0) {
        std::memcpy(data + len, src, n);
        len += n;
    }
}

AsyncLogger& AsyncLogger::instance() {
    static AsyncLogger logger;
    return logger;
}

AsyncLogger::~AsyncLogger() {
    stop();
}

void AsyncLogger::start(const std::string& filePath,
                        bool mirrorStdout,
                        int flushIntervalMs,
                        size_t rollBytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_.load(std::memory_order_relaxed)) {
        return;
    }
    filePath_ = filePath;
    mirrorStdout_ = mirrorStdout;
    flushIntervalMs_ = flushIntervalMs > 0 ? flushIntervalMs : 1000;
    rollBytes_ = rollBytes > 0 ? rollBytes : kDefaultRollBytes;

    currentBuffer_ = std::make_unique<FixedBuffer>();
    nextBuffer_ = std::make_unique<FixedBuffer>();
    fullBuffers_.clear();
    fullBuffers_.reserve(16);

    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&AsyncLogger::backendLoop, this);
}

void AsyncLogger::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.load(std::memory_order_relaxed)) {
            return;
        }
        running_.store(false, std::memory_order_release);
    }
    cv_.notify_one();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AsyncLogger::append(const char* data, size_t len) {
    if (data == nullptr || len == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        // 异步线程尚未启动或已退出时，降级直接写标准输出避免丢关键启停日志
        std::fwrite(data, 1, len, stdout);
        std::fflush(stdout);
        return;
    }

    size_t offset = 0;
    while (offset < len) {
        size_t remain = len - offset;
        if (currentBuffer_->avail() >= remain) {
            currentBuffer_->append(data + offset, remain);
            return;
        }

        // 先填满当前缓冲再切换
        if (currentBuffer_->avail() > 0) {
            size_t part = currentBuffer_->avail();
            currentBuffer_->append(data + offset, part);
            offset += part;
        }

        fullBuffers_.push_back(std::move(currentBuffer_));
        if (nextBuffer_) {
            currentBuffer_ = std::move(nextBuffer_);
        } else {
            // 突发极端流量两块缓冲都写满时，临时扩容（后端写完后会丢弃多余块防止内存常驻膨胀）
            currentBuffer_ = std::make_unique<FixedBuffer>();
        }
        cv_.notify_one();
    }
}

void AsyncLogger::writeChunks(const std::vector<BufferPtr>& chunks,
                              std::FILE*& fp,
                              size_t& writtenBytes,
                              size_t& rollIndex) {
    for (const auto& buf : chunks) {
        if (!buf || buf->len == 0) {
            continue;
        }
        if (mirrorStdout_) {
            std::fwrite(buf->data, 1, buf->len, stdout);
        }
        if (!filePath_.empty()) {
            if (fp != nullptr && writtenBytes + buf->len > rollBytes_) {
                std::fflush(fp);
                std::fclose(fp);
                fp = nullptr;
                writtenBytes = 0;
                ++rollIndex;
            }
            if (fp == nullptr) {
                std::string targetPath = (rollIndex == 0)
                                             ? filePath_
                                             : (filePath_ + "." + std::to_string(rollIndex));
                fp = std::fopen(targetPath.c_str(), "ab");
            }
            if (fp != nullptr) {
                writtenBytes += std::fwrite(buf->data, 1, buf->len, fp);
            }
        }
    }
    if (mirrorStdout_) {
        std::fflush(stdout);
    }
    if (fp != nullptr) {
        std::fflush(fp);
    }
}

void AsyncLogger::backendLoop() {
    BufferPtr backup1 = std::make_unique<FixedBuffer>();
    BufferPtr backup2 = std::make_unique<FixedBuffer>();
    std::vector<BufferPtr> buffersToWrite;
    buffersToWrite.reserve(16);

    std::FILE* fp = nullptr;
    size_t writtenBytes = 0;
    size_t rollIndex = 0;

    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (fullBuffers_.empty() && running_.load(std::memory_order_acquire)) {
                cv_.wait_for(lock, std::chrono::milliseconds(flushIntervalMs_), [this]() {
                    return !fullBuffers_.empty() || !running_.load(std::memory_order_acquire);
                });
            }

            // 即使 currentBuffer 未满，超时或停止时也把现有数据换出来刷盘
            if (currentBuffer_ && currentBuffer_->len > 0) {
                fullBuffers_.push_back(std::move(currentBuffer_));
                currentBuffer_ = std::move(backup1);
            }
            if (!nextBuffer_ && backup2) {
                nextBuffer_ = std::move(backup2);
            }

            buffersToWrite.swap(fullBuffers_);
            if (buffersToWrite.empty() && !running_.load(std::memory_order_acquire)) {
                break;
            }
        }

        // 无锁区域：批量落盘，完全不阻塞前端网络 I/O 线程
        // 极端堆积保护：如果积压超过 25 块（>1.6MB），丢弃中间陈旧块保留最新与告警
        if (buffersToWrite.size() > 25) {
            const char* dropMsg = "[WARN] AsyncLogger dropped overflow log buffers\n";
            if (mirrorStdout_) {
                std::fwrite(dropMsg, 1, std::strlen(dropMsg), stdout);
            }
            buffersToWrite.erase(buffersToWrite.begin() + 2, buffersToWrite.end());
        }

        writeChunks(buffersToWrite, fp, writtenBytes, rollIndex);

        // 复用前两块内存缓冲，避免高频 new/delete
        if (buffersToWrite.size() > 2) {
            buffersToWrite.resize(2);
        }
        if (!backup1) {
            if (!buffersToWrite.empty()) {
                backup1 = std::move(buffersToWrite.back());
                buffersToWrite.pop_back();
                backup1->reset();
            } else {
                backup1 = std::make_unique<FixedBuffer>();
            }
        }
        if (!backup2 && !buffersToWrite.empty()) {
            backup2 = std::move(buffersToWrite.back());
            buffersToWrite.pop_back();
            backup2->reset();
        }
        buffersToWrite.clear();
    }

    if (fp != nullptr) {
        std::fflush(fp);
        std::fclose(fp);
        fp = nullptr;
    }
}
