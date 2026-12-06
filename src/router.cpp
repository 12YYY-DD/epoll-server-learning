#include "router.h"

#include "utils.h"

#include <climits>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

bool hasUnsafePathSegment(const std::string& path) {
    if (path.empty() || path[0] != '/') {
        return true;
    }
    if (path.find('\0') != std::string::npos || path.find('\\') != std::string::npos) {
        return true;
    }
    size_t pos = 0;
    while (pos < path.size()) {
        size_t slash = path.find('/', pos);
        std::string seg = (slash == std::string::npos)
                              ? path.substr(pos)
                              : path.substr(pos, slash - pos);
        if (seg == "..") {
            return true;
        }
        if (slash == std::string::npos) {
            break;
        }
        pos = slash + 1;
    }
    return false;
}

}  // namespace

void Router::get(const std::string& path, Handler handler) {
    addRoute("GET", path, std::move(handler));
}

void Router::post(const std::string& path, Handler handler) {
    addRoute("POST", path, std::move(handler));
}

void Router::addRoute(const std::string& method, const std::string& path, Handler handler) {
    routes_[path][method] = std::move(handler);
}

bool Router::setStaticDir(const std::string& dir) {
    char resolved[PATH_MAX];
    if (::realpath(dir.c_str(), resolved) == nullptr) {
        logMsg(LogLevel::WARN, "Static dir not found or inaccessible: " + dir);
        canonicalStaticRoot_.clear();
        return false;
    }
    struct stat st{};
    if (::stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        logMsg(LogLevel::WARN, "Static path is not a directory: " + std::string(resolved));
        canonicalStaticRoot_.clear();
        return false;
    }
    canonicalStaticRoot_ = resolved;
    while (canonicalStaticRoot_.size() > 1 && canonicalStaticRoot_.back() == '/') {
        canonicalStaticRoot_.pop_back();
    }
    logMsg(LogLevel::INFO, "Static root configured: " + canonicalStaticRoot_);
    return true;
}

std::string Router::mimeType(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) {
        return "application/octet-stream";
    }
    std::string ext = toLowerAscii(path.substr(dot));
    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".txt" || ext == ".md") return "text/plain; charset=utf-8";
    if (ext == ".xml") return "application/xml; charset=utf-8";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".wasm") return "application/wasm";
    if (ext == ".pdf") return "application/pdf";
    return "application/octet-stream";
}

bool Router::serveStatic(const HttpRequest& req, HttpResponse& resp) const {
    if (canonicalStaticRoot_.empty()) {
        return false;
    }

    // 第一道防线：拦截明显的 .. / \ / \0 目录穿越尝试
    if (hasUnsafePathSegment(req.path)) {
        resp.setError(403, "Forbidden path");
        return true;
    }

    std::string relPath = req.path;
    if (relPath == "/" || relPath.back() == '/') {
        relPath += "index.html";
    }

    std::string candidate = canonicalStaticRoot_ + relPath;
    char resolved[PATH_MAX];
    if (::realpath(candidate.c_str(), resolved) == nullptr) {
        return false;
    }

    std::string canonicalFile(resolved);
    std::string allowedPrefix = (canonicalStaticRoot_ == "/")
                                    ? "/"
                                    : (canonicalStaticRoot_ + "/");

    // 第二道防线：realpath 规范路径校验，防止符号链接逃逸和编码绕过
    if (canonicalFile.rfind(allowedPrefix, 0) != 0) {
        resp.setError(403, "Access denied outside static root");
        return true;
    }

    // 第三道防线：open + fstat 避免 stat 与 open 之间的 TOCTOU 竞态，并用 sendfile 零拷贝发送
    int fd = ::open(canonicalFile.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        resp.setError(403, "Failed to open file");
        return true;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return false;
    }

    if (S_ISDIR(st.st_mode)) {
        ::close(fd);
        std::string idxCandidate = canonicalFile + "/index.html";
        if (::realpath(idxCandidate.c_str(), resolved) == nullptr) {
            resp.setError(403, "Directory listing is forbidden");
            return true;
        }
        canonicalFile = resolved;
        if (canonicalFile.rfind(allowedPrefix, 0) != 0) {
            resp.setError(403, "Access denied");
            return true;
        }
        fd = ::open(canonicalFile.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            resp.setError(403, "Failed to open index file");
            return true;
        }
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            resp.setError(403, "Access denied");
            return true;
        }
    } else if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        resp.setError(403, "Unsupported file type");
        return true;
    }

    size_t fileSize = st.st_size > 0 ? static_cast<size_t>(st.st_size) : 0;
    resp.setStatus(200);
    resp.setHeader("Content-Type", mimeType(canonicalFile));
    resp.setHeader("X-Content-Type-Options", "nosniff");

    if (req.method == "HEAD" || fileSize == 0) {
        // HEAD 或空文件无需保持文件句柄打开，直接设置 Content-Length 即可
        ::close(fd);
        resp.setHeader("Content-Length", std::to_string(fileSize));
        resp.setBody("");
        if (req.method == "HEAD") {
            resp.setHeadOnly(true);
        }
    } else {
        // 移交给 RAII FileHandle，后续在 SubReactor 中通过内核 sendfile() 零拷贝发送
        resp.setFile(std::make_shared<FileHandle>(fd), fileSize);
    }
    return true;
}

void Router::dispatch(const HttpRequest& req, HttpResponse& resp) const {
    resp.setKeepAlive(req.isKeepAlive());

    // 1. 优先匹配动态路由
    auto pathIt = routes_.find(req.path);
    if (pathIt != routes_.end()) {
        const auto& methods = pathIt->second;
        auto methodIt = methods.find(req.method);
        bool isHeadFallback = false;
        if (methodIt == methods.end() && req.method == "HEAD") {
            methodIt = methods.find("GET");
            isHeadFallback = (methodIt != methods.end());
        }

        if (methodIt != methods.end()) {
            try {
                methodIt->second(req, resp);
                if (isHeadFallback) {
                    resp.setHeadOnly(true);
                }
            } catch (const std::exception& ex) {
                logMsg(LogLevel::ERROR, std::string("Route handler exception: ") + ex.what());
                resp.setError(500, "Internal Server Error");
            } catch (...) {
                logMsg(LogLevel::ERROR, "Route handler unknown exception");
                resp.setError(500, "Internal Server Error");
            }
            return;
        }

        std::string allow;
        for (const auto& kv : methods) {
            if (!allow.empty()) allow += ", ";
            allow += kv.first;
        }
        resp.setError(405, "Method " + req.method + " is not allowed on " + req.path);
        resp.setHeader("Allow", allow);
        return;
    }

    // 2. GET / HEAD 回退到零拷贝静态文件服务
    if (req.method == "GET" || req.method == "HEAD") {
        if (serveStatic(req, resp)) {
            return;
        }
    }

    // 3. 均未命中 -> 404 Not Found
    resp.setError(404, "Resource not found: " + req.path);
}
