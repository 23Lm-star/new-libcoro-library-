/**
 * @file Coroutine.hpp
 * @brief 协程核心类的声明
 *
 * 这是 libcoro 的“心脏”：定义了协程对象 Coroutine、协程栈 Stack，
 * 以及一组全局接口（current/main/yield/sleep 等）。
 * 协程采用“有栈协程”方案——每个协程拥有独立栈，通过汇编实现的
 * coroSwapContext 在协程间切换 CPU 上下文。状态机涵盖
 * NEW→RUNNABLE→RUNNING→(BLOCKED/WAITING)→EXITED 全生命周期。
 */

#pragma once

#include "coro/Common.hpp"
#include "coro/Time.hpp"

// 上下文切换与协程入口的 C 接口（实现在汇编文件中），供 Coroutine 内部调用
extern "C" {
void __cdecl coroSwapContext(coro::Coroutine* from, coro::Coroutine* to);  // 保存 from 上下文、恢复 to 上下文
void __cdecl coroStart() throw();                                          // 新协程的真正入口，调用 func_ 后退出
}

namespace coro {

/**
 * @brief 协程的唯一标识令牌（Token）
 *
 * 由「Hub 实例编号 hubId」+「该 Hub 内自增序号 sequence」组合而成，
 * 因此在同一进程内唯一。之所以不直接用指针：协程对象销毁后地址可能被
 * 复用，而 Token 一旦发出永不重复，可安全用于完成记录（CompletionRecord）
 * 的索引键，不会张冠李戴。
 */
struct CoroutineToken {
    uint64_t hubId;      // 所属调度器（Hub）的实例编号，隔离不同线程/不同 Hub 的序号空间
    uint64_t sequence;   // 该 Hub 内单调递增的序号，保证同一 Hub 内唯一
    // 相等判定：两个字段都相同才算同一个令牌（要求 hash 与之一致）
    bool operator==(CoroutineToken const& rhs) const { return hubId == rhs.hubId && sequence == rhs.sequence; }
};

/**
 * @brief CoroutineToken 的哈希函数，使其可作为 unordered_map 的键。
 *
 * 把两个 64 位字段分别哈希后做「异或 + 左移 1 位」混合，
 * 避免 hubId 固定时（同一 Hub 内所有令牌相同）哈希值退化为常量。
 */
struct CoroutineTokenHash {
    // 计算令牌的哈希值；同一令牌必须得到同一结果
    size_t operator()(CoroutineToken const& token) const {
        return std::hash<uint64_t>()(token.hubId) ^ (std::hash<uint64_t>()(token.sequence) << 1);
    }
};

/**
 * @brief 协程的「完成记录」：跨协程观察完成状态与异常的中转站。
 *
 * 为什么单独抽一个对象：join 方持有的是 weak_ptr，被 join 的协程可能先销毁；
 * 把「是否完成、携带什么异常」放在 CompletionRecord 里，由 shared_ptr 持有，
 * 就能在协程对象消失后仍然读到结果（Hub 内还有一张弱引用注册表按 Token 索引）。
 */
class CompletionRecord {
public:
    // 构造：绑定协程令牌，初始状态为「未完成」、无异常
    explicit CompletionRecord(CoroutineToken token) : token(token), completed(false) {}
    CoroutineToken token;         // 记录所属协程的令牌（用于校验记录与协程是否配对）
    bool completed;               // 协程是否已经结束（正常 return 或抛出异常都算结束）
    std::exception_ptr exception; // 协程逃逸出来的异常；为空表示正常结束
};

#ifdef CORO_TESTING
void setStackAllocationFailureForTest(bool fail); // 测试专用：线程内下一次协程栈分配强制失败
#endif

Ptr<Coroutine> current();              // 获取当前线程上正在执行的协程
Ptr<Coroutine> main();                 // 获取当前线程的“主协程”（调度器运行的载体）
void yield();                          // 当前协程主动让出 CPU，回到调度器
void sleep(Time const& time);          // 当前协程休眠一段时间
void sleep_until(Time const& time);    // 当前协程休眠到指定时间点
void yield_if_needed();                // 若时间片用尽或有更高优先级协程就绪，则让出 CPU
#ifdef _WIN32
LONG WINAPI fault(LPEXCEPTION_POINTERS info);       // Windows 下的异常/错误处理回调
#else
void fault(int signo, siginfo_t* info, void* context);  // Unix 下的信号处理回调
#endif


/**
 * @brief 协程栈：一块按需分配的内存，用于保存协程运行时的栈数据。
 *
 * 布局：[data_, data_+size_)。x86/x64 的栈向低地址增长，因此 begin() 是
 * 「已用尽」的一端（栈溢出方向），end() 是高地址端，也是初始栈顶的起点。
 * 构造时立即按 size 申请内存（不提交物理页，靠首次访问触发缺页由系统提交）。
 */
class Stack {
public:
    Stack(uint32_t size);                    // 按指定字节数申请栈内存
    ~Stack();                                // 释放栈内存
    uint8_t* end() { return data_+size_; }   // 栈顶（高地址端，x86 栈向低增长，所以这里是“满”端）
    uint8_t* begin() { return data_; }       // 栈底（低地址端）
private:
    uint8_t* data_;                          // 栈内存起始地址
    uint64_t size_;                          // 栈大小（字节）
    friend class Coroutine;                  // 仅 Coroutine 需要读写栈指针与内存
};

// 协程被强制退出时抛出的异常类型（内部用于打断协程执行流）
class ExitException {
};

/**
 * @brief 有栈协程对象：一次函数执行的独立上下文。
 *
 * 一个 Coroutine 拥有自己的栈、优先级、WFQ 虚拟时间（pass_）与状态。
 * 生命周期由 shared_ptr 管理（继承 enable_shared_from_this，
 * 以便在协程内部安全地把自己交出去）。创建后并不会立刻运行，
 * 而是由 Hub::start/schedule 放入就绪集合，等调度器挑中才首次切入。
 */
class Coroutine : public std::enable_shared_from_this<Coroutine> {
public:
    typedef uint8_t Priority;                       // 优先级类型：0~100，越大越优先
    static const Priority DefaultPriority = 50;     // 默认优先级 50
    // WFQ 权重：静态优先级 >=80 -> 4，>=30 -> 2，其余 -> 1。
    // 权重越大，每次被服务时能连续消耗的预算越多（等价于分到更多带宽）。
    static uint8_t weightFor(Priority priority) {
        return priority >= 80 ? uint8_t(4) : (priority >= 30 ? uint8_t(2) : uint8_t(1));
    }
    // 服务成本 stride = Q / weight，取 Q = 4，使成本为整数 {1,2,4}。
    // pass_ 每次被调度就 += stride_，数值越小越早被再次选中，从而按权重分配 CPU。
    static uint8_t strideFor(Priority priority) {
        return uint8_t(4 / weightFor(priority));
    }
    // 协程状态机
    enum Status {
        NEW,       // 刚创建，尚未首次运行
        RUNNABLE,  // 就绪，等待调度器挑选执行
        RUNNING,   // 正在 CPU 上执行
        BLOCKED,   // 阻塞于 IO（如 socket 读写），等 IO 完成唤醒
        WAITING,   // 等待事件/定时器（如 sleep、event.wait）
        DELETED,   // 已被标记删除，等待清理
        EXITED,    // 已退出，执行完毕
    };

    ~Coroutine();                                   // 析构：释放栈与相关资源（不负责唤醒 join 者，退出路径已在 exit() 中处理）

    // 构造一组重载：可指定栈大小与优先级，func 为协程函数体
    //   参数 func      : 协程要执行的函数对象（无参、无返回值），内部被包成 std::function<void()>
    //   参数 stackSize : 本协程独立栈的字节数，默认 CORO_STACK_SIZE（256KB）
    //   参数 priority  : 静态优先级 0~100，超过 100 会被夹到 100；默认 50
    //   注意：构造只做准备（搭初始栈帧），不会立即执行；需由 Hub::start 入队后才跑
    template <typename F>
    Coroutine(F func) : stack_(CORO_STACK_SIZE), priority_(DefaultPriority), weight_(weightFor(DefaultPriority)), stride_(strideFor(DefaultPriority)), pass_(0), dispatchCount_(0) { init(func); }

    // 同上，但可显式指定栈大小（大栈用于深递归，小栈用于海量协程省内存）
    template <typename F>
    Coroutine(F func, uint32_t stackSize) : stack_(stackSize), priority_(DefaultPriority), weight_(weightFor(DefaultPriority)), stride_(strideFor(DefaultPriority)), pass_(0), dispatchCount_(0) { init(func); }
    // 同上，同时指定栈大小与优先级（优先级会被夹紧到 <=100，并据此换算 weight_/stride_）
    template <typename F>
    Coroutine(F func, uint32_t stackSize, Priority priority) : stack_(stackSize), priority_(priority <= 100 ? priority : 100), weight_(weightFor(priority <= 100 ? priority : 100)), stride_(strideFor(priority <= 100 ? priority : 100)), pass_(0), dispatchCount_(0) { init(func); }
    Status status() const { return status_; }       // 查询当前状态
    void join();                                    // 等待该协程退出（阻塞直到 EXITED）
    bool join(const Time& timeout);                 // 等待该协程退出，最多等 timeout
    // 超时策略：
    //   ReturnOnTimeout    - 一到超时就返回（调用方自己决定后续怎么办）
    //   WaitUntilCompleted - 忽略超时，一直等到对方真正结束
    enum class JoinTimeoutPolicy { ReturnOnTimeout, WaitUntilCompleted };
    // join 结果：completed=对方是否真的结束了；timedOut=是否因超时提前返回
    struct JoinResult { bool completed; bool timedOut; };
    // 带策略的 join：timeout 为最长等待时长，policy 决定超时后是返回还是继续等
    //   返回：{是否完成, 是否超时}；若对方以异常结束，此处不抛出，异常由 joinChecked/rethrowException 取用
    JoinResult joinWithPolicy(const Time& timeout, JoinTimeoutPolicy policy = JoinTimeoutPolicy::ReturnOnTimeout);
    // 不带超时的「带检查 join」：等到对方结束后返回 {true,false}，并可通过 exception() 读取其异常
    JoinResult joinChecked();
    // 带超时的「带检查 join」：超时返回 {false,true}；对方结束则 {true,false}
    JoinResult joinChecked(const Time& timeout);
    // 取对方逃逸出来的异常（无异常返回空 exception_ptr）；不抛出
    std::exception_ptr exception() const;
    // 对方是否以异常结束（等价于 exception() != nullptr）
    bool hasException() const;
    // 若对方以异常结束，则把该异常重新抛出；否则什么都不做
    void rethrowException() const;
#ifdef CORO_TESTING
    void unblockForTest() { unblock(); }   // 测试专用：直接触发解除阻塞路径（可注入非法状态）
    void waitForTest(uint64_t generation) { wait(generation); } // 测试专用：用指定代际号进入等待
    CoroutineToken tokenForTest() const { return token_; } // 测试专用：读取复合 Token（令牌）
    uint64_t dispatchCountForTest() const { return dispatchCount_; } // 测试专用：实际调度次数
    uint64_t passForTest() const { return pass_; } // 测试专用：虚拟时间
    uint8_t weightForTest() const { return weight_; } // 测试专用：WFQ 权重
    uint8_t strideForTest() const { return stride_; } // 测试专用：WFQ 服务成本
    Priority priorityForTest() const { return priority_; } // 测试专用：静态优先级
#endif

private:
    Coroutine();                                    // 私有构造：专供主协程使用（无独立栈）
    // 初始化协程：搭好初始栈帧，使首次切换即进入 func
    //   具体做法：把栈顶按 ABI 对齐后，压入 coroStart 作为「返回地址」，
    //   再把 stackPointer_ 指向该位置，于是 swap 过去时就像从 coroStart 返回一样开始执行
    void init(std::function<void()> const& func);
    // 状态转移操作：所有状态机写入的唯一入口按操作名分派合法转移
    enum class Transition { Yield, Block, Unblock, Wait, Exit, SwapEnter };
    // 执行一次状态转移并集中做合法性判定
    //   返回 1 = 状态已改变；0 = 合法但无需改变；-1 = 非法（已上报，调用方按策略收尾）
    int applyTransition(Transition op);
    static char const* statusName(Status status);   // 状态名（仅诊断输出使用）
    void commit(uint64_t addr);                     // 提交栈内存页（用于栈溢出检测时的页保护）
    void exit();                                    // 协程退出处理：改状态为 EXITED 并唤醒所有 join 者
    void start() throw();                           // 协程真正入口：调用 func_，正常或异常退出后调用 exit()
    void swap();                                    // 从当前协程切换到本协程（更新 coroCurrent 并切上下文）
    void yield();                                   // 让出 CPU：状态 RUNNING→RUNNABLE，切回主协程
    void block();                                   // 阻塞：状态 RUNNING→BLOCKED，blocked_++，切回主协程
    void unblock();                                 // 解除阻塞：状态 BLOCKED→RUNNABLE，blocked_--，重新入队
    uint64_t beginWait();                           // 开始一次等待：自增 waitGeneration_，返回本次代际号
    void wait(uint64_t generation);                 // 进入 WAITING 状态并切回主协程，等待被唤醒
    bool completeWait(uint64_t generation, WaitOutcome outcome);  // 完成等待：校验代际，置结局，重新入队
    WaitOutcome waitOutcome(uint64_t generation) const;           // 查询某代际等待的结局
    void notify();                                  // 唤醒当前代际的等待（事件通知用）
    bool isMain() { return !stack_.begin(); }       // 是否为主协程（主协程无独立栈，data_ 为空）

    uint8_t* stackPointer_;        // 当前栈顶指针（上下文切换时保存/恢复的位置）
    std::function<void()> func_;   // 协程函数体
    Status status_;                // 当前状态
    Stack stack_;                  // 协程独立栈
    Ptr<Event> event_;             // 用于 join 的事件：协程退出时 notifyAll
    Priority priority_;            // 静态优先级（决定权重与同 pass 时的先后）
    uint8_t weight_;               // WFQ 权重（4/2/1）
    uint8_t stride_;               // 每次服务消耗的虚拟时间（1/2/4）
    uint64_t pass_;                // 虚拟时间：就绪集合按 (pass_, -priority_, sequence_) 排序
    uint64_t dispatchCount_;       // 实际被调度次数
    uint64_t sequence_;            // 入队序号（FIFO 排序用）
    Time sliceDeadline_;           // 当前时间片的截止时刻（时间片轮转用）
    bool wokenPending_ = false;        // 唤醒即抢占：已被 Wake/Unblock 唤醒、尚未获得首次派发
    uint64_t waitGeneration_;      // 等待代际号：每次 beginWait 自增，防止过期唤醒
    WaitOutcome waitOutcome_;      // 当前等待的结局（Event/Timeout/Pending）
    CoroutineToken token_;         // 当前进程内唯一 Token（令牌）
    Ptr<CompletionRecord> completion_; // 完成记录（完成状态与异常）
    std::exception_ptr exception_;  // 协程自身保留的最终业务异常
    Ptr<CompletionRecord> lockCompletion() const;   // 原子地取出完成记录强引用（为空时懒创建一个绑定了本协程令牌的记录）

    // 以下是「友元白名单」：这些全局接口/类需要访问 Coroutine 的私有状态
    // （状态切换、栈指针、代际号等），刻意不做成 public 以免被外部误用。
    friend Ptr<Coroutine> coro::current();          // 需要读/写「当前协程」的 TLS 指针
    friend Ptr<Coroutine> coro::main();             // 需要创建并缓存主协程
    friend void coro::yield();                      // 需要调用私有 yield()
    friend void coro::sleep(Time const& time);      // 需要调用 beginWait/wait 并登记定时器
    friend void coro::yield_if_needed();            // 需要读优先级/时间片判断是否让出
    friend void ::coroStart() throw();              // 汇编入口需要调用 start()
#ifdef _WIN32
    friend LONG WINAPI coro::fault(LPEXCEPTION_POINTERS info);              // 异常处理里要把协程标记为已退出
#else
    friend void coro::fault(int signo, siginfo_t* info, void* context);     // 信号处理里要把协程标记为已退出
#endif
    friend class coro::Hub;                         // 调度器需要直接改状态、重新入队、读 pass_/stride_
    friend class coro::Socket;                      // IO 路径需要在阻塞前 block()、完成后 unblock()
    friend class coro::Event;                       // 事件需要在 wait 前后操作代际号与等待结局
    friend class EventRecord;                       // 等待记录需要调用 completeWait() 唤醒协程
    friend class coro::Selector;                    // 选择器需要直接完成/取消某次等待
};

}
