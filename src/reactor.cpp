#include "reactor.h"
#include "utils.h"
#include "http_request.h"
#include "http_response.h"

#include <unistd.h>
#include <fcntl.h>
#include <iostream>
#include <arpa/inet.h>
#include <sys/epoll.h>


using namespace std;
typedef uint64_t u64;


Reactor::Reactor(int port): pool(4){// 构造函数，初始化服务器4线程
    sockfd = socket(AF_INET, SOCK_STREAM, 0);
    setNonBlocking(sockfd);// 设置服务器 fd 为非阻塞模式
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    wakeupFd = eventfd(0, EFD_NONBLOCK);// 创建事件 fd，用于唤醒 epoll_wait
    int opt = 1;
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));// 设置地址复用，避免重启服务器时绑定端口失败
    bind(sockfd, (sockaddr*)&addr, sizeof(addr));
    listen(sockfd, 10);

    // 1. 创建 epoll
    epfd = epoll_create(1);

    // 2. 把服务器 fd 加进去
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;// 监听可读事件
    ev.data.fd = sockfd;// 关联服务器 fd
    epoll_ctl(epfd, EPOLL_CTL_ADD, sockfd, &ev);// 把服务器 fd 加入 epoll 监听

    // 把事件 fd 加入 epoll 监听
    epoll_event ev_wakeup{};
    ev_wakeup.events = EPOLLIN | EPOLLET;// 监听可读事件
    ev_wakeup.data.fd = wakeupFd;// 关联事件 fd
    epoll_ctl(epfd, EPOLL_CTL_ADD, wakeupFd, &ev_wakeup);// 把事件 fd 加入 epoll 监听
   

    log("INFO", "Server started");
}

void Reactor:: run(){
    epoll_event events[1024];
    while (true) {
        // 3. 等待事件
        int n = epoll_wait(epfd, events, 1024, 1000);// 等待事件，超时时间 1000ms
        checkTimeouts();// 定期检查连接的超时情况，关闭超时的连接
        handlePendingTasks();// 处理待执行的任务
        for (int i = 0; i < n; i++) {// 遍历发生事件的 fd
            int fd = events[i].data.fd;// 只获取发生事件的 fd

            if (fd != sockfd && (events[i].events & (EPOLLERR | EPOLLHUP))) {// 客户端发生错误或挂起，关闭连接
                closeConnection(fd);
                continue;
            }

            if(fd == wakeupFd){// 事件 fd 有事件，说明有新任务了
                handleWakeup();
                continue;
            }

             if (fd == sockfd) {// 服务器 fd 有事件，说明有新连接
                handleAccept();
            }
            else {// 客户端有事件，说明有数据可读
                if(events[i].events & EPOLLIN){
                    handleRead(fd);
                }
                if(events[i].events & EPOLLOUT){
                    handleWrite(fd);
                }
            }
        }
    }
}

void Reactor:: addTask(function<void()> task){
    {
        lock_guard<mutex> lock(taskMutex);
        pendingTasks.push(task);
    }
    //唤醒 Reactor 让它去处理待执行的任务
    u64 one = 1;
    write(wakeupFd, &one, sizeof(one));// 往事件 fd 写数据，唤醒 epoll_wait 让它去处理待执行的任务
}


void Reactor:: handleAccept(){
    while (true) {
        int connfd = accept(sockfd, nullptr, nullptr);
        if (connfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break; // 没有更多连接了
            } 
            else {
                perror("accept");
                break;
            }
        }
        setNonBlocking(connfd);
        cout << "new client: " << connfd << endl;
        // 创建连接对象并保存
        conns[connfd] = make_shared<Connection>(connfd);
        epoll_event ev_client{};
        ev_client.events = EPOLLIN | EPOLLET;
        ev_client.data.fd = connfd;

        epoll_ctl(epfd, EPOLL_CTL_ADD, connfd, &ev_client);
        log("INFO", "new client fd=" + std::to_string(connfd));
    }
}

void Reactor::handleWrite(int fd){// 处理可写事件，发送数据给客户端
    auto it = conns.find(fd);// 查找连接对象
    if(it == conns.end()){
        log("ERROR", "client fd not found");
        return;
    }
    auto conn = it->second;// 获取连接对象
    while (!conn->writebuffer.empty()) {
        ssize_t n = send(fd, conn->writebuffer.c_str(), conn->writebuffer.size(), 0);
        if(n>0){
            conn->writebuffer.erase(0, n);//删除已发送的数据
        }
        else if(n<0){
            if(errno == EAGAIN || errno == EWOULDBLOCK){
                break;//发送缓冲区满了，等下次可写事件再继续发送
            } 
            else{//发送出错，关闭连接
                closeConnection(fd);
                break;
            }
        }
        conn->lastActive = chrono::steady_clock::now();// 更新上次活跃时间
    } 
    //写完了，取消监听
    if(conn->writebuffer.empty()){
        epoll_event ev{};
        ev.events = EPOLLIN | EPOLLET;// 只监听可读事件
        ev.data.fd = fd;
        epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);// 修改 epoll 监听，取消写事件
    }   
}

void Reactor::handleWakeup(){// 处理事件 fd 的可读事件，说明有新任务了
    u64 val;
    read(wakeupFd, &val, sizeof(val));// 读掉事件 fd 中的数据，清除唤醒状态
    handlePendingTasks();// 处理待执行的任务
}

void Reactor::handleRead(int fd){
    auto it = conns.find(fd);
    if (it == conns.end()) {
        log("ERROR", "fd not found");
        return;
    }
    auto conn = it->second;
    //Connection* conn = conns[fd];// 获取连接对象

    char buf[1024];
    while (true) {
        
        int len = recv(fd, buf, sizeof(buf), 0);

        if (len > 0) {
            //不直接处理存起来
            conn->buffer.append(buf, len);
        }
        else if (len == 0) {// 客户端关闭了连接
            cout << "client closed: " << fd << endl;
            closeConnection(fd);
            return;
        }
        else {// len < 0 出现错误
            if (isWouldBlock()) {
                break; // 数据读完了
            } else {
                closeConnection(fd);
                return;
            }
        }
    }
    //处理buffer中的数据
    size_t pos;// 处理完整的请求
    while((pos = conn->buffer.find("\r\n\r\n")) != string::npos){
        string request = conn->buffer.substr(0, pos + 4);// 提取完整的请求
        conn->buffer.erase(0, pos + 4);
        
        cout<<"完整消息："<<request<<endl;
        int client_fd = fd;// 处理这个请求，模拟业务逻辑
        HttpRequest req = parseRequest(request);// 解析 HTTP 请求，提取方法、路径、版本和头部信息
        cout << req.method << endl;
        cout << req.path << endl;
        cout << req.version << endl;
        for (auto& [k, v] : req.headers) {// 输出请求头部信息
            cout << k << " : " << v << endl;
        }
        //把处理请求的任务提交给线程池
        pool.addTask([this,client_fd,request]{
            auto tid = std::this_thread::get_id();// 获取当前线程 ID

            std::cout << "[START] thread: " << tid 
            << " request: " << request << std::endl;

            //模拟业务处理
            HttpResponse resp;
            resp.setStatus(200, "OK");
            resp.setHeader("Content-Type", "text/html");// 设置响应头部信息
            resp.setBody(
                "<html><body>"
                "<h1>Hello, HTTP_Server!</h1>"
                "</body></html>"
            );
            string response = resp.toString();// 把 HTTP 响应转换成字符串，包含状态行、头部和空行以及响应体
            cout << "response: " << response << endl;

            
            this->addTask([this,client_fd,response]{// 把发送响应的任务提交给 Reactor 处理，发送响应给客户端
                auto tid = std::this_thread::get_id();// 获取当前线程 ID

                std::cout << "[SEND]  thread: " << tid 
                << " response: " << response;
                auto it = conns.find(client_fd);// 查找连接对象
                if(it == conns.end()){
                    log("ERROR", "client fd not found");
                    return;
                }
                auto conn = it->second;// 获取连接对象
                conn->writebuffer += response;// 把响应数据放到连接对象的写缓冲区
                //修改 epoll 监听，增加写事件
                epoll_event ev{};
                if (!conn->writebuffer.empty()) {
                     ev.events = EPOLLIN | EPOLLOUT | EPOLLET;//有数据才监听可写事件，否则只监听可读事件
                }
                else {
                    ev.events = EPOLLIN | EPOLLET;
                }
                ev.data.fd = client_fd;

                epoll_ctl(epfd, EPOLL_CTL_MOD, client_fd, &ev);
            });// 把发送响应的任务提交给线程池
            std::cout << "[END]   thread: " << tid 
            << " request: " << request << std::endl;

        });// 线程池会处理这个任务，发送响应给客户端

        conn->lastActive = chrono::steady_clock::now();// 更新上次活跃时间
    }
}

void Reactor:: handlePendingTasks(){// 处理待执行的任务
    queue <function<void()>> tasks;// 临时队列，减少锁的持有时间
    {
        lock_guard<mutex> lock(taskMutex);
        swap(tasks, pendingTasks);// 交换待执行的任务队列，减少锁的持有时间
    }
    while(!tasks.empty()){

        tasks.front()();// 执行任务
        tasks.pop();// 执行完一个任务就弹出
    }
}

void Reactor:: closeConnection(int fd){// 关闭连接，清理资源
    log("INFO", "close fd=" + std::to_string(fd));
    cout << "close client: " << fd << endl;
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);// 关闭 fd
    close(fd);
    auto it = conns.find(fd);// 查找连接对象
    if(it != conns.end()){// 删除连接对象
        conns.erase(fd);
    }
}

void Reactor:: checkTimeouts(){
    auto now = chrono::steady_clock::now();
    
    for (auto it = conns.begin(); it != conns.end(); ) {
        auto conn = it->second;
        auto duration = chrono::duration_cast<chrono::seconds>(now - conn->lastActive).count();
        if (duration > 10) { // 超过 10 秒没有活动了，认为超时了
            log("INFO", "timeout fd=" + std::to_string(conn->fd));
            int fd = it->first;
            ++it;// 先把迭代器移到下一个位置
            closeConnection(fd);// 关闭超时的连接 
        } 
        else {
            ++it;
        }
    }

}