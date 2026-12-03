/**
 * @file Hub.cpp
 * @brief 协程调度器 Hub 的核心实现
 *
 * 实现：线程局部 Hub 单例、构造/析构（初始化 IO 多路复用句柄）、
 * 定时器登记、WFQ 入队、是否让出判断、quiesce() 加权公平调度、
 * run() 主循环（到期定时器→quiesce→poll）。
 * 平台相关的 poll()（IOCP/kqueue/epoll）在对应的 .inl 文件中实现。
 */

#include "coro/Common.hpp"
#include "coro/Hub.hpp"
#include "coro/Error.hpp"
#include "coro/Diagnostics.hpp"
#include <atomic>
#include <limits>
#include <stdexcept>

// 根据平台引入 poll() 的实现
#ifdef __APPLE__
#include "Hub.osx.inl"
#elif defined(_WIN32)
#include "Hub.win.inl"
#else
#include "Hub.linux.inl"
#endif

namespace coro {

static std::atomic<uint64_t> nextHubId(1);   // 全局自增的 Hub 编号池（跨线程安全）

/**
 * @brief 原子地分配一个新的 Hub 编号
 * @return 分配到的 hubId（从 1 开始，0 保留为「无效」）
 *
 * 用 CAS 循环而非 fetch_add：需要在取到值时同时拦截溢出边界，
 * 保证 1..max-1 之外不会发出编号（编号是协程令牌的一半，必须唯一）。
 * @throws std::overflow_error 编号耗尽（实际上不可能发生）
 */
static uint64_t allocateHubId() {
    const uint64_t maximum = (std::numeric_limits<uint64_t>::max)();
    uint64_t candidate = nextHubId.load(std::memory_order_relaxed);
    for (;;) {
        if (candidate == 0 || candidate == maximum) {
            throw std::overflow_error("Hub id exhausted");
        }
        if (nextHubId.compare_exchange_weak(
                candidate, candidate + 1,
                std::memory_order_relaxed,
                std::memory_order_relaxed)) {
            return candidate;
        }
    }
}

// 当前线程的调度器单例（thread_local，每线程独立）
static thread_local Ptr<Hub> tlsHub;

// 获取（必要时创建）当前线程的 Hub
Ptr<Hub> hub() {
    if (!tlsHub) tlsHub.reset(new Hub);
    return tlsHub;
}

// 清理当前线程的 Hub，释放其资源（线程退出前调用）
void cleanupHub() {
    tlsHub.reset();
}

// 在当前线程上运行调度器，直到没有协程可调度（就绪+阻塞+等待 全为 0）
void run() {
    hub()->run();
}

// 构造：初始化阻塞/等待计数、IO 多路复用句柄，并记录起始时间
Hub::Hub() : blocked_(0), waiting_(0), handle_(0), nextSequence_(0), nextTokenSequence_(0),
             round_(0), virtualNow_(0), wokenPendingCount_(0), coroutineCreated_(0), maxRunnable_(0),
             hubId_(allocateHubId())
#ifdef CORO_TESTING
             , dispatchIndex_(0)
#endif
{
    ready_.reserve(1024);
    pendingRunnable_.reserve(7);
#if defined(_WIN32)
    WORD version = MAKEWORD(2, 2);
    WSADATA data;
    SetErrorMode(GetErrorMode()|SEM_NOGPFAULTERRORBOX);   // 关闭 GP 错误弹窗，便于自动化
    if (WSAStartup(version, &data) != 0) {                 // 初始化 Winsock
        abort();
    }
    handle_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, 0, 0, 0);  // 创建 IOCP 句柄
#elif defined(__APPLE__)
    handle_ = kqueue();                                    // OS X：创建 kqueue
#elif defined(__linux__)
    handle_ = epoll_create(1);                             // Linux：创建 epoll
#endif
    if (!handle_) {
        throw SystemError();
    }
    now_ = Time::now();
}

#ifdef CORO_TESTING
// 测试观测用的线程局部回调与序号（产品路径完全不编译这些符号）
namespace {
thread_local std::function<void(DispatchObservation const&)> tlsDispatchObserver;   // 派发观察者
thread_local std::function<void(ScheduleEvent const&)> tlsScheduleObserver;         // 入队观察者
thread_local uint64_t tlsScheduleSequence = 0;                                     // 入队事件序号
}

// 测试专用：把全局 Hub 编号池重置为指定值，让用例能预测 hubId_
void setNextHubIdForTest(uint64_t value) {
    nextHubId.store(value, std::memory_order_relaxed);
}

// 测试专用：安装派发观察者（每次真实派发前回调，用于断言调度顺序）
void setDispatchObserverForTest(std::function<void(DispatchObservation const&)> observer) {
    tlsDispatchObserver = std::move(observer);
}

// 测试专用：安装入队观察者（每次 schedule 时回调，用于断言入队原因）
void setScheduleObserverForTest(std::function<void(ScheduleEvent const&)> observer) {
    tlsScheduleObserver = std::move(observer);
}

// 测试专用：卸下两个观察者，避免用例结束后回调还指向已销毁的捕获对象
void clearObserversForTest() {
    tlsDispatchObserver = std::function<void(DispatchObservation const&)>();
    tlsScheduleObserver = std::function<void(ScheduleEvent const&)>();
}
#endif

// 析构：关闭 IO 多路复用句柄，Windows 还需 WSACleanup
Hub::~Hub() {
    records_.clear();
#ifdef _WIN32
    if (handle_) CloseHandle(handle_);
    WSACleanup();
#else
    if (handle_ >= 0) close(handle_);
#endif
}

/**
 * @brief 为新建协程分配一个唯一令牌
 * @return {本 Hub 编号, 自增序号}
 * @throws std::overflow_error 序号耗尽
 *
 * 令牌用于两件事：① 作为完成记录表的键；② 测试断言「被调度的是谁」。
 * 不用指针当标识，是因为协程销毁后内存可能被新协程复用，会造成误判。
 */
CoroutineToken Hub::allocateToken() {
    if (nextTokenSequence_ == (std::numeric_limits<uint64_t>::max)()) {
        throw std::overflow_error("Coroutine token sequence exhausted");
    }
    return {hubId_, ++nextTokenSequence_};
}

/**
 * @brief 登记协程的完成记录
 * @param token  协程令牌（键）
 * @param record 完成记录，以弱引用保存——不延长记录生命周期，
 *               记录随协程销毁而失效，findRecord 会自动清理死条目
 */
void Hub::registerRecord(CoroutineToken token, Ptr<CompletionRecord> record) {
    records_[token] = record;
}

/**
 * @brief 按令牌查协程的完成记录
 * @param token 协程令牌
 * @return 记录强引用；记录已销毁（协程已结束且无人持有）则返回空
 *
 * 顺带做惰性清理：发现弱引用已过期就把它从表里删掉，避免注册表无限增长。
 */
Ptr<CompletionRecord> Hub::findRecord(CoroutineToken token) {
    auto it = records_.find(token);
    if (it == records_.end()) return Ptr<CompletionRecord>();
    Ptr<CompletionRecord> record = it->second.lock();
    if (!record) records_.erase(it);
    return record;
}

// 登记一个定时器：在 timeout 之后唤醒 coroutine（按 generation 校验）
//   只保存弱引用：定时器不延长协程生命周期，到期时协程已销毁则直接丢弃条目
void Hub::timeoutIs(Time const& timeout, Ptr<Coroutine> coroutine, uint64_t generation) {
    timeout_.push(Timeout(timeout + Time::now(), coroutine, generation));  // 绝对到期时间 = 现在 + timeout
}

// 调度键：pass 小者先；同 pass 时静态优先级高者先；再按入队序号 FIFO。
bool Hub::readyBefore(Ptr<Coroutine> const& lhs, Ptr<Coroutine> const& rhs) {
    if (lhs->pass_ != rhs->pass_) return lhs->pass_ < rhs->pass_;
    if (lhs->priority_ != rhs->priority_) return lhs->priority_ > rhs->priority_;
    return lhs->sequence_ < rhs->sequence_;
}

// 当前虚拟时间 = 就绪堆顶与冻结候选中的最小 pass。冻结候选虽不在堆内，
// 仍是可运行协程；若只取堆顶，堆空时会把"最后一个被弹出（pass 最大）"的
// 值当成虚拟时间，使新到达协程的 pass 被不断抬高并造成虚拟时间滞后。
uint64_t Hub::currentVirtualNow() const {
    bool have = false;
    uint64_t now = virtualNow_;
    if (!ready_.empty()) {
        now = ready_.front()->pass_;
        have = true;
    }
    for (Ptr<Coroutine> const& pending : pendingRunnable_) {
        if (!have || pending->pass_ < now) {
            now = pending->pass_;
            have = true;
        }
    }
    return now;
}

// 入队：
//   Start   -> pass = virtualNow（新协程不追溯入队前）
//   Wake    -> pass = max(pass, virtualNow)（等待期间不累计虚拟时间）
//   Unblock -> 同 Wake
//   Yield   -> pass 已在冻结/执行时增加 stride，保持不变
void Hub::schedule(Ptr<Coroutine> coroutine, Enqueue reason) {
    const uint64_t now = currentVirtualNow();
    virtualNow_ = now;
    if (reason == Enqueue::Start) {
        coroutine->pass_ = now;
    } else if (reason == Enqueue::Wake || reason == Enqueue::Unblock) {
        if (coroutine->pass_ < now) coroutine->pass_ = now;
        coroutine->wokenPending_ = true;   // 唤醒即抢占：该目标首次派发前，其他协程在下个协作让出点即让出
        ++wokenPendingCount_;
    }
    coroutine->sequence_ = ++nextSequence_;   // 每次入队重新分配 FIFO 序号
    ready_.push_back(coroutine);
    std::push_heap(ready_.begin(), ready_.end(), ReadyLater());
    maxRunnable_ = (std::max)(maxRunnable_, runnableCount());
#ifdef CORO_TESTING
    if (tlsScheduleObserver) {
        ScheduleCause cause = ScheduleCause::Other;
        switch (reason) {
        case Enqueue::Start: cause = ScheduleCause::Start; break;
        case Enqueue::Unblock: cause = ScheduleCause::Unblock; break;
        case Enqueue::Wake: cause = ScheduleCause::Wake; break;
        case Enqueue::Yield: cause = ScheduleCause::Yield; break;
        }
        tlsScheduleObserver(ScheduleEvent{coroutine->token_, cause, ++tlsScheduleSequence});
    }
#endif
}

// 当前「可运行」协程总数 = 还在堆里排队的 + 已冻结待执行的
// （BLOCKED / WAITING 中的协程不算，它们要等 IO 或定时器才能回来）
size_t Hub::runnableCount() const {
    return ready_.size() + pendingRunnable_.size();
}

#ifdef CORO_TESTING
// 测试专用：返回就绪队列按「真实调度键」排好序的令牌序列
//   （堆的物理布局不反映顺序，所以先拷贝再 sort；用于断言 WFQ 选人顺序）
std::vector<CoroutineToken> Hub::readyQueueTokensForTest() const {
    std::vector<Ptr<Coroutine>> sorted = ready_;
    std::sort(sorted.begin(), sorted.end(), readyBefore);
    return tokensOf(sorted);
}
#endif

// ===== 方案 A（原基线，注释保留，恢复注释即可回滚）=====
// 判断当前协程是否应让出 CPU：
//   1) 时间片用尽（now >= sliceDeadline_）且还有其他协程/阻塞/等待/定时器；
//   2) 就绪集合（含冻结候选）里存在更高静态优先级的协程；
//   3) 只要还有可运行协程，协作式让出总是成立。
// bool Hub::shouldYield(Coroutine const& coroutine) const {
//     if (Time::now() >= coroutine.sliceDeadline_ && (runnableCount() > 0 || blocked_ > 0 || waiting_ > 0 || !timeout_.empty())) return true;
//     for (Ptr<Coroutine> const& queued : ready_) {
//         if (queued->priority_ > coroutine.priority_) return true;
//     }
//     for (Ptr<Coroutine> const& pending : pendingRunnable_) {
//         if (pending->priority_ > coroutine.priority_) return true;
//     }
//     return runnableCount() > 0;
// }

// ===== 方案 B（已采纳，2026-10-20 A/B 实验裁定）：用与派发一致的调度键，只比较队首是否会排到当前协程前面 =====
// 删除旧兜底 return runnableCount() > 0（否则精确判断失效）。
// 2026-10-21 R1 缓解（v2）："唤醒即抢占"——Wake/Unblock 入队的目标在其首次派发前，
// 其他协程在下个 yield_if_needed 即让出（各自至多一次额外让出，冻结轮快速排空），
// 使唤醒目标 wake→resume 延迟不被整轮（剩余冻结候选×5ms）阻塞。
// 注意：不能只在唤醒时压缩运行协程的 sliceDeadline——quiesce 派发会无条件重写新截止，
// 同轮剩余候选的压缩会被洗掉；v1 的派发时 epoch 快照也被证伪（快照在派发即刷新，
// epoch 被同轮候选逐个消费）。计数式消费点设在"唤醒目标获派发"，可存活派发重写。
// 无唤醒事件时纯 CPU 负载仍保持方案B 的精确让出语义。
bool Hub::shouldYield(Coroutine const& coroutine) const {
    // 与 Hub::readyBefore 相同的调度键：先比虚拟时间 pass_，再比静态优先级，最后 FIFO 入队序号。
    // readyBefore 取两个 Ptr 参数，而当前协程仅以 const& 传入，故在此内联等价比较
    // （不构造 shared_ptr），语义与 readyBefore(head, coroutine) 完全一致。
    auto headBefore = [&](Ptr<Coroutine> const& head) {
        if (head->pass_ != coroutine.pass_) return head->pass_ < coroutine.pass_;
        if (head->priority_ != coroutine.priority_) return head->priority_ > coroutine.priority_;
        return head->sequence_ < coroutine.sequence_;
    };
    if (Time::now() >= coroutine.sliceDeadline_ && (runnableCount() > 0 || blocked_ > 0 || waiting_ > 0 || !timeout_.empty())) return true;
    if (wokenPendingCount_ > 0 && !coroutine.wokenPending_) return true;
    if (!ready_.empty() && headBefore(ready_.front())) return true;
    if (!pendingRunnable_.empty() && headBefore(pendingRunnable_.front())) return true;
    return false;
}

/**
 * @brief 取调度器当前统计快照
 * @return 各计数的一次性快照（runnable/blocked/waiting/timers/created/峰值）
 *
 * 只在同一线程内调用才有意义（Hub 是线程私有的）；快照不做跨线程同步，
 * 仅用于日志、监控面板与测试断言。
 */
SchedulerStats Hub::stats() const {
    return {runnableCount(), size_t(blocked_), size_t(waiting_), timeout_.size(), coroutineCreated_, maxRunnable_};
}

// WFQ 调度：每轮从就绪最小堆冻结最多 7 个候选，冻结时 pass += stride；
// 每个候选执行后若仍 RUNNABLE，则以 Yield 原因重新入堆。冻结候选本轮不重复。
void Hub::quiesce() {
    pendingRunnable_.clear();
    const size_t budget = (std::min)(ready_.size(), size_t(7));
    for (size_t turn = 0; turn < budget; ++turn) {
        std::pop_heap(ready_.begin(), ready_.end(), ReadyLater());
        Ptr<Coroutine> candidate = std::move(ready_.back());
        ready_.pop_back();
        if (turn == 0) virtualNow_ = candidate->pass_; // 堆空时保留本轮最小虚拟时间
        candidate->pass_ += candidate->stride_;   // 选中/执行即消耗一个 stride
        pendingRunnable_.push_back(std::move(candidate));
    }
#ifdef CORO_TESTING
    std::vector<CoroutineToken> roundCandidates;
    if (tlsDispatchObserver) roundCandidates = tokensOf(pendingRunnable_);
#endif
    while (!pendingRunnable_.empty()) {
        Ptr<Coroutine> coroutine = std::move(pendingRunnable_.front());
        pendingRunnable_.erase(pendingRunnable_.begin());
#ifdef CORO_TESTING
        std::vector<CoroutineToken> remainingCandidates;
        if (tlsDispatchObserver) remainingCandidates = tokensOf(pendingRunnable_);
#endif
        if (coroutine->status() == Coroutine::EXITED) {
            // 已退出协程不应再出现在候选集合：跳过，不切换、不改计数
            CORO_VIOLATION(ViolationKind::DeadCoroutine, "Hub::quiesce", "candidate not EXITED", "EXITED");
            continue;
        }
        ++coroutine->dispatchCount_;
        main()->status_ = Coroutine::RUNNABLE;
        if (coroutine->wokenPending_) {   // 唤醒即抢占：唤醒目标获首次派发，递减待派发计数
            coroutine->wokenPending_ = false;
            if (wokenPendingCount_ > 0) --wokenPendingCount_;
        }
        coroutine->sliceDeadline_ = Time::now() + Time::millisec(5);
        coroutine->swap();
        switch (coroutine->status()) {
        case Coroutine::EXITED:
        case Coroutine::DELETED:
            break;
        case Coroutine::RUNNABLE:
            schedule(coroutine, Enqueue::Yield);
            break;
        case Coroutine::BLOCKED:
        case Coroutine::WAITING:
            break;
        case Coroutine::NEW:
        case Coroutine::RUNNING:
        default:
            // 调度器返回后状态非法：上报并丢弃该协程，不让异常逃出调度循环
            CORO_VIOLATION(ViolationKind::StateTransition, "Hub::quiesce", "EXITED/DELETED/RUNNABLE/BLOCKED/WAITING",
                           Coroutine::statusName(coroutine->status()));
            break;
        }
#ifdef CORO_TESTING
        ++dispatchIndex_;
        if (tlsDispatchObserver) {
            DispatchObservation observation;
            observation.dispatchIndex = dispatchIndex_;
            observation.roundIndex = round_ + 1;
            observation.selected = coroutine->token_;
            observation.roundCandidates = roundCandidates;
            observation.remainingCandidates = std::move(remainingCandidates);
            tlsDispatchObserver(observation);
        }
#endif
    }
    ++round_;
}

// 调度器主循环：处理到期定时器 → 运行就绪队列 → 等 IO，直到无协程可调度
void Hub::run() {
    if (coro::current() != coro::main()) {     // run 必须在主协程中调用
        CORO_VIOLATION(ViolationKind::SchedulerContext, "Hub::run", "main coroutine", "non-main coroutine");
        throw ContractViolation("Hub::run must be called from the main coroutine");
    }
    for (;;) {
        now_ = Time::now();
        // 1) 处理所有已到期定时器：用 Timeout 唤醒对应协程
        while (!timeout_.empty() && timeout_.top().time() <= now_) {
            auto const timeout = timeout_.top();
            auto const coro = timeout.coroutine();  // 弱引用提升：已销毁则为空
            if (coro) {
                coro->completeWait(timeout.generation(), WaitOutcome::Timeout);  // 告知“超时唤醒”
            }
            timeout_.pop();
        }
        // 2) 运行一轮就绪队列
        quiesce();
        // 3) 若没有任何协程可调度（就绪/阻塞/等待 全为 0），退出主循环
        if (runnableCount()+blocked_+waiting_ <= 0) {
            return;
        }
        // 4) 否则等一次 IO 事件，把因 IO 完成的协程重新唤醒入队
        poll();
    }
}

}
