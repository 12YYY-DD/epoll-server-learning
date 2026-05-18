#pragma once
#include <string>
#include <unordered_map>
#include <sstream>
using namespace std;

class HttpRequest {
public:
    string method;
    string path;
    string version;
    unordered_map<string, string> headers;
};

HttpRequest parseRequest(const string& request);// 解析 HTTP 请求，提取方法、路径、版本和头部信息