/**
 * @file Hub.hpp
 * @brief 协程调度器（Hub）的声明
 *
 * Hub 是每个线程的协程调度核心，负责：
 *   - 维护 WFQ 就绪集合、定时器堆 timeout_、阻塞/等待计数；
 *   - 在 run() 主循环里：处理到期定时器 → quiesce() 运行就绪协程 → poll() 等 IO；
 *   - 提供协程启动 start/startWithPriority、定时回调 timer 等便捷接口。
 * 底层 IO 多路复用句柄 handle_ 在 Windows 是 IOCP，OS X 是 kqueue，Linux 是 epoll。
 * 每个线程通过 thread_local 的 tlsHub 拥有独立 Hub，互不干扰。
 */

#pragma once

#include "coro/Common.hpp"
#include "coro/Coroutine.hpp"
#include <algorithm>
#include <deque>
#include <vector>

namespace coro {

Ptr<Hub> hub();        // 获取（必要时创建）当前线程的调度器
void run();            // 在当前线程上运行调度器，直到没有协程可调度为止

// Cleanup Hub for current thread (call before thread exits)
void cleanupHub();     // 清理当前线程的 Hub（线程退出前调用，释放资源）

#ifdef CORO_TESTING
void setNextHubIdForTest(uint64_t value); // 测试专用：注入下一个 Hub ID（调度器实例标识）

// 测试专用调度观测接口（CORO_TESTING 下编译，产品路径不含任何观测存储）
// 入队原因：协程以什么方式进入就绪集合，决定它在 WFQ 里的虚拟时间如何初始化
enum class ScheduleCause {
    Start,   // 由 Hub::start 首次启动
    Yield,   // 自己调用 yield 主动让出
    Unblock, // IO 完成、从 BLOCKED 解除阻塞
    Wake,    // 定时器/事件唤醒（sleep 到期、Event::notify）
    Other    // 其他内部路径
};

// 一次「派发」的观测记录：调度器选中了谁、本轮候选顺序如何
struct DispatchObservation {
    uint64_t dispatchIndex;                      // 1-based 全局真实派发计数
    uint64_t roundIndex;                         // 1-based quiesce 轮次
    CoroutineToken selected;                     // 本次选中的协程
    std::vector<CoroutineToken> roundCandidates; // 本轮冻结的完整候选顺序（含 selected）
    std::vector<CoroutineToken> remainingCandidates; // 派发前待执行顺序（不含 selected）
};

// 一次「入队」的观测记录：谁在什么时候因为什么原因进了就绪集合
struct ScheduleEvent {
    CoroutineToken token;   // 入队协程
    ScheduleCause cause;    // 入队原因
    uint64_t sequence;      // 全局事件序号（1-based）
};

// 注册派发观察者：每次真实派发前回调一次（传值快照，回调内不要持锁）
void setDispatchObserverForTest(std::function<void(DispatchObservation const&)> observer);
// 注册入队观察者：每次协程入就绪集合时回调一次
void setScheduleObserverForTest(std::function<void(ScheduleEvent const&)> observer);
// 清空上述两个观察者（用例结束时调用，避免悬空 lambda）
void clearObserversForTest();
#endif

/**
 * @brief 定时器条目：记录某个协程在 time_ 时刻应当被唤醒（带代际号 generation 防止过期唤醒）。
 *
 * 只存「谁、什么时候」不够：同一协程可能连续做多次带超时的等待，
 * 旧定时器到期时那次等待早已结束，若直接唤醒会唤醒错的对象。
 * 因此带上 generation_，唤醒时与协程当前的 waitGeneration_ 比对，不等则丢弃。
 *
 * 协程只被弱引用持有：等待中的协程由 Coroutine::wait() 的局部 anchor 自持，
 * 提前完成等待的协程可能已经退出，定时器不应把它（含栈内存）拖到到期时刻。
 */
class Timeout {
public:
    // 构造：entry = (到期时刻, 待唤醒协程, 该次等待的代际号)
    Timeout(Time const& time, Ptr<Coroutine> coro, uint64_t generation) : time_(time), coroutine_(coro), generation_(generation) {}
    // priority_queue 是最大堆，但我们需要最早到期的在堆顶，故用 > 反向比较
    bool operator<(Timeout const& rhs) const { return time_ > rhs.time_; }
    // 比较运算符仅用于测试断言/容器查找，真实排序只看 operator<
    bool operator==(Timeout const& rhs) const { return time_ == rhs.time_; }

    Time const& time() const { return time_; }               // 到期时刻（只读引用，避免拷贝）
    Ptr<Coroutine> coroutine() const { return coroutine_.lock(); }  // 到期时提升弱引用；空表示协程已销毁
    uint64_t generation() const { return generation_; }      // 该次等待的代际号
private:
    Time time_;                  // 到期时刻
    WeakPtr<Coroutine> coroutine_;  // 待唤醒的协程（弱引用，不延长其生命周期）
    uint64_t generation_;        // 唤醒代际号（与协程的 waitGeneration_ 对应）
};

// 调度器统计快照：用于观测调度器当前负载
struct SchedulerStats {
    size_t runnable;             // 就绪协程数
    size_t blocked;              // 阻塞于 IO 的协程数
    size_t waiting;              // 等待事件/定时器的协程数
    size_t timers;               // 未到期定时器数
    uint64_t coroutineCreated;   // 累计创建协程数
    size_t maxRunnable;          // 历史就绪队列峰值
};

#ifdef _WIN32
// Windows IOCP 的 overlapped 包装：附带关联协程、传输字节数与错误码
struct Overlapped {
    OVERLAPPED overlapped;       // 系统 OVERLAPPED
    Coroutine* coroutine;        // 该 IO 操作所属的协程（完成后用于 unblock）
    DWORD bytes;                 // 实际传输字节数
    DWORD error;                 // 完成时的错误码
};
#endif

/**
 * @brief 单线程协程调度器：WFQ 就绪队列 + 定时器堆 + IO 多路复用。
 *
 * 核心循环 run() 每轮做三件事：
 *   1) 把已到期的定时器条目取出，唤醒对应协程（先校验代际号）；
 *   2) quiesce()：从就绪集合冻结一小批候选（默认 7 个）依次执行，避免一个
 *      高频协程永久霸占调度器（饥饿）；
 *   3) poll()：没有可运行协程时，阻塞等待 IO 完成/新事件，把完成的协程
 *      转回就绪。
 * 一个线程一个 Hub（thread_local），协程不跨 Hub 迁移，因此内部状态
 * 单线程访问为主，mutex_ 只用于极少数跨线程的入口保护。
 */
class Hub {
public:
    ~Hub();                                          // 析构：清理 IOCP/epoll 句柄与残余定时器
    // 启动一个新协程（默认栈大小），加入就绪集合并返回其指针
    template <typename F>
    Ptr<Coroutine> start(F func) {
        Ptr<Coroutine> coro(new Coroutine(func));
        ++coroutineCreated_;
        schedule(coro, Enqueue::Start);
        return coro;
    }

    // 启动一个新协程，指定栈大小
    template <typename F>
    Ptr<Coroutine> start(F func, uint32_t stackSize) {
        Ptr<Coroutine> coro(new Coroutine(func, stackSize));
        ++coroutineCreated_;
        schedule(coro, Enqueue::Start);
        return coro;
    }
    // 启动一个新协程，指定优先级与栈大小
    //   priority 越大越优先（>=80 权重 4，>=30 权重 2，其余 1），栈默认 256KB
    template <typename F>
    Ptr<Coroutine> startWithPriority(F func, Coroutine::Priority priority, uint32_t stackSize = CORO_STACK_SIZE) {
        Ptr<Coroutine> coro(new Coroutine(func, stackSize, priority));
        ++coroutineCreated_;
        schedule(coro, Enqueue::Start);
        return coro;
    }
    void quiesce();              // 每轮从 WFQ 就绪集合冻结最多 7 个候选并依次执行
    void poll();                 // 等待并处理一次 IO 事件（平台相关，见 .inl）
    void run();                  // 调度器主循环：定时器→quiesce→poll，直到无协程可调度
    SchedulerStats stats() const;  // 取当前统计快照
#ifdef _WIN32
    HANDLE handle() const { return handle_; }      // IOCP 句柄
#else
    int handle() const { return handle_; }         // kqueue/epoll 句柄
#endif
#ifdef CORO_TESTING
    size_t readyCountForTest() const { return ready_.size(); } // 测试专用：就绪集合长度
    size_t pendingCountForTest() const { return pendingRunnable_.size(); } // 测试专用：冻结候选数
    uint64_t roundCountForTest() const { return round_; } // 测试专用：调度轮次
    uint64_t virtualNowForTest() const { return currentVirtualNow(); } // 测试专用：当前虚拟时间
    void injectReadyForTest(Ptr<Coroutine> coro) { schedule(coro, Enqueue::Yield); } // 测试专用：把任意协程塞入就绪集合
    std::vector<CoroutineToken> readyQueueTokensForTest() const; // 测试专用：就绪集合按调度键排序
    std::vector<CoroutineToken> pendingTokensForTest() const { return tokensOf(pendingRunnable_); } // 测试专用：冻结候选的令牌序列
    int blockedCountForTest() const { return blocked_; }   // 测试专用：IO 阻塞计数
    int waitingCountForTest() const { return waiting_; }   // 测试专用：事件/定时器等待计数
#endif
    std::mutex const& mutex() const { return mutex_; }  // 调度器互斥锁（多线程访问 Hub 时使用）

    // 入队原因决定虚拟时间的初始化方式。
    //   Start   : 取当前虚拟时间，保证新协程排在已积累较多虚拟时间的协程之后
    //   Unblock/Wake : 继承阻塞前的 pass_，避免「睡一觉就变高优先级」
    //   Yield   : 已按 stride_ 累加过 pass_，直接重新入堆
    enum class Enqueue { Start, Unblock, Wake, Yield };

private:
    Hub();                       // 私有构造：通过 hub() 创建，初始化 IO 多路复用句柄
    std::vector<Ptr<Coroutine>> ready_;            // WFQ 就绪最小堆
    std::vector<Ptr<Coroutine>> pendingRunnable_;  // 本轮已冻结但尚未执行的就绪协程
    std::priority_queue<Timeout, std::vector<Timeout>> timeout_;  // 定时器最小堆（按到期时间）
    int blocked_;                // 阻塞于 IO 的协程计数
    int waiting_;                // 等待事件/定时器的协程计数
#ifdef _WIN32
    HANDLE handle_;              // IOCP 句柄
#else
    int handle_;                 // kqueue/epoll 句柄
#endif
    std::mutex mutex_;           // 保护 Hub 内部状态的互斥锁
    Time now_;                   // 当前时间缓存（每轮循环刷新）
    uint64_t nextSequence_;      // 下一个入队序号（FIFO 排序用）
    uint64_t nextTokenSequence_; // 下一个完成记录序号（令牌）
    uint64_t round_;             // 调度轮次（仅用于观测）
    uint64_t virtualNow_;        // 就绪集合为空时保留的最后虚拟时间
    uint64_t wokenPendingCount_; // 已唤醒但尚未获得首次派发的目标数（唤醒即抢占 v2）
    uint64_t coroutineCreated_;  // 累计创建协程数
    size_t maxRunnable_;         // 就绪队列历史峰值
    uint64_t hubId_;              // Hub 实例唯一标识（标识）
#ifdef CORO_TESTING
    uint64_t dispatchIndex_;      // 真实派发计数（仅测试观测）
#endif
    std::unordered_map<CoroutineToken, WeakPtr<CompletionRecord>, CoroutineTokenHash> records_; // 完成记录弱注册表（索引）

    // 排序键：(pass_, -staticPriority, sequence_)。
    //   ① pass_ 小者先跑（WFQ 保证长期按权重分配）；
    //   ② pass_ 相同时优先级高者先跑，避免低权重协程刚入队就插队；
    //   ③ 再相同则按入队序号 FIFO，保证公平且可复现（测试可断言顺序）。
    static bool readyBefore(Ptr<Coroutine> const& lhs, Ptr<Coroutine> const& rhs);
    // 反向适配器：把 readyBefore 变成「最大堆也算出最小元素」的比较器
    // （std::priority_queue 是最小元素在堆顶的容器语义需要 operator() 返回 lhs 是否应排在 rhs 之后）
    struct ReadyLater {
        // 返回 true 表示 lhs 比 rhs「更晚」被调度
        bool operator()(Ptr<Coroutine> const& lhs, Ptr<Coroutine> const& rhs) const {
            return readyBefore(rhs, lhs);
        }
    };

    void timeoutIs(Time const& timeout, Ptr<Coroutine> coroutine, uint64_t generation);  // 登记一个定时器
    void schedule(Ptr<Coroutine> coroutine, Enqueue reason);   // 把协程加入就绪集合
    // 计算「当前虚拟时间」：就绪集合非空时取堆顶 pass_，为空时沿用 virtualNow_，
    // 让新入队协程的初始 pass_ 不会比等价老协程更优（防止新协程无限插队）。
    uint64_t currentVirtualNow() const;
    // 把容器（就绪集合或冻结候选）里的协程批量转成令牌序列，供测试断言使用
    template <typename Container>
    static std::vector<CoroutineToken> tokensOf(Container const& container) {
        std::vector<CoroutineToken> tokens;
        tokens.reserve(container.size());
        for (auto const& coroutine : container) tokens.push_back(coroutine->token_);
        return tokens;
    }
    // 就绪协程总数 = 已冻结待执行 + 仍在堆里排队（不含阻塞/等待中的）
    size_t runnableCount() const;
    bool shouldYield(Coroutine const& coroutine) const;  // 判断当前协程是否应让出 CPU
    CoroutineToken allocateToken();                       // 分配一个新的协程令牌（hubId_ + 自增序号）
    void registerRecord(CoroutineToken token, Ptr<CompletionRecord> record);  // 登记完成记录（弱引用，协程销毁后自动失效）
    Ptr<CompletionRecord> findRecord(CoroutineToken token);                   // 按令牌查完成记录，查不到返回空

    // 同样是白名单：调度器是唯一能改协程状态/重新入队的角色
    friend Ptr<Hub> coro::hub();                // 需要构造 Hub 单例
    friend void coro::sleep(Time const& time);  // 需要登记定时器 timeoutIs
    friend class Coroutine;                     // 协程 unblock/exit 时要把自己重新入队
    friend class Event;                         // 事件唤醒等待者时需要 schedule
    friend class Selector;                      // 选择器完成等待后需要 schedule
    friend void coro::yield_if_needed();        // 需要读 shouldYield 判断是否让出
};

// 全局便捷接口：通过当前线程的 Hub 启动协程
// 等价于 hub()->start(func)，适用于「不需要关心返回值」的普通启动
template <typename F>
Ptr<Coroutine> start(F func) {
    return hub()->start(func);
}

// 同上，但可指定栈大小（大栈：深递归；小栈：海量协程）
template <typename F>
Ptr<Coroutine> start(F func, uint32_t stackSize) {
    return hub()->start(func, stackSize);
}

// 同上，可指定优先级（0~100，越大越优先）与栈大小
template <typename F>
Ptr<Coroutine> startWithPriority(F func, Coroutine::Priority priority, uint32_t stackSize = CORO_STACK_SIZE) {
    return hub()->startWithPriority(func, priority, stackSize);
}

// 周期定时器：启动一个协程，执行 func 后休眠 time，循环往复
//   返回该协程指针（可用于 join 或取消）；func 抛异常会终止整个循环
template <typename F>
Ptr<Coroutine> timer(F func, Time const& time) {
    return start([=] {
        std::function<void()> f = func;
        while (true) {
            f();
            coro::sleep(time);
        }
    });
}

}
