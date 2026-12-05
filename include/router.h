#pragma once

#include <functional>
#include <string>
#include <unordered_map>

#include "http_request.h"
#include "http_response.h"

class Router {
public:
    using Handler = std::function<void(const HttpRequest&, HttpResponse&)>;

    void get(const std::string& path, Handler handler);
    void post(const std::string& path, Handler handler);
    void addRoute(const std::string& method, const std::string& path, Handler handler);

    // 设置静态资源根目录（会用 realpath 规范化以防目录穿越和符号链接逃逸）
    bool setStaticDir(const std::string& dir);
    const std::string& staticDir() const { return canonicalStaticRoot_; }

    // 统一路由分发入口（线程安全：初始化注册完毕后只读访问）
    void dispatch(const HttpRequest& req, HttpResponse& resp) const;

    static std::string mimeType(const std::string& path);

private:
    // path -> (method -> handler)
    std::unordered_map<std::string, std::unordered_map<std::string, Handler>> routes_;
    std::string canonicalStaticRoot_;

    bool serveStatic(const HttpRequest& req, HttpResponse& resp) const;
};
