/**
 * @file Socket.win.inl
 * @brief Windows 平台 Socket 的 connect/accept/read/write 实现（基于 IOCP）
 *
 * 思路：用 Winsock 的扩展函数 ConnectEx/AcceptEx/WSARecv/WSASend 发起
 * 重叠 IO，把 Overlapped（内含关联协程指针）作为完成键；IO 完成后由
 * Hub::poll() 从 IOCP 取出完成包，唤醒对应协程。这样“阻塞”调用只是挂起
 * 协程，线程继续跑其他协程，实现高并发。
 * acceptWithTimeoutWin 额外用 CancelIoEx 在超时时取消挂起的 AcceptEx。
 * 本文件被 Socket.cpp 在 _WIN32 下内联包含。
 */

namespace coro {

namespace {

// accept 被取消的原因：无 / 超时 / 本地关闭
// 取消本身在 IOCP 侧统一表现为 ERROR_OPERATION_ABORTED，
// 靠这个标记才能区分「超时」和「本地 close 打断」两种语义。
enum class AcceptCancelReason {
    None,       // 未被取消（正常完成）
    Timeout,    // 计时协程到点，CancelIoEx 取消 → 调用方应收到 SocketTimeoutException
    LocalClose, // 本地 close() 打断 → 调用方应收到 SocketCloseException
};

// 挂起的 AcceptEx 状态：保存监听/已接受 socket、Overlapped、缓冲区与完成/取消标记
// 为什么要堆上共享（shared_ptr）：AcceptEx 是异步的，发起方（accept 协程）
// 和计时协程都要访问同一份状态；且完成后要保证状态活得比 IO 更久。
struct PendingAccept {
    // 构造：绑定监听/已接受 socket，清零 Overlapped 与地址缓冲
    //   listener 必须存活到 AcceptEx 完成；accepted 是预分配的新 socket
    PendingAccept(SOCKET listener, SOCKET accepted)
        : listener(listener),
          accepted(accepted),
          completed(false),
          transferred(false),
          cancelReason(AcceptCancelReason::None) {
        memset(&op, 0, sizeof(op));
        memset(buffer, 0, sizeof(buffer));
    }

    Overlapped op;                 // IOCP overlapped + 协程指针
    SOCKET listener;               // 监听 socket
    SOCKET accepted;               // 预分配的已接受 socket
    char buffer[(sizeof(struct sockaddr_in) + 16) * 2];  // AcceptEx 需要的地址缓冲
    bool completed;                // AcceptEx 是否完成
    bool transferred;              // 已接受 socket 是否已转移给调用方（避免重复关闭）
    AcceptCancelReason cancelReason;  // 被取消的原因（None/Timeout/LocalClose）
};

// 若 accepted 未被转移出去，则关闭它（清理用）
void closeAcceptedSocket(PendingAccept& pending) {
    if (!pending.transferred && pending.accepted != CORO_INVALID_SOCKET) {
        ::closesocket(pending.accepted);
        pending.accepted = CORO_INVALID_SOCKET;
    }
}

// 判断该 Windows 错误码是否表示“连接被中止/重置”
bool isAcceptConnectionAbortError(DWORD error) {
    switch (error) {
    case ERROR_CONNECTION_ABORTED:
    case ERROR_NETNAME_DELETED:
    case WSAECONNABORTED:
    case WSAECONNRESET:
        return true;
    default:
        return false;
    }
}

}

// 连接对端：用 ConnectEx 发起重叠连接，block 等完成后更新连接上下文
void Socket::connect(SocketAddr const& addr) {
    DWORD code = SIO_GET_EXTENSION_FUNCTION_POINTER;
    GUID guid = WSAID_CONNECTEX;
    LPFN_CONNECTEX ConnectEx = 0;
    DWORD bytes = 0;
    DWORD len = sizeof(ConnectEx);
    WSAIoctl(sd_, code, &guid, sizeof(guid), &ConnectEx, len, &bytes, 0, 0);  // 取 ConnectEx 函数指针

    // ConnectEx 要求 socket 先 bind 一个本地地址
    struct sockaddr_in sin{0};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = 0;
    if (::bind(sd_, (struct sockaddr*)&sin, sizeof(sin)) != 0) {
        throw SystemError();
    }

    Overlapped op{0};
    OVERLAPPED* evt = &op.overlapped;
    op.coroutine = current().get();                  // 记录关联协程

    sin = addr.sockaddr();
    if (!ConnectEx(sd_, (struct sockaddr*)&sin, sizeof(sin), 0, 0, 0, evt)) {
        if (ERROR_IO_PENDING != GetLastError()) {    // 除pending外的错误立即抛
            throw SystemError();
        }
    }
    current()->block();                              // 等待 IOCP 完成通知
    if (ERROR_SUCCESS != op.error) {
        throw SystemError(op.error);
    }

    // 连接成功后更新 socket 上下文
    if (::setsockopt(sd_, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0)) {
         throw SystemError();
    }
}

// 接受连接（无超时）：用 AcceptEx 发起重叠 accept，block 等完成后更新上下文
SocketHandle Socket::acceptRaw() {
    SOCKET ls = sd_;
    SOCKET sd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);  // 预分配接受端 socket
    if (sd < 0) {
        throw SystemError();
    }

    DWORD code = SIO_GET_EXTENSION_FUNCTION_POINTER;
    GUID guid = WSAID_ACCEPTEX;
    LPFN_ACCEPTEX AcceptEx = 0;
    DWORD bytes = 0;
    DWORD len = sizeof(AcceptEx);
    if (WSAIoctl(ls, code, &guid, sizeof(guid), &AcceptEx, len, &bytes, 0, 0)) {
        ::closesocket(sd);
        throw SystemError();
    }

    Overlapped op{0};
    op.coroutine = current().get();
    OVERLAPPED* evt = &op.overlapped;

    char buffer[(sizeof(struct sockaddr_in) + 16) * 2] = {0};  // AcceptEx 地址缓冲
    DWORD socklen = sizeof(struct sockaddr_in)+16;
    DWORD read = 0;
    if (!AcceptEx(ls, sd, buffer, 0, socklen, socklen, &read, evt)) {
        if (ERROR_IO_PENDING != GetLastError()) {
            ::closesocket(sd);
            throw SystemError();
        }
    }
    current()->block();                              // 等 IOCP 完成通知
    if (ERROR_SUCCESS != op.error) {
        ::closesocket(sd);
        throw SystemError(op.error);
    }

    // 把监听 socket 作为上下文更新到已接受 socket
    char const* opt = (char const*)&ls;
    int const optlen = int(sizeof(ls));
    if (::setsockopt(sd, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, opt, optlen)) {
        ::closesocket(sd);
        throw SystemError();
    }

    return sd;
}

// 带超时的 accept：发起 AcceptEx 后另起一个协程计时，超时则 CancelIoEx 取消
Ptr<Socket> Socket::acceptWithTimeoutWin(Time const& timeout) {
    if (sd_ == CORO_INVALID_SOCKET) {
        throw SocketCloseException();
    }

    SOCKET ls = sd_;
    SOCKET sd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sd < 0) {
        throw SystemError();
    }

    DWORD code = SIO_GET_EXTENSION_FUNCTION_POINTER;
    GUID guid = WSAID_ACCEPTEX;
    LPFN_ACCEPTEX AcceptEx = 0;
    DWORD bytes = 0;
    DWORD len = sizeof(AcceptEx);
    if (WSAIoctl(ls, code, &guid, sizeof(guid), &AcceptEx, len, &bytes, 0, 0)) {
        ::closesocket(sd);
        throw SystemError();
    }

    auto pending = std::make_shared<PendingAccept>(ls, sd);
    pending->op.coroutine = current().get();
    DWORD socklen = sizeof(struct sockaddr_in) + 16;
    DWORD read = 0;
    OVERLAPPED* evt = &pending->op.overlapped;

    pendingAccept_ = pending.get();                  // 记到 Socket 上，便于 close 时取消
    if (!AcceptEx(ls, sd, pending->buffer, 0, socklen, socklen, &read, evt)) {
        DWORD error = GetLastError();
        if (ERROR_IO_PENDING != error) {
            pendingAccept_ = 0;
            closeAcceptedSocket(*pending);
            if (isAcceptConnectionAbortError(error)) {
                throw SocketCloseException();
            }
            throw SystemError(error);
        }
    }

    // 计时协程：到点若仍未完成，用 CancelIoEx 取消该 AcceptEx
    start([pending, timeout]() {
        sleep(timeout);
        if (!pending->completed && pending->cancelReason == AcceptCancelReason::None) {
            if (CancelIoEx((HANDLE)pending->listener, &pending->op.overlapped)) {
                pending->cancelReason = AcceptCancelReason::Timeout;
            }
        }
    });

    current()->block();                              // 等 AcceptEx 完成或被取消
    pending->completed = true;
    pendingAccept_ = 0;

    if (ERROR_SUCCESS != pending->op.error) {
        closeAcceptedSocket(*pending);
        if (pending->op.error == ERROR_OPERATION_ABORTED) {   // 被取消
            if (pending->cancelReason == AcceptCancelReason::Timeout) {
                throw SocketTimeoutException();               // 因超时取消
            }
            throw SocketCloseException();                     // 因本地关闭取消
        }
        if (isAcceptConnectionAbortError(pending->op.error)) {
            throw SocketCloseException();
        }
        throw SystemError(pending->op.error);
    }

    // 若是本地主动关闭导致，抛关闭异常
    if (pending->cancelReason == AcceptCancelReason::LocalClose ||
        sd_ == CORO_INVALID_SOCKET) {
        closeAcceptedSocket(*pending);
        throw SocketCloseException();
    }

    char const* opt = (char const*)&ls;
    int const optlen = int(sizeof(ls));
    if (::setsockopt(sd, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, opt, optlen)) {
        closeAcceptedSocket(*pending);
        throw SystemError();
    }

    pending->transferred = true;                     // 已转移给返回的 Socket，勿重复关闭
    return Ptr<Socket>(new Socket(sd, ""));
}

// 标记挂起的 accept 为“本地关闭”，供 Socket::close 调用，使阻塞中的 accept 抛关闭异常
void Socket::markPendingAcceptClosed() {
    if (pendingAccept_) {
        PendingAccept* pending = static_cast<PendingAccept*>(pendingAccept_);
        pending->cancelReason = AcceptCancelReason::LocalClose;
    }
}

// 判断该 Windows 错误码是否表示“对端关闭/连接中断”
bool isSocketCloseError(DWORD error) {
    switch (error) {
    case ERROR_NETNAME_DELETED:
    case ERROR_CONNECTION_ABORTED:
    case WSAENETRESET:
    case WSAECONNABORTED:
    case WSAECONNRESET:
        return true;
    default:
        return false;
    }
}

// 读：用 WSARecv 发起重叠读，block 等 IOCP 完成后取回字节数
ssize_t Socket::read(char* buf, size_t len, int flags) {
    WSABUF wsabuf = { ULONG(len), buf };
    Overlapped op{0};
    op.coroutine = current().get();
    OVERLAPPED* evt = &op.overlapped;
    DWORD flg = flags;

    if (sd_ == CORO_INVALID_SOCKET) {
        throw SocketCloseException();
    }

    if(WSARecv(sd_, &wsabuf, 1, NULL, &flg, evt, NULL)) {
        if (isSocketCloseError(GetLastError())) {
            throw SocketCloseException();
        } else if (ERROR_IO_PENDING != GetLastError()) {
            throw SystemError();
        }
    }
    current()->block();                              // 等 IOCP 完成通知
    if (ERROR_SUCCESS != op.error) {
        if (isSocketCloseError(op.error)) {
            throw SocketCloseException();
        } else {
            throw SystemError(op.error);
        }
    }
    // op.bytes 是 DWORD（无符号），负值不可能出现；错误码已在上面分支处理
    return op.bytes;
}

// 写：用 WSASend 发起重叠写，block 等 IOCP 完成后取回字节数
ssize_t Socket::write(char const* buf, size_t len, int flags) {
    WSABUF wsabuf = { ULONG(len), LPSTR(buf) };
    Overlapped op{0};
    op.coroutine = current().get();
    OVERLAPPED* evt = &op.overlapped;

    if (sd_ == CORO_INVALID_SOCKET) {
        throw SocketCloseException();
    }

    if(WSASend(sd_, &wsabuf, 1, NULL, flags, evt, NULL)) {
        if (isSocketCloseError(GetLastError())) {
            throw SocketCloseException();
        } else if (ERROR_IO_PENDING != GetLastError()) {
            throw SystemError();
        }
    }
    current()->block();                              // 等 IOCP 完成通知
    if (ERROR_SUCCESS != op.error) {
        if (isSocketCloseError(op.error)) {
            throw SocketCloseException();
        } else {
            throw SystemError(op.error);
        }
    }
    // op.bytes 是 DWORD（无符号），负值不可能出现；错误码已在上面分支处理
    return op.bytes;
}

}
