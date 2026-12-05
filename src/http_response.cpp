#include "http_response.h"

void HttpResponse::setStatus(int code, const std::string& message) {
    statusCode = code;
    statusMessage = message;
}

void HttpResponse::setHeader(const std::string& key, const std::string& value) {
    headers[key] = value;
}

void HttpResponse::setBody(const std::string& body_) {
    body = body_;
}

std::string HttpResponse::toString() const {
    std::string response;
    response.reserve(128 + body.size());
    response += "HTTP/1.1 " + std::to_string(statusCode) + " " + statusMessage + "\r\n";

    bool hasContentLength = false;
    for (const auto& kv : headers) {
        if (kv.first == "Content-Length") {
            hasContentLength = true;
        }
        response += kv.first + ": " + kv.second + "\r\n";
    }
    if (!hasContentLength) {
        response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }

    response += "\r\n";
    response += body;
    return response;
}
