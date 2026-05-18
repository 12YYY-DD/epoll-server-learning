#include "http_request.h"

HttpRequest parseRequest(const string& request){
    istringstream ss(request);// 把请求字符串放到字符串流中，方便逐行读取
    string line;
    getline(ss, line);// 读取请求行

    //去除请求行末尾的 \r
    if(!line.empty() && line.back() == '\r'){
        line.pop_back();
    }
    // 解析请求行，提取方法、路径和版本
    istringstream requestLine(line);
    HttpRequest req;// 创建 HttpRequest 对象
    requestLine >> req.method >> req.path >> req.version;

    //解析Headers
    while(getline(ss, line)){
        if(line.empty() || line == "\r"){
            break;// 遇到空行，说明头部信息结束了，退出循环
        }
        if(!line.empty() && line.back() == '\r'){// 逐行读取头部信息，直到遇到空行（\r）为止
            line.pop_back();
        }
        string key, value;
        size_t pos = line.find(":");// 查找冒号的位置，分割键和值
        if(pos != string::npos){// 如果找到了冒号，说明这一行是一个合法的头部信息
            key = line.substr(0, pos);// 提取键
            value = line.substr(pos + 1);// 提取值
            if(!value.empty() && value[0] == ' '){// 去除值前面的空格
                value.erase(0,1);
            }
            req.headers[key] = value;// 把键值对存到 HttpRequest 对象的 headers 中
        }
       
    }

    return req;

}