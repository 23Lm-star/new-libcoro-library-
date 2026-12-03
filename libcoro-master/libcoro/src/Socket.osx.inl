/**
 * @file Socket.osx.inl
 * @brief OS X 平台 Socket 的 connect/accept/read/write 实现（基于 kqueue）
 *
 * 思路：把 socket 设为非阻塞，发起 IO 后若返回 EAGAIN/EINPROGRESS，
 * 就用 kevent 注册一次可读/可写事件并 block() 挂起协程；当 IO 就绪，
 * Hub::poll() 收到 kqueue 事件后会 unblock 唤醒协程，再真正执行 read/write。
 * 这样每个“阻塞”调用实际只挂起协程，不阻塞线程。
 * 本文件被 Socket.cpp 在 __APPLE__ 下内联包含。
 */

namespace coro {

// 连接对端：设非阻塞 → connect（通常返回 EINPROGRESS）→ kevent 等可写 → 阻塞到连上
void Socket::connect(SocketAddr const& addr) {
    if (fcntl(sd_, F_SETFL, O_NONBLOCK) < 0) {       // 设为非阻塞
        throw SystemError();
    }

    struct sockaddr_in sin = addr.sockaddr();
    int ret = ::connect(sd_, (struct sockaddr*)&sin, sizeof(sin));
    if (ret < 0 && errno != EINPROGRESS) {            // EINPROGRESS 是非阻塞连接的正常返回
        throw SystemError();
    }

    int kqfd = hub()->handle();
    int flags = EV_ADD|EV_ONESHOT|EV_EOF;             // 一次性监听，带 EOF 通知
    struct kevent ev{0};
    EV_SET(&ev, sd_, EVFILT_WRITE, flags, 0, 0, current().get());  // 关联当前协程到事件 udata
    if (kevent(kqfd, &ev, 1, 0, 0, 0) < 0) {
        throw SystemError();
    }

    current()->block();                               // 挂起，等可写事件唤醒

    // 用零长度 read 检测连接是否成功（出错则抛异常）
    if (::read(sd_, 0, 0) < 0) {
        throw SystemError();
    }
}

// 接受连接：kevent 等监听 socket 可读 → 阻塞到有连接 → accept 取出 → 子 socket 设非阻塞
int Socket::acceptRaw() {
    int kqfd = hub()->handle();
    int flags = EV_ADD|EV_ONESHOT;
    struct kevent ev{0};
    EV_SET(&ev, sd_, EVFILT_READ, flags, 0, 0, current().get());
    if (kevent(kqfd, &ev, 1, 0, 0, 0) < 0) {
        throw SystemError();
    }
    current()->block();                               // 等待有新连接到来

    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    int sd = ::accept(sd_, (struct sockaddr*)&sin, &len);
    if (sd < 0) {
        throw SystemError();
    }
    if (fcntl(sd, F_SETFL, O_NONBLOCK) < 0) {        // 子 socket 也设非阻塞
        throw SystemError();
    }
    return sd;
}

// 判断该 errno 是否表示“对端关闭/连接中断”
bool isSocketCloseError(int error) {
    switch (error) {
    case EPIPE:
    case ENETRESET:
    case ECONNABORTED:
    case ECONNRESET:
    case ESHUTDOWN:
        return true;
    default:
        return false;
    }
}

// 读：先试 recv；若 EAGAIN 则 kevent 等可读再 block，唤醒后再 recv
ssize_t Socket::read(char* buf, size_t len, int flags) {
    if (sd_ == CORO_INVALID_SOCKET) {
        throw SocketCloseException();
    }

    ssize_t ret = recv(sd_, buf, len, flags);         // 先尝试直接读
    if (ret < 0) {
        if (isSocketCloseError(errno)) {
            throw SocketCloseException();
        } else if (EAGAIN != errno) {                 // 非 EAGAIN 的真错误
            throw SystemError();
        }
    } else {
        return ret;                                   // 立即读到数据：直接返回
    }

    // EAGAIN：没数据可读，注册可读事件并阻塞
    int const kqfd = hub()->handle();
    int const kqflags = EV_ADD|EV_ONESHOT|EV_EOF;
    struct kevent ev{0};
    EV_SET(&ev, sd_, EVFILT_READ, kqflags, 0, 0, current().get());
    if (kevent(kqfd, &ev, 1, 0, 0, 0) < 0) {
        throw SystemError();
    }
    current()->block();                               // 等可读唤醒

    if (sd_ == CORO_INVALID_SOCKET) {                 // 唤醒后 socket 已被关闭
        throw SocketCloseException();
    }

    ret = recv(sd_, buf, len, flags);                 // 再次读
    if (ret < 0) {
        if (isSocketCloseError(errno)) {
            throw SocketCloseException();
        } else {
            throw SystemError();
        }
    }
    // ret < 0 的分支已在上面抛异常，此处必为非负
    return ret;
}

// 写：先试 send；若 EAGAIN 则 kevent 等可写再 block，唤醒后再 send
ssize_t Socket::write(char const* buf, size_t len, int flags) {
    if (sd_ == CORO_INVALID_SOCKET) {
        throw SocketCloseException();
    }

    ssize_t ret = send(sd_, buf, len, flags);         // 先尝试直接写
    if (ret < 0) {
        if (isSocketCloseError(errno)) {
            throw SocketCloseException();
        } else if (EAGAIN != errno) {
            throw SystemError();
        }
    } else {
        return ret;                                   // 立即写出：直接返回
    }

    // EAGAIN：缓冲区满，注册可写事件并阻塞
    int const kqfd = hub()->handle();
    int const kqflags = EV_ADD|EV_ONESHOT|EV_EOF;
    struct kevent ev{0};
    EV_SET(&ev, sd_, EVFILT_WRITE, kqflags, 0, 0, current().get());
    if (kevent(kqfd, &ev, 1, 0, 0, 0) < 0) {
        throw SystemError();
    }
    current()->block();                               // 等可写唤醒

    if (sd_ == CORO_INVALID_SOCKET) {
        throw SocketCloseException();
    }

    ret = send(sd_, buf, len, flags);                 // 再次写
    if (ret < 0) {
        if (isSocketCloseError(errno)) {
            throw SocketCloseException();
        } else {
            throw SystemError();
        }
    }
    // ret < 0 的分支已在上面抛异常，此处必为非负
    return ret;
}


}
