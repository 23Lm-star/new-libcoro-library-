/**
 * @file Socket.cpp
 * @brief 协程化 Socket 的跨平台实现
 *
 * 实现 SocketAddr 地址解析、Socket 构造/绑定/监听/关闭、
 * 带超时 IO 的通用框架 runWithTimeout/runVoidWithTimeout（用 Selector 同时等
 * “操作完成”与“超时”两个事件）、行读写、消息读写（4 字节长度前缀）、
 * 以及读写互斥（防止多协程并发读写同一 socket 造成数据交错）。
 * 平台相关的 connect/accept/read/write 在 Socket.win.inl / Socket.osx.inl 中实现。
 */

#include "coro/Common.hpp"
#include "coro/Socket.hpp"
#include "coro/Coroutine.hpp"
#include "coro/Hub.hpp"
#include "coro/Error.hpp"
#include "coro/Selector.hpp"
#include "coro/Diagnostics.hpp"

// 根据平台引入 connect/accept/read/write 的实现
#ifdef __APPLE__
#include "Socket.osx.inl"
#elif defined(_WIN32)
#include "Socket.win.inl"
#else
#include "Socket.linux.inl"
#endif

namespace coro {

namespace {

// 带返回值的异步操作状态：done 事件标志完成，result 存结果，error 存异常
// 用 shared_ptr 持有一份，工作协程与等待方共享（跨协程传递结果与异常）
template <typename T>
struct TimedOperationState {
    // 构造：新建一个从未触发的事件（done），结果用默认值占位
    TimedOperationState() : done(new Event), completed(false), result() {}

    Ptr<Event> done;               // 「操作完成」事件：工作协程结束后 notifyAll
    bool completed;                // 操作是否已收尾（正常结束或抛异常都算）
    T result;                      // 操作返回值（仅 completed 且无 error 时有效）
    std::exception_ptr error;      // 操作抛出的异常，等待方负责重新抛出
};

// 无返回值的异步操作状态（用于 connect 这类 void 操作）
struct TimedVoidOperationState {
    // 构造：只建完成事件，无结果槽
    TimedVoidOperationState() : done(new Event), completed(false) {}

    Ptr<Event> done;               // 「操作完成」事件
    bool completed;                // 操作是否已收尾
    std::exception_ptr error;      // 操作抛出的异常
};

// 通用“带超时执行一次操作”框架：
//  - 启动一个协程执行 operation，完成后置 completed 并 notifyAll(done)；
//  - 启动一个协程 sleep(timeout) 后 notifyAll(timeoutEvent)；
//  - 用 Selector 同时等这两个事件，谁先到谁赢；
//  - 若超时且操作未完成，关闭 socket 强制中止操作，等其收尾后抛超时异常；
//  - 若操作抛异常则重新抛出。
template <typename T, typename Operation>
T runWithTimeout(Socket* socket, Time const& timeout, Operation operation) {
    auto state = std::make_shared<TimedOperationState<T>>();
    Ptr<Event> timeoutEvent(new Event);
    bool timedOut = false;

    start([state, operation]() mutable {           // 工作协程：执行实际操作
        try {
            state->result = operation();
        } catch (...) {
            state->error = std::current_exception();
        }
        state->completed = true;
        state->done->notifyAll();
    });

    start([timeout, timeoutEvent]() {              // 计时协程：到点发超时事件
        sleep(timeout);
        timeoutEvent->notifyAll();
    });

    while (!state->completed && !timedOut) {       // 等二者之一
        Selector()
            .on(state->done, []() {})
            .on(timeoutEvent, [&]() {
                if (!state->completed) {
                    timedOut = true;
                }
            });
    }

    if (timedOut && !state->completed) {           // 超时且操作未完成：关 socket 中止它
        socket->close();
        state->done->wait([&]() { return state->completed; });  // 等工作协程收尾
        throw SocketTimeoutException();
    }
    if (state->error) {                            // 操作本身抛了异常：重抛
        std::rethrow_exception(state->error);
    }
    return state->result;
}

// 无返回值版本的带超时执行（逻辑同上，只是不返回结果）
template <typename Operation>
void runVoidWithTimeout(Socket* socket, Time const& timeout, Operation operation) {
    auto state = std::make_shared<TimedVoidOperationState>();
    Ptr<Event> timeoutEvent(new Event);
    bool timedOut = false;

    start([state, operation]() mutable {
        try {
            operation();
        } catch (...) {
            state->error = std::current_exception();
        }
        state->completed = true;
        state->done->notifyAll();
    });

    start([timeout, timeoutEvent]() {
        sleep(timeout);
        timeoutEvent->notifyAll();
    });

    while (!state->completed && !timedOut) {
        Selector()
            .on(state->done, []() {})
            .on(timeoutEvent, [&]() {
                if (!state->completed) {
                    timedOut = true;
                }
            });
    }
    //检查执行协程和定时协程的进行状态
    if (timedOut && !state->completed) {
        socket->close();
        state->done->wait([&]() { return state->completed; });
        throw SocketTimeoutException();
    }
    if (state->error) {
        std::rethrow_exception(state->error);
    }
}

// 带超时的“写满”：循环 writeWithTimeout 直到 len 字节全部写出
void writeAllWithTimeout(Socket* socket, char const* buf, size_t len, Time const& timeout) {
    while (len > 0) {
        ssize_t bytes = socket->writeWithTimeout(buf, len, timeout);
        if (bytes == 0) {
            throw SocketCloseException();           // 写 0 字节视为对端关闭
        }
        buf += bytes;
        len -= bytes;
    }
}

// 带超时的“读满”：循环 readWithTimeout 直到 len 字节全部读入
void readAllWithTimeout(Socket* socket, char* buf, size_t len, Time const& timeout) {
    while (len > 0) {
        ssize_t bytes = socket->readWithTimeout(buf, len, timeout);
        if (bytes == 0) {
            throw SocketCloseException();
        }
        buf += bytes;
        len -= bytes;
    }
}

// RAII 作用域退出助手：析构时执行给定函数（用于解锁消息读/写）
// 为什么需要它：readMessage/writeMessage 中途可能抛异常（超时、对端关闭），
// 没有 RAII 就会漏解锁，后续协程永久卡在锁上。
class ScopeExit {
public:
    // 构造：接管一个待执行的动作（一般传解锁 lambda）
    explicit ScopeExit(std::function<void()> fn) : fn_(std::move(fn)) {}
    // 析构：执行该动作（不抑制异常；此处的解锁 lambda 不会抛）
    ~ScopeExit() { fn_(); }

private:
    std::function<void()> fn_;   // 作用域退出时要执行的动作
};

}

// 解析主机字符串为 in_addr：先按点分十进制试，失败则走 getaddrinfo 域名解析
struct in_addr SocketAddr::inaddr() const {
    struct in_addr in{0};
    if (host().empty()) {
        return in;                                  // 空主机 → 0.0.0.0
    }
    if (inet_pton(AF_INET, (char*)host().c_str(), &in) == 1) {
        return in;                                  // 本身就是合法 IP
    }
    struct addrinfo* res = 0;
    auto ret = getaddrinfo(host().c_str(), 0, 0, &res);  // 域名解析
    if (ret) {
        throw SystemError(gai_strerrorA(ret));
    }
    for(struct addrinfo* addr = res; addr; addr = addr->ai_next) {
        struct sockaddr_in* sin = (struct sockaddr_in*)addr->ai_addr;
        if (sin->sin_addr.s_addr) {                 // 取第一个非 0 地址
            in = sin->sin_addr;
            freeaddrinfo(res);
            return in;
        }
    }
    freeaddrinfo(res);
    // 解析成功但没有任何非 0 地址：属于环境/输入错误，抛类型化异常而非静默返回 0.0.0.0
    throw SystemError("no addresses found");
}

// 组装 sockaddr_in：AF_INET + 解析出的地址 + 端口（转网络字节序）
struct sockaddr_in SocketAddr::sockaddr() const {
    struct sockaddr_in sin{0};
    sin.sin_family = AF_INET;
    sin.sin_addr = inaddr();
    sin.sin_port = htons(port());
    return sin;
}

// 主构造：创建 socket，Windows 关联到 IOCP，Unix 设置 SO_NOSIGPIPE
Socket::Socket(int type, int protocol)
    : sd_(CORO_INVALID_SOCKET),
      messageReadReady_(new Event),
      messageWriteReady_(new Event),
      messageReadBusy_(false),
      messageWriteBusy_(false)
#ifdef _WIN32
      , pendingAccept_(0)
#endif
{
    hub();                                          // 确保 Hub（及 IO 多路复用句柄）已就绪
    sd_ = socket(AF_INET, type, protocol);
    if(sd_<0) {
        throw SystemError();
    }
#ifdef _WIN32
    if(!CreateIoCompletionPort((HANDLE)sd_, hub()->handle(), 0, 0)) {  // 把 socket 关联到 IOCP
        throw SystemError();
    }
#else
    setsockopt(SOL_SOCKET, SO_NOSIGPIPE, true);     // 写已关闭的 socket 不触发 SIGPIPE
#endif
}

// 用已有句柄构造（accept 出来的子套接字）：同样关联到 IOCP/设置 NOSIGPIPE
Socket::Socket(SocketHandle sd, char const* )
    : sd_(sd),
      messageReadReady_(new Event),
      messageWriteReady_(new Event),
      messageReadBusy_(false),
      messageWriteBusy_(false)
#ifdef _WIN32
      , pendingAccept_(0)
#endif
{
#ifdef _WIN32
    if(!CreateIoCompletionPort((HANDLE)sd_, hub()->handle(), 0, 0)) {
        throw SystemError();
    }
#else
    setsockopt(SOL_SOCKET, SO_NOSIGPIPE, true);
#endif
}

// 接受一个连接：调用平台 acceptRaw 得到句柄，包装成 Socket 返回
Ptr<Socket> Socket::accept() {
    return Ptr<Socket>(new Socket(acceptRaw(), ""));
}

/**
 * @brief 绑定本地地址
 * @param addr 要绑定的地址（host 为空表示 INADDR_ANY，端口 0 表示由系统挑选）
 * @throws SystemError 绑定失败（端口被占用、权限不足等）
 *
 * 服务端流程：Socket 构造 → bind → listen → accept。
 */
void Socket::bind(SocketAddr const& addr) {
    struct sockaddr_in sin = addr.sockaddr();
    if (::bind(sd_, (struct sockaddr*)&sin, sizeof(sin)) < 0) {
        throw SystemError();
    }
}

/**
 * @brief 开始监听
 * @param backlog 已完成三次握手但尚未 accept 的连接的排队上限（取值由系统截断）
 * @throws SystemError 监听失败（通常是没先 bind）
 */
void Socket::listen(int backlog) {
    if (::listen(sd_, backlog)) {
        throw SystemError();
    }
}

/**
 * @brief 设置整型 socket 选项
 * @param level  协议层，如 SOL_SOCKET / IPPROTO_TCP
 * @param option 选项名，如 SO_REUSEADDR / TCP_NODELAY
 * @param value  选项值（本重载只支持整型选项）
 * @throws SystemError 设置失败
 */
void Socket::setsockopt(int level, int option, int value) {
    if (::setsockopt(sd_, level, option, (char*)&value, sizeof(value))) {
        throw SystemError();
    }
}

// 取底层句柄（Windows 为 SOCKET，Unix 为 fd）；已关闭时返回无效值，调用方需自行判断
int Socket::fileno() const {
    return int(sd_);
}

// 无超时写满：循环 write 直到 len 字节全部写出
void Socket::writeAll(char const* buf, size_t len, int flags) {
    while(len > 0) {
        ssize_t bytes = write(buf, len, flags);
        if (bytes == 0) {
            throw SocketCloseException();
        } else if (bytes > 0) {
            buf += bytes;
            len -= bytes;
        } else {
            throw SystemError("unexpected negative byte value");
        }
    }
}

// 带超时连接
void Socket::connectWithTimeout(SocketAddr const& addr, Time const& timeout) {
    runVoidWithTimeout(this, timeout, [this, &addr]() {
        connect(addr);
    });
}

// 带超时 accept：Windows 走专用实现，Unix 复用 runWithTimeout
Ptr<Socket> Socket::acceptWithTimeout(Time const& timeout) {
#ifdef _WIN32
    return acceptWithTimeoutWin(timeout);
#else
    return runWithTimeout<Ptr<Socket>>(this, timeout, [this]() {
        return accept();
    });
#endif
}

/**
 * @brief 带超时的写
 * @param buf     待写数据首地址
 * @param len     期望写入的字节数
 * @param timeout 最长等待时长
 * @param flags   透传给 WSASend/send 的标志
 * @return 实际写入字节数（可能小于 len，调用方需自行续写或用 writeAll）
 * @throws SocketTimeoutException 超时未完成
 * @throws SocketCloseException   对端已关闭
 * @throws SystemError            其他 socket 错误
 *
 * 实现：runWithTimeout 内部起一个工作协程真正执行 write，
 * 再起一个计时协程；两者谁先完成谁赢，超时就 close 掉 socket 强行中止。
 */
ssize_t Socket::writeWithTimeout(char const* buf, size_t len, Time const& timeout, int flags) {
    return runWithTimeout<ssize_t>(this, timeout, [this, buf, len, flags]() {
        return write(buf, len, flags);
    });
}

/**
 * @brief 带超时的读
 * @param buf     接收缓冲区
 * @param len     最多读取的字节数
 * @param timeout 最长等待时长
 * @param flags   透传给 WSARecv/recv 的标志
 * @return 实际读到的字节数（>0 表示读到了数据）
 * @throws SocketTimeoutException 超时未完成
 * @throws SocketCloseException   对端已关闭
 * @throws SystemError            其他 socket 错误
 *
 * 注意：与 writeWithTimeout 一样，超时路径会 close 掉 socket——
 * 超时后这条连接就不可继续使用了。
 */
ssize_t Socket::readWithTimeout(char* buf, size_t len, Time const& timeout, int flags) {
    return runWithTimeout<ssize_t>(this, timeout, [this, buf, len, flags]() {
        return read(buf, len, flags);
    });
}

// 无超时读满：循环 read 直到 len 字节全部读入
void Socket::readAll(char* buf, size_t len, int flags) {
    while(len > 0) {
        ssize_t bytes = read(buf, len, flags);
        if (bytes == 0) {
            throw SocketCloseException();
        } else if (bytes > 0) {
            buf += bytes;
            len -= bytes;
        } else {
            throw SystemError("unexpected negative byte value");
        }
    }
}

// 逐字节读到 '\n' 或 maxLen；对端关闭时若已读到内容则返回，否则抛异常
std::string Socket::readLine(size_t maxLen) {
    std::string line;
    char ch = 0;
    while (line.size() < maxLen) {
        ssize_t bytes = 0;
        try {
            bytes = read(&ch, 1);
        } catch (SocketCloseException const&) {
            if (line.empty()) {
                throw;
            }
            return line;                            // 已读到部分内容，对端关闭：返回已读
        }
        if (bytes == 0) {
            if (line.empty()) {
                throw SocketCloseException();
            }
            return line;
        }
        line.push_back(ch);
        if (ch == '\n') {
            return line;                            // 遇换行：返回一行
        }
    }
    throw std::runtime_error("socket line too long");
}

// 带超时版的逐字节读行
std::string Socket::readLineWithTimeout(Time const& timeout, size_t maxLen) {
    std::string line;
    char ch = 0;
    while (line.size() < maxLen) {
        ssize_t bytes = 0;
        try {
            bytes = readWithTimeout(&ch, 1, timeout);
        } catch (SocketCloseException const&) {
            if (line.empty()) {
                throw;
            }
            return line;
        }
        if (bytes == 0) {
            if (line.empty()) {
                throw SocketCloseException();
            }
            return line;
        }
        line.push_back(ch);
        if (ch == '\n') {
            return line;
        }
    }
    throw std::runtime_error("socket line too long");
}

// 写消息：4 字节网络字节序长度 + 内容。加写锁防多协程交错
void Socket::writeMessage(std::string const& message) {
    lockMessageWrite();
    ScopeExit unlock([this]() { unlockMessageWrite(); });
    if (message.size() > 0xffffffffu) {
        throw std::runtime_error("socket message too large");
    }
    uint32_t len = htonl(static_cast<uint32_t>(message.size()));  // 长度转网络字节序
    writeAll(reinterpret_cast<char const*>(&len), sizeof(len));
    if (!message.empty()) {
        writeAll(message.data(), message.size());
    }
}

// 读消息：先读 4 字节长度，再读对应字节内容。加读锁防多协程交错
std::string Socket::readMessage(size_t maxLen) {
    lockMessageRead();
    ScopeExit unlock([this]() { unlockMessageRead(); });
    uint32_t netLen = 0;
    readAll(reinterpret_cast<char*>(&netLen), sizeof(netLen));
    uint32_t len = ntohl(netLen);                   // 转回主机字节序
    if (len > maxLen) {
        throw std::runtime_error("socket message too large");
    }
    std::string message(len, '\0');
    if (len > 0) {
        readAll(&message[0], len);
    }
    return message;
}

// 带超时写消息
void Socket::writeMessageWithTimeout(std::string const& message, Time const& timeout) {
    lockMessageWrite();
    ScopeExit unlock([this]() { unlockMessageWrite(); });
    if (message.size() > 0xffffffffu) {
        throw std::runtime_error("socket message too large");
    }
    uint32_t len = htonl(static_cast<uint32_t>(message.size()));
    writeAllWithTimeout(this, reinterpret_cast<char const*>(&len), sizeof(len), timeout);
    if (!message.empty()) {
        writeAllWithTimeout(this, message.data(), message.size(), timeout);
    }
}

// 带超时读消息（单超时）
std::string Socket::readMessageWithTimeout(Time const& timeout, size_t maxLen) {
    return readMessageWithTimeout(timeout, timeout, maxLen);
}

// 带分段超时读消息：readTimeout 控制每次 read，messageTimeout 控制整条消息总时长
std::string Socket::readMessageWithTimeout(Time const& readTimeout,
                                           Time const& messageTimeout,
                                           size_t maxLen) {
    return runWithTimeout<std::string>(this, messageTimeout, [this, readTimeout, maxLen]() {
        lockMessageRead();
        ScopeExit unlock([this]() { unlockMessageRead(); });
        uint32_t netLen = 0;
        readAllWithTimeout(this, reinterpret_cast<char*>(&netLen), sizeof(netLen), readTimeout);
        uint32_t len = ntohl(netLen);
        if (len > maxLen) {
            throw std::runtime_error("socket message too large");
        }
        std::string message(len, '\0');
        if (len > 0) {
            readAllWithTimeout(this, &message[0], len, readTimeout);
        }
        return message;
    });
}

// 消息读互斥：有协程正在读则等待，否则占用
void Socket::lockMessageRead() {
    while (messageReadBusy_) {
        messageReadReady_->wait();
    }
    messageReadBusy_ = true;
}

// 释放消息读互斥并唤醒一个等待者
void Socket::unlockMessageRead() {
    messageReadBusy_ = false;
    messageReadReady_->notifyOne();
}

// 消息写互斥
void Socket::lockMessageWrite() {
    while (messageWriteBusy_) {
        messageWriteReady_->wait();
    }
    messageWriteBusy_ = true;
}

// 释放消息写互斥：清除占用标记并唤醒一个正在等待写锁的协程
// （与 lockMessageWrite 配对，通常由 ScopeExit 在作用域退出时调用）
void Socket::unlockMessageWrite() {
    messageWriteBusy_ = false;
    messageWriteReady_->notifyOne();
}

/**
 * @brief 关闭一个方向的传输（半关闭）
 * @param how SHUT_RD（不再读）/ SHUT_WR（不再写，对端会读到 EOF）/ SHUT_RW（双向）
 *
 * 与 close() 的区别：shutdown 不释放句柄，因此还能继续用另一个方向，
 * 常用于「我先说完了，但还要接收对端回复」的协议交互。
 */
void Socket::shutdown(int how) {
    ::shutdown(sd_, how);
}

// 关闭 socket：幂等，已关闭则直接返回。Windows 先标记挂起 accept 为本地关闭
void Socket::close() {
    if (sd_ == CORO_INVALID_SOCKET) {
        return;
    }
#ifdef _WIN32
    markPendingAcceptClosed();
    ::closesocket(sd_);
#else
    ::close(sd_);
#endif
    sd_ = CORO_INVALID_SOCKET;
}

}
