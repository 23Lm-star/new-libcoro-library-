/**
 * @file Hub.osx.inl
 * @brief OS X 平台 Hub::poll() 实现（基于 kqueue）
 *
 * poll() 在就绪队列为空但有协程阻塞于 IO 时，用 kevent 等待一个事件，
 * 事件触发后通过 udata 取出关联的协程并唤醒。超时由最近定时器推算。
 * 本文件被 Hub.cpp 在 __APPLE__ 下内联包含。
 */

namespace coro {

void Hub::poll() {
    size_t tasks = runnableCount()+timeout_.size();   // 待处理任务数
    struct timespec timeout{0};
    struct kevent event{0};

    // 若没有就绪协程但有定时器，把最近定时器的剩余时间作为等待上限
    if (!timeout_.empty() && runnableCount() == 0) {
        auto const diff = timeout_.top().time()-Time::now();
        if (diff > Time::sec(0)) {
            timeout = diff.timespec();
        }
    }
    // 剩余等待时间极短且无阻塞协程：立即返回
    if (timeout.tv_nsec < 1000 && timeout.tv_sec == 0 && blocked_ == 0) {
        return;
    }

    // 阻塞等待一个 kqueue 事件（有任务时受 timeout 限制，无任务时传 0 即不等待）
    int res = kevent(handle_, 0, 0, &event, 1, (tasks <= 0 ? 0 : &timeout));
    if (res < 0) {
        throw SystemError();        // kevent 出错
    } else if (res == 0) {
        // 超时，没有事件：直接返回（定时器到期会在 run() 主循环里处理）
    } else {
        auto const coro = (Coroutine*)event.udata;   // 取出该事件关联的协程
        if (coro->status() == Coroutine::EXITED) {
            // 已退出协程的事件：上报并跳过，不唤醒、不递减 blocked_
            CORO_VIOLATION(ViolationKind::DeadCoroutine, "Hub::poll", "coroutine not EXITED", "EXITED");
        } else {
            coro->unblock();        // 唤醒该协程，重新加入就绪队列
        }
    }
}

}
