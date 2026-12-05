#include "http_request.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>

namespace {

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string trimAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t')) {
        --end;
    }
    return s.substr(start, end - start);
}

void parseQueryString(const std::string& query,
                      std::unordered_map<std::string, std::string>& out) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = (amp == std::string::npos)
                               ? query.substr(pos)
                               : query.substr(pos, amp - pos);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            if (eq == std::string::npos) {
                out[urlDecode(pair, true)] = "";
            } else {
                std::string k = urlDecode(pair.substr(0, eq), true);
                std::string v = urlDecode(pair.substr(eq + 1), true);
                if (!k.empty()) {
                    out[std::move(k)] = std::move(v);
                }
            }
        }
        if (amp == std::string::npos) {
            break;
        }
        pos = amp + 1;
    }
}

}  // namespace

std::string toLowerAscii(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string urlDecode(const std::string& s, bool plusAsSpace) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hexValue(s[i + 1]);
            int lo = hexValue(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (plusAsSpace && s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string HttpRequest::getHeader(const std::string& key) const {
    auto it = headers.find(toLowerAscii(key));
    return (it == headers.end()) ? std::string() : it->second;
}

bool HttpRequest::hasHeader(const std::string& key) const {
    return headers.find(toLowerAscii(key)) != headers.end();
}

bool HttpRequest::isKeepAlive() const {
    std::string conn = toLowerAscii(getHeader("connection"));
    if (!conn.empty()) {
        if (conn.find("close") != std::string::npos) {
            return false;
        }
        if (conn.find("keep-alive") != std::string::npos) {
            return true;
        }
    }
    // RFC 7230: HTTP/1.1 默认长连接，HTTP/1.0 默认短连接
    return version == "HTTP/1.1";
}

void HttpRequest::reset() {
    method.clear();
    rawTarget.clear();
    path.clear();
    query.clear();
    version.clear();
    headers.clear();
    queryParams.clear();
    body.clear();
}

void HttpRequestParser::reset() {
    state_ = HttpParseState::REQUEST_LINE;
    req_.reset();
    contentLength_ = 0;
    totalHeaderBytes_ = 0;
    headerCount_ = 0;
    errorCode_ = 400;
    errorMsg_ = "Bad Request";
}

HttpRequest HttpRequestParser::takeRequest() {
    HttpRequest out = std::move(req_);
    reset();
    return out;
}

void HttpRequestParser::setError(int code, const std::string& msg) {
    state_ = HttpParseState::ERROR;
    errorCode_ = code;
    errorMsg_ = msg;
}

bool HttpRequestParser::parseRequestLine(const std::string& line) {
    size_t sp1 = line.find(' ');
    if (sp1 == std::string::npos || sp1 == 0) {
        setError(400, "Malformed request line");
        return false;
    }
    size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos || sp2 == sp1 + 1) {
        setError(400, "Malformed request line");
        return false;
    }
    // 请求行不应出现多余空格
    if (line.find(' ', sp2 + 1) != std::string::npos) {
        setError(400, "Unexpected spaces in request line");
        return false;
    }

    req_.method = line.substr(0, sp1);
    req_.rawTarget = line.substr(sp1 + 1, sp2 - sp1 - 1);
    req_.version = line.substr(sp2 + 1);

    for (unsigned char c : req_.method) {
        if (!std::isupper(c)) {
            setError(400, "Invalid HTTP method");
            return false;
        }
    }

    if (req_.version != "HTTP/1.1" && req_.version != "HTTP/1.0") {
        if (req_.version.rfind("HTTP/", 0) == 0) {
            setError(505, "HTTP Version Not Supported");
        } else {
            setError(400, "Invalid HTTP version");
        }
        return false;
    }

    if (req_.rawTarget.empty() || req_.rawTarget[0] != '/') {
        setError(400, "Request target must start with '/'");
        return false;
    }

    // 拆分路径与查询参数
    size_t qpos = req_.rawTarget.find('?');
    std::string rawPath;
    if (qpos == std::string::npos) {
        rawPath = req_.rawTarget;
    } else {
        rawPath = req_.rawTarget.substr(0, qpos);
        req_.query = req_.rawTarget.substr(qpos + 1);
        parseQueryString(req_.query, req_.queryParams);
    }

    req_.path = urlDecode(rawPath, false);
    if (req_.path.find('\0') != std::string::npos) {
        setError(400, "Null byte in request path");
        return false;
    }

    return true;
}

bool HttpRequestParser::parseHeaderLine(const std::string& line) {
    ++headerCount_;
    if (headerCount_ > kMaxHeaderCount) {
        setError(431, "Too Many Header Fields");
        return false;
    }

    size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) {
        setError(400, "Malformed header line");
        return false;
    }

    std::string key = toLowerAscii(line.substr(0, colon));
    // RFC 7230: Header 名中不允许空格
    for (unsigned char c : key) {
        if (c <= 0x20 || c >= 0x7f) {
            setError(400, "Invalid header name");
            return false;
        }
    }

    std::string value = trimAscii(line.substr(colon + 1));
    req_.headers[std::move(key)] = std::move(value);
    return true;
}

HttpParseResult HttpRequestParser::parse(std::string& buffer) {
    size_t consumed = 0;

    while (state_ != HttpParseState::FINISH && state_ != HttpParseState::ERROR) {
        if (state_ == HttpParseState::REQUEST_LINE) {
            size_t crlf = buffer.find("\r\n", consumed);
            if (crlf == std::string::npos) {
                if (buffer.size() - consumed > kMaxRequestLineBytes) {
                    setError(414, "URI Too Long");
                    break;
                }
                break;  // 半包，等待更多数据
            }
            size_t lineLen = crlf - consumed;
            if (lineLen > kMaxRequestLineBytes) {
                setError(414, "URI Too Long");
                break;
            }
            std::string line = buffer.substr(consumed, lineLen);
            consumed = crlf + 2;

            if (!parseRequestLine(line)) {
                break;
            }
            state_ = HttpParseState::HEADERS;
        } else if (state_ == HttpParseState::HEADERS) {
            size_t crlf = buffer.find("\r\n", consumed);
            if (crlf == std::string::npos) {
                if (totalHeaderBytes_ + (buffer.size() - consumed) > kMaxHeaderBytes) {
                    setError(431, "Request Header Fields Too Large");
                    break;
                }
                break;  // 半包
            }
            size_t lineLen = crlf - consumed;
            totalHeaderBytes_ += lineLen + 2;
            if (totalHeaderBytes_ > kMaxHeaderBytes) {
                setError(431, "Request Header Fields Too Large");
                break;
            }

            if (lineLen == 0) {
                // 空行标志着 Header 结束
                consumed = crlf + 2;

                // HTTP/1.1 要求必须有 Host 头
                if (req_.version == "HTTP/1.1" && !req_.hasHeader("host")) {
                    setError(400, "Missing Host header");
                    break;
                }

                std::string clStr = req_.getHeader("content-length");
                if (!clStr.empty()) {
                    char* endPtr = nullptr;
                    errno = 0;
                    unsigned long long val = std::strtoull(clStr.c_str(), &endPtr, 10);
                    if (errno != 0 || endPtr == clStr.c_str() || *endPtr != '\0' || clStr[0] == '-') {
                        setError(400, "Invalid Content-Length");
                        break;
                    }
                    if (val > kMaxBodyBytes) {
                        setError(413, "Payload Too Large");
                        break;
                    }
                    contentLength_ = static_cast<size_t>(val);
                }

                if (contentLength_ > 0) {
                    state_ = HttpParseState::BODY;
                } else {
                    state_ = HttpParseState::FINISH;
                }
                continue;
            }

            std::string line = buffer.substr(consumed, lineLen);
            consumed = crlf + 2;
            if (!parseHeaderLine(line)) {
                break;
            }
        } else if (state_ == HttpParseState::BODY) {
            size_t available = buffer.size() - consumed;
            if (available < contentLength_) {
                break;  // 请求体尚未收齐，等待下次 recv
            }
            req_.body.assign(buffer.data() + consumed, contentLength_);
            consumed += contentLength_;
            state_ = HttpParseState::FINISH;
        }
    }

    if (consumed > 0) {
        buffer.erase(0, consumed);
    }

    if (state_ == HttpParseState::ERROR) {
        return HttpParseResult::ERROR;
    }
    if (state_ == HttpParseState::FINISH) {
        return HttpParseResult::COMPLETE;
    }
    return HttpParseResult::INCOMPLETE;
}
