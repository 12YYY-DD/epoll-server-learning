#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>

class HttpResponse {
public:
    void setStatus(int code, const std::string& message = "");
    void setHeader(const std::string& key, const std::string& value);
    void setBody(std::string body);
    void setKeepAlive(bool keepAlive);
    void setHeadOnly(bool headOnly);

    int statusCode() const { return statusCode_; }
    bool isKeepAlive() const { return keepAlive_; }
    size_t bodySize() const { return body_.size(); }

    void setText(int code, std::string text);
    void setJson(int code, std::string json);
    void setHtml(int code, std::string html);
    void setError(int code, const std::string& detail = "");

    std::string toString() const;

    static std::string reasonPhrase(int code);

private:
    int statusCode_ = 200;
    std::string statusMessage_ = "OK";
    std::string body_;
    bool keepAlive_ = true;
    bool headOnly_ = false;
    std::unordered_map<std::string, std::string> headers_;
};
