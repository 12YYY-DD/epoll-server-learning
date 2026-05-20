#include "http_response.h"

void HttpResponse::setStatus(int code, const string& message){// 设置状态码和状态消息
    statusCode = code;
    statusMessage = message;
}

void HttpResponse::setHeader(const string& key, const string& value){// 设置响应头部信息
    headers[key] = value;
}

void HttpResponse::setBody(const string& body_){// 设置响应体
    body = body_;
}

string HttpResponse::toString(){// 把 HTTP 响应转换成字符串，包含状态行、头部和空行以及响应体
    string response;
    response += "HTTP/1.1 " + to_string(statusCode) + " " + statusMessage + "\r\n";// 状态行
    headers["Content-Length"] = to_string(body.size());// 设置 Content-Length 头部信息
    for (auto& [k, v] : headers) {// 头部信息
        response += k + ": " + v + "\r\n";
    }
    //Header结束
    response += "\r\n";// 空行
    response += body;// 响应体
    return response;
}