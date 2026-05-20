#pragma once
#include <string>
#include <unordered_map>

using namespace std;

class HttpResponse {
public:
    void setStatus(int code, const string& message);// 设置状态码和状态消息
    void setHeader(const string& key, const string& value);// 设置响应头部信息
    void setBody(const string& body);// 设置响应体
    string toString();// 把 HTTP 响应转换成字符串，包含状态行、头部和空行以及响应体

private:
    int statusCode;// 状态码
    string statusMessage;// 状态消息
    string body;// 响应体
    unordered_map<string, string> headers;// 响应头部信息
};