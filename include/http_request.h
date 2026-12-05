#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>

enum class HttpParseState {
    REQUEST_LINE,
    HEADERS,
    BODY,
    FINISH,
    ERROR
};

enum class HttpParseResult {
    INCOMPLETE,  // 数据不足，等待下次 recv 续解析
    COMPLETE,    // 一条完整请求已解析完毕
    ERROR        // 请求报文非法或超过安全上限
};

class HttpRequest {
public:
    std::string method;
    std::string rawTarget;  // 原始 URI（含 query），如 /api/echo?name=test
    std::string path;       // URL 解码后的纯路径，如 /api/echo
    std::string query;      // 原始查询串，如 name=test
    std::string version;
    std::unordered_map<std::string, std::string> headers;      // key 统一转为小写
    std::unordered_map<std::string, std::string> queryParams;  // 解码后的查询参数
    std::string body;

    std::string getHeader(const std::string& key) const;
    bool hasHeader(const std::string& key) const;
    bool isKeepAlive() const;
    void reset();
};

class HttpRequestParser {
public:
    // 安全阈值，防止恶意超长报文耗尽内存（OOM）
    static constexpr size_t kMaxRequestLineBytes = 8 * 1024;
    static constexpr size_t kMaxHeaderBytes = 32 * 1024;
    static constexpr size_t kMaxHeaderCount = 100;
    static constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;

    HttpParseResult parse(std::string& buffer);
    const HttpRequest& request() const { return req_; }
    HttpRequest takeRequest();
    int errorStatusCode() const { return errorCode_; }
    const std::string& errorMessage() const { return errorMsg_; }
    void reset();

private:
    HttpParseState state_ = HttpParseState::REQUEST_LINE;
    HttpRequest req_;
    size_t contentLength_ = 0;
    size_t totalHeaderBytes_ = 0;
    size_t headerCount_ = 0;
    int errorCode_ = 400;
    std::string errorMsg_ = "Bad Request";

    bool parseRequestLine(const std::string& line);
    bool parseHeaderLine(const std::string& line);
    void setError(int code, const std::string& msg);
};

std::string toLowerAscii(const std::string& s);
std::string urlDecode(const std::string& s, bool plusAsSpace = false);
