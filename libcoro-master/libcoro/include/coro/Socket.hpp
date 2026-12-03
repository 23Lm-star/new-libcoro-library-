/**
 * @file Socket.hpp
 * @brief 协程化 TCP Socket 的声明
 *
 * Socket 在保留阻塞式读写 API 的同时，底层用 IOCP/kqueue 做异步 IO，
 * 让每个“阻塞”调用其实只是挂起当前协程、把线程让给调度器，从而实现
 * 高并发网络服务而无需每连接一线程。
 *
 * 主要能力：
 *   - 连接：connect / connectWithTimeout；
 *   - 服务端：bind / listen / accept / acceptWithTimeout；
 *   - 读写：read / write / readAll / writeAll（保证读满/写满）；
 *   - 行/消息：readLine / writeMessage / readMessage（带 4 字节长度前缀）；
 *   - 各类 *WithTimeout 变体，超时抛 SocketTimeoutException。
 *
 * SocketAddr 封装主机+端口到 sockaddr_in 的转换（支持域名解析）。
 */

#pragma once

#include "coro/Common.hpp"
#include "coro/Time.hpp"

namespace coro {

// 地址封装：主机字符串（IP 或域名）+ 端口
class SocketAddr {
public:
    // 构造：host 可以是点分十进制 IPv4，也可以是域名（首次转换时才解析，见 sockaddr()）
    //   port 为 0 表示由系统分配（服务端 bind 时常用）
    SocketAddr(std::string const& host, short port) : host_(host), port_(port) {}
    struct sockaddr_in sockaddr() const;   // 转成 sockaddr_in（含域名解析）
    struct in_addr inaddr() const;         // 解析出 in_addr
    std::string const& host() const { return host_; }   // 取原始主机串（未解析的原文）
    short port() const { return port_; }                // 取端口（主机字节序，非网络字节序）

private:
    std::string host_;   // 主机：IP 文本或域名
    short port_;         // 端口：主机字节序
};

// 对端关闭时抛出（简单标记类型，无消息）
// 与 SocketTimeoutException 区分开：这是「连接确实断了」，不是「等太久了」
class SocketCloseException {
public:
    SocketCloseException() {}
};

// socket 操作超时时抛出
class SocketTimeoutException : public std::runtime_error {
public:
    SocketTimeoutException() : std::runtime_error("socket operation timed out") {}
};

#ifdef _WIN32
typedef SOCKET SocketHandle;     // Windows 用 SOCKET
#else
typedef int SocketHandle;        // Unix 用 int fd
#endif

/**
 * @brief 协程化 TCP 套接字。
 *
 * 读写方法都是「协程级阻塞」：内部先向系统提交异步 IO，再 block() 当前协程，
 * 由 Hub::poll() 在 IO 完成后 unblock() 唤醒。因此调用方看到的是同步语义，
 * 但线程不会被占住——同一线程可以承载成千上万个连接。
 *
 * 异常约定：
 *   - 对端正常关闭（读到 0 字节）→ 抛 SocketCloseException；
 *   - *WithTimeout 系列超时 → 抛 SocketTimeoutException；
 *   - 其他系统错误 → 抛 std::runtime_error（携带 WSAGetLastError / errno）。
 */
class Socket {
public:
    // 构造：只创建句柄，不绑定地址
    //   type     : SOCK_STREAM（TCP）/ SOCK_DGRAM（UDP），默认 TCP
    //   protocol : 一般传 IPPROTO_TCP，与 type 匹配
    //   注意：构造失败（句柄无效）会抛 std::runtime_error
    Socket(int type=SOCK_STREAM, int protocol=IPPROTO_TCP);
    virtual ~Socket() { close(); }                    // 析构：自动 close，重复 close 是安全的
    void bind(SocketAddr const& addr);                // 绑定地址
    void listen(int backlog);                         // 监听
    void shutdown(int how);                           // 关闭读写方向（SHUT_RD/WR/RW）
    void close();                                     // 关闭套接字
    virtual void connect(SocketAddr const& addr);     // 连接对端（阻塞式协程）
    virtual Ptr<Socket> accept();                     // 接受一个连接
    virtual ssize_t write(char const* buf, size_t len, int flags=0);  // 写（可能只写一部分）
    virtual ssize_t read(char* buf, size_t len, int flags=0);         // 读（可能只读一部分）
    // 带超时连接：timeout 内连不上则抛 SocketTimeoutException（底层会取消挂起的连接请求）
    void connectWithTimeout(SocketAddr const& addr, Time const& timeout);
    // 带超时 accept：timeout 内没有新连接则抛 SocketTimeoutException
    Ptr<Socket> acceptWithTimeout(Time const& timeout);
    // 带超时写：timeout 内没写成功则抛 SocketTimeoutException；返回值可能小于 len
    ssize_t writeWithTimeout(char const* buf, size_t len, Time const& timeout, int flags=0);
    // 带超时读：timeout 内没读到数据则抛 SocketTimeoutException；返回值可能小于 len
    ssize_t readWithTimeout(char* buf, size_t len, Time const& timeout, int flags=0);
    void writeAll(char const* buf, size_t len, int flags=0);          // 写满指定长度
    void readAll(char* buf, size_t len, int flags=0);                 // 读满指定长度
    std::string readLine(size_t maxLen=4096);                         // 读到 '\n'
    // 带超时读一行：超时抛 SocketTimeoutException；maxLen 是单行上限，超出即返回已有内容
    std::string readLineWithTimeout(Time const& timeout, size_t maxLen=4096);
    void writeMessage(std::string const& message);                    // 写“4 字节长度 + 内容”
    std::string readMessage(size_t maxLen=1024 * 1024);               // 读“4 字节长度 + 内容”
    // 带超时写消息：整个写入过程共用 timeout
    void writeMessageWithTimeout(std::string const& message, Time const& timeout);
    // 带超时读消息：整个读取过程共用 timeout
    std::string readMessageWithTimeout(Time const& timeout, size_t maxLen=1024 * 1024);
    std::string readMessageWithTimeout(Time const& readTimeout, Time const& messageTimeout,
                                       size_t maxLen=1024 * 1024);    // 分段超时：读长度超时 + 整消息超时
    int fileno() const;                                               // 取底层句柄
    void setsockopt(int level, int option, int value);               // 设置 socket 选项

protected:
    Socket(SocketHandle sd, char const* bogus);   // 用已有句柄构造（accept 出来的子套接字用）
    // 平台相关的原始 accept：只做系统调用与错误判断，不涉及协程阻塞与超时
    //   返回新建的已连接句柄；失败抛异常
    SocketHandle acceptRaw();

private:
#ifdef _WIN32
    Ptr<Socket> acceptWithTimeoutWin(Time const& timeout);  // Windows 专用带超时 accept
    void markPendingAcceptClosed();                          // 标记挂起的 accept 为本地关闭
#endif
    // 「消息读」互斥：readMessage 需要连续读满 4 字节头 + 正文，期间不能被别的协程插进来读，
    // 否则字节流会被切碎、错位。这两个函数用 messageReadReady_ 事件实现协程级互斥。
    void lockMessageRead();      // 串行化“消息读”（防止多协程交错读同一 socket）
    void unlockMessageRead();    // 释放读互斥并唤醒下一个等待者
    // 同上，针对整条消息的连续写（4 字节头 + 正文必须原子地写完）
    void lockMessageWrite();     // 串行化“消息写”
    void unlockMessageWrite();   // 释放写互斥并唤醒下一个等待者

    SocketHandle sd_;                    // 底层套接字句柄
    Ptr<Event> messageReadReady_;        // 读互斥事件
    Ptr<Event> messageWriteReady_;       // 写互斥事件
    bool messageReadBusy_;               // 是否有协程正在读消息
    bool messageWriteBusy_;              // 是否有协程正在写消息
#ifdef _WIN32
    void* pendingAccept_;                // 挂起的 accept 状态指针（用于超时取消）
#endif
};

}
