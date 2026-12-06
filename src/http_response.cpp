#include "http_response.h"

#include <unistd.h>
#include <utility>

FileHandle::~FileHandle() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::string HttpResponse::reasonPhrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        default:  return "Unknown";
    }
}

void HttpResponse::setStatus(int code, const std::string& message) {
    statusCode_ = code;
    statusMessage_ = message.empty() ? reasonPhrase(code) : message;
}

void HttpResponse::setHeader(const std::string& key, const std::string& value) {
    headers_[key] = value;
}

void HttpResponse::setBody(std::string body) {
    file_.reset();
    fileSize_ = 0;
    body_ = std::move(body);
}

void HttpResponse::setFile(std::shared_ptr<FileHandle> file, size_t fileSize) {
    body_.clear();
    file_ = std::move(file);
    fileSize_ = fileSize;
}

void HttpResponse::setKeepAlive(bool keepAlive) {
    keepAlive_ = keepAlive;
}

void HttpResponse::setHeadOnly(bool headOnly) {
    headOnly_ = headOnly;
}

void HttpResponse::setText(int code, std::string text) {
    setStatus(code);
    setHeader("Content-Type", "text/plain; charset=utf-8");
    setBody(std::move(text));
}

void HttpResponse::setJson(int code, std::string json) {
    setStatus(code);
    setHeader("Content-Type", "application/json; charset=utf-8");
    setBody(std::move(json));
}

void HttpResponse::setHtml(int code, std::string html) {
    setStatus(code);
    setHeader("Content-Type", "text/html; charset=utf-8");
    setBody(std::move(html));
}

void HttpResponse::setError(int code, const std::string& detail) {
    std::string phrase = reasonPhrase(code);
    setStatus(code, phrase);
    setHeader("Content-Type", "text/html; charset=utf-8");
    std::string msg = detail.empty() ? phrase : detail;
    setBody(
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<title>" + std::to_string(code) + " " + phrase + "</title>"
        "<style>body{font-family:system-ui,sans-serif;max-width:600px;margin:80px auto;padding:0 20px;color:#222}"
        "h1{color:#c0392b}hr{border:none;border-top:1px solid #ddd}</style></head>"
        "<body><h1>" + std::to_string(code) + " " + phrase + "</h1>"
        "<p>" + msg + "</p><hr><small>cpp-epoll-server</small></body></html>");
}

std::string HttpResponse::toHeaderString() const {
    std::string response;
    response.reserve(192);
    response += "HTTP/1.1 " + std::to_string(statusCode_) + " " + statusMessage_ + "\r\n";

    bool hasContentLength = false;
    bool hasConnection = false;
    bool hasServer = false;
    for (const auto& kv : headers_) {
        if (kv.first == "Content-Length") hasContentLength = true;
        if (kv.first == "Connection") hasConnection = true;
        if (kv.first == "Server") hasServer = true;
        response += kv.first + ": " + kv.second + "\r\n";
    }
    if (!hasServer) {
        response += "Server: cpp-epoll-server/1.0\r\n";
    }
    if (!hasConnection) {
        response += keepAlive_ ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    }
    if (!hasContentLength) {
        response += "Content-Length: " + std::to_string(contentLength()) + "\r\n";
    }

    response += "\r\n";
    return response;
}

std::string HttpResponse::toString() const {
    std::string response = toHeaderString();
    if (!headOnly_ && !file_) {
        response += body_;
    }
    return response;
}
