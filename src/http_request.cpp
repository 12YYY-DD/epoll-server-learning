#include "http_request.h"

#include <sstream>

HttpRequest parseRequest(const std::string& request) {
    std::istringstream ss(request);
    std::string line;
    std::getline(ss, line);

    // 去除请求行末尾的 \r
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }

    std::istringstream requestLine(line);
    HttpRequest req;
    requestLine >> req.method >> req.path >> req.version;

    // 解析 Headers
    while (std::getline(ss, line)) {
        if (line.empty() || line == "\r") {
            break;
        }
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        size_t pos = line.find(':');
        if (pos != std::string::npos) {
            std::string key = line.substr(0, pos);
            std::string value = line.substr(pos + 1);
            if (!value.empty() && value[0] == ' ') {
                value.erase(0, 1);
            }
            req.headers[key] = value;
        }
    }

    return req;
}
