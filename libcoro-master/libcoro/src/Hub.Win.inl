/**
 * @file Hub.Win.inl
 * @brief Windows 平台 Hub::poll() 实现（基于 IOCP）
 *
 * poll() 负责在就绪队列为空但有协程阻塞于 IO 时，从 IOCP 完成端口取已完成的
 * IO 操作（首包可阻塞等待，其后非阻塞批量排空至多 kMaxReapPerPoll 个），把对应
 * 的阻塞协程重新唤醒入队。超时时间由最近定时器推算。
 * 本文件被 Hub.cpp 在 _WIN32 下内联包含。
 */

namespace coro {

/**
 * @brief 等待并处理一次 IO 完成（Windows IOCP 版）
 *
 * 调用时机：Hub::run() 一轮 quiesce 之后、没有可运行协程或有阻塞协程时。
 * 处理流程：
 *   1) 若没有就绪协程但有定时器，把「最近定时器剩余时间」作为等待上限，
 *      避免死等到下一次 IO 才醒、错过定时器；
 *   2) 既无就绪也无定时器 → INFINITE，一直等到有 IO 完成；
 *   3) 有就绪协程且无阻塞协程 → 不必等 IO，直接返回去跑就绪队列（避免无谓阻塞）；
 *   4) GetQueuedCompletionStatus 阻塞取第一个完成包；取到后再以 timeout=0
 *      非阻塞排空，至多 kMaxReapPerPoll 个，逐个记录传输字节数/错误码并
 *      unblock 对应协程放回就绪队列。取不到第一个包则直接返回，不做额外探测。
 *
 * 关键点：完成包里的 Overlapped 是我们自己定义的包装体（见 Hub.hpp），
 * 它的 coroutine 字段直接指出「这个 IO 是哪个协程发起的」，因此能精确唤醒。
 * 超时（GetQueuedCompletionStatus 返回 FALSE 且未取到 op）时什么也不做，
 * 让上层循环回去处理到期的定时器。
 * 批量排空消除了「每轮 1 个完成包」的唤醒吞吐上限；上限 kMaxReapPerPoll
 * 保证单轮 poll 占用有界，定时器与高优先级派发延迟仍受控。
 */

// 单次 poll 至多收割的完成包数（首包可阻塞等待，其后非阻塞排空）
static const size_t kMaxReapPerPoll = 64;
void Hub::poll() {
    size_t tasks = runnableCount()+timeout_.size();   // 待处理任务数（就绪+定时器）
    DWORD timeout = 0;
    // 若没有就绪协程但有定时器，则把最近定时器的剩余时间作为等待上限
    if (!timeout_.empty() && runnableCount() == 0) {
        auto const diff = timeout_.top().time()-Time::now();
        if (diff > Time::sec(0)) {
            timeout = DWORD(diff.millisec());
        }
    }
    if (tasks <= 0) {
        timeout = INFINITE;        // 既无就绪也无定时器：无限等待 IO 完成
    }
    if (runnableCount() > 0 && blocked_ == 0) {
        return;                    // 有就绪协程且无阻塞协程：直接回去跑就绪队列，不等 IO
    }
    if (timeout == 0 && blocked_ == 0) {
        return;                    // 既不需要等也没有阻塞协程：立即返回
    }
    SetLastError(ERROR_SUCCESS);
    ULONG_PTR udata = 0;
    Overlapped* op = 0;
    OVERLAPPED** evt = (OVERLAPPED**)&op;
    DWORD bytes = 0;
    // 首包：从 IOCP 阻塞取一个完成包，最多等 timeout 毫秒
    BOOL ret = GetQueuedCompletionStatus(handle_, (LPDWORD)&bytes, &udata, evt, timeout);
    if (!op) { return; }           // 超时或未取到完成包：直接返回，不做额外探测
    // 其后非阻塞排空，至多 kMaxReapPerPoll 个，消除每轮单包的唤醒吞吐上限
    for (size_t reaped = 0; op != 0; ++reaped) {
        if (ret) {
            op->bytes = bytes;     // 成功：记录传输字节数
            op->error = ERROR_SUCCESS;
        } else {
            op->bytes = 0;         // 失败：记录错误码，字节数置 0
            op->error = GetLastError();
        }
        auto const coro = (Coroutine*)op->coroutine;   // 取出该 IO 关联的协程
        if (coro->status() == Coroutine::EXITED) {
            // 已退出协程的完成包：上报并跳过，不唤醒、不递减 blocked_
            CORO_VIOLATION(ViolationKind::DeadCoroutine, "Hub::poll", "coroutine not EXITED", "EXITED");
        } else {
            coro->unblock();       // 唤醒该协程，重新加入就绪队列
        }
        if (reaped + 1 >= kMaxReapPerPoll) { break; }
        op = 0;
        ret = GetQueuedCompletionStatus(handle_, (LPDWORD)&bytes, &udata, evt, 0);
    }
}

}
