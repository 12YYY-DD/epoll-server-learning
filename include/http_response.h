#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>

// RAII 文件描述符包装器：确保任何分支或连接异常断连下，sendfile 打开的 fd 都能 100% 自动关闭
class FileHandle {
public:
    explicit FileHandle(int fd) : fd_(fd) {}
    ~FileHandle();

    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;

    int fd() const { return fd_; }
    bool valid() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

class HttpResponse {
public:
    void setStatus(int code, const std::string& message = "");
    void setHeader(const std::string& key, const std::string& value);
    void setBody(std::string body);
    void setFile(std::shared_ptr<FileHandle> file, size_t fileSize);
    void setKeepAlive(bool keepAlive);
    void setHeadOnly(bool headOnly);

    int statusCode() const { return statusCode_; }
    bool isKeepAlive() const { return keepAlive_; }
    bool isHeadOnly() const { return headOnly_; }
    bool hasFile() const { return file_ != nullptr && fileSize_ > 0 && !headOnly_; }
    const std::shared_ptr<FileHandle>& fileHandle() const { return file_; }
    size_t fileSize() const { return fileSize_; }
    size_t contentLength() const { return file_ ? fileSize_ : body_.size(); }

    void setText(int code, std::string text);
    void setJson(int code, std::string json);
    void setHtml(int code, std::string html);
    void setError(int code, const std::string& detail = "");

    // 仅序列化 HTTP 状态行与头部（供 sendfile 零拷贝发送场景使用）
    std::string toHeaderString() const;
    // 序列化完整内存响应（状态行 + 头部 + 内存 Body）
    std::string toString() const;

    static std::string reasonPhrase(int code);

private:
    int statusCode_ = 200;
    std::string statusMessage_ = "OK";
    std::string body_;
    std::shared_ptr<FileHandle> file_;
    size_t fileSize_ = 0;
    bool keepAlive_ = true;
    bool headOnly_ = false;
    std::unordered_map<std::string, std::string> headers_;
};
