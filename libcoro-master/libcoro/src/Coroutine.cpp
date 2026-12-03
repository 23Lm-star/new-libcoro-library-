/**
 * @file Coroutine.cpp
 * @brief 协程核心实现：栈管理、状态机、上下文切换、等待/唤醒、join
 *
 * 本文件实现 Coroutine 类的全部运行时行为，包括：
 *   - coroCurrent 线程局部指针：标识每个线程当前运行的协程
 *   - StackFrame 初始栈帧布局：与汇编 coroSwapContext 的压栈顺序严格对应
 *   - 协程状态机切换：yield/block/wait/completeWait/swap 等
 *   - 全局接口 current/main/yield/sleep/sleep_until/yield_if_needed
 * 协程采用协作式调度，切换通过汇编 coroSwapContext 完成；主协程没有独立栈，
 * 是调度器（Hub）运行所在的载体。
 */

#include "coro/Common.hpp"
#include "coro/Coroutine.hpp"
#include "coro/Hub.hpp"
#include "coro/Error.hpp"
#include "coro/Event.hpp"
#include "coro/Diagnostics.hpp"

#ifdef CORO_TESTING
namespace {
thread_local bool tlsStackAllocFailure = false;
}
namespace coro {
void setStackAllocationFailureForTest(bool fail) { tlsStackAllocFailure = fail; }
}
#endif

extern "C" {
// 线程局部存储，每个线程有自己的当前协程指针
thread_local coro::Coroutine* coroCurrent = nullptr;

// 汇编侧写回的「当前协程」指针：上下文切换完成后，汇编会把 to 协程写进这个变量。
// 用 C 链接（extern "C"）是为了让 .asm/.s 能按无名字修饰的符号名直接访问。
void __cdecl coroSetCurrent(coro::Coroutine* coroutine) {
    coroCurrent = coroutine;
}
}

// 初始化当前线程的 coroCurrent
static void initCoroCurrent() {
    if (!coroCurrent) {
        coroCurrent = coro::main().get();
    }
}

// 新协程的真正入口：由汇编在首次切换到新协程时通过 ret 跳转进来。
// 它调用协程函数 func_，执行完毕后进入 exit() 流程。
void coroStart() throw() { coroCurrent->start(); }

// 根据平台引入上下文切换的汇编实现（.inl 内联文件）
#ifdef _WIN32
#include "Coroutine.win.inl"
#else
#include "Coroutine.unix.inl"
#endif


namespace coro {

// StackFrame 描述新协程初始栈帧的内存布局。
// 该布局必须与 coroSwapContext 的弹栈顺序严格一致，否则首次切换即崩。
// 不同平台/位宽下需保存的段寄存器与通用寄存器略有不同。
#if defined(_WIN64)
struct StackFrame {
    uint8_t xmm6[16];     // Windows x64 非易失 XMM 寄存器保存槽
    uint8_t xmm7[16];
    uint8_t xmm8[16];
    uint8_t xmm9[16];
    uint8_t xmm10[16];
    uint8_t xmm11[16];
    uint8_t xmm12[16];
    uint8_t xmm13[16];
    uint8_t xmm14[16];
    uint8_t xmm15[16];
    void* gs16;       // gs 段基址相关（Windows x64 用 gs 段访问 TEB/SEH）
    void* gs8;
    void* gs0;
    void* r15;        // 通用寄存器（callee-saved 优先）
    void* r14;
    void* r13;
    void* r12;
    void* r11;
    void* r10;
    void* r9;
    void* r8;
    void* rdi;
    void* rsi;
    void* rdx;
    void* rcx;
    void* rbx;
    void* rax;
    void* rbp;
    void* returnAddr; // “返回地址”——新协程首次 ret 时跳转到的目标，即 coroStart
    uint8_t padding[72]; // Windows x64 调用约定要求的 home area（影子空间）
};
#elif defined(_WIN32)
struct StackFrame {
    void* fs8;        // fs 段（Windows x86 用 fs 段访问 TEB/SEH 链）
    void* fs4;
    void* fs0;
    void* rdi;
    void* rsi;
    void* rdx;
    void* rcx;
    void* rbx;
    void* rax;
    void* rbp;
    void* returnAddr;
};
#else
struct StackFrame {
    void* r15;        // Unix x64 通用寄存器
    void* r14;
    void* r13;
    void* r12;
    void* r11;
    void* r10;
    void* r9;
    void* r8;
    void* rdi;
    void* rsi;
    void* rdx;
    void* rcx;
    void* rbx;
    void* rax;
    void* rbp;
    void* returnAddr;
    void* padding;
};
#endif

// 把 addr 向下取整到 multiple 的整数倍（用于页对齐）
uint64_t pageRound(uint64_t addr, uint64_t multiple) {
    return (addr/multiple)*multiple;
}

// 获取系统页大小（Windows 返回 dwPageSize*8，Unix 用 sysconf）
uint64_t pageSize() {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize*8;
#else
    return sysconf(_SC_PAGESIZE);
#endif
}

char const* Coroutine::statusName(Status status) {
    switch (status) {
    case Coroutine::NEW: return "NEW";
    case Coroutine::RUNNABLE: return "RUNNABLE";
    case Coroutine::RUNNING: return "RUNNING";
    case Coroutine::BLOCKED: return "BLOCKED";
    case Coroutine::WAITING: return "WAITING";
    case Coroutine::DELETED: return "DELETED";
    case Coroutine::EXITED: return "EXITED";
    }
    return "UNKNOWN";
}

// 分配协程栈；size 为 0 时（主协程）不分配。
// Windows：VirtualAlloc 页对齐分配，自低向高布局 [slack 已提交页][guard 保护页][可用栈]。
// guard 用 PAGE_GUARD（一次性）：越界首触转成访问违例/栈溢出码，内核先解除该页
// guard 再分发异常，SEH __except 才能在协程栈上被接住（纯 PAGE_NOACCESS 时分发器
// 写异常记录本身也落在禁访页，直接二次故障崩溃）。
// slack 页：异常分发要把 EXCEPTION_RECORD+CONTEXT（约 1.5KB）写到 rsp 下方，若 rsp
// 恰落在 guard 页底部会伸进保留未提交区造成二次故障；slack 页保证分发成功。
// 可用容量 = total − 2 页（guard+slack）；total 不足 3 页时抬到 3 页。
// VirtualAlloc 返回清零页，无需再 memset（memset 会消耗 guard 标记）。
// Unix：保持原 malloc 路径（Linux/macOS 适配不在本任务范围）。
Stack::Stack(uint32_t size) : data_(0), size_(size) {
    if (size == 0) { return; }
#ifdef CORO_TESTING
    if (tlsStackAllocFailure) {
        CORO_VIOLATION(ViolationKind::Resource, "Stack::Stack", "test-injected allocation success", "failure");
        throw std::bad_alloc();
    }
#endif
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    uint64_t pagesize = info.dwPageSize;
    uint64_t total = ((uint64_t)size + pagesize - 1) / pagesize * pagesize;
    if (total < 3*pagesize) { total = 3*pagesize; }
    data_ = (uint8_t*)VirtualAlloc(0, total, MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE);
    if (!data_) {
        CORO_VIOLATION(ViolationKind::Resource, "Stack::Stack", "VirtualAlloc succeeds", "null");
        throw std::bad_alloc();
    }
    DWORD oldProtect = 0;
    if (!VirtualProtect(data_+pagesize, pagesize, PAGE_READWRITE|PAGE_GUARD, &oldProtect)) {
        CORO_VIOLATION(ViolationKind::Resource, "Stack::Stack", "VirtualProtect succeeds", "failed");
        VirtualFree(data_, 0, MEM_RELEASE);   // 构造失败不会调用析构，先归还内存
        data_ = 0;
        throw SystemError();
    }
    size_ = total;
#else
    data_ = (uint8_t*)malloc(size);
    if (!data_) {
        CORO_VIOLATION(ViolationKind::Resource, "Stack::Stack", "malloc succeeds", "null");
        throw std::bad_alloc();
    }
    memset(data_, 0, size);
#endif
}

// 释放栈内存。主协程的栈为空（data_ == 0），这里什么也不做
// Windows 用 VirtualFree 整块释放（guard 保护页随保留区一起归还）
// Unix 用 free；析构发生在主协程栈上（见 swap() 的回收点说明），不会踩到待释放的栈
Stack::~Stack() {
    if (data_) {
#ifdef _WIN32
        VirtualFree(data_, 0, MEM_RELEASE);
#else
        free(data_);
#endif
    }
}

// 主协程专用构造：无独立栈（size=0），状态直接为 RUNNING，
// event_ 用于支持对其 join（一般不会 join 主协程）
Coroutine::Coroutine() : stack_(0), priority_(DefaultPriority), weight_(weightFor(DefaultPriority)), stride_(strideFor(DefaultPriority)), pass_(0), dispatchCount_(0), sequence_(0), waitGeneration_(0), waitOutcome_(WaitOutcome::Pending), token_{0, 0} {
    status_ = Coroutine::RUNNING;
    stackPointer_ = 0;
    event_.reset(new Event);
}

// 析构：若协程尚未退出且非 NEW，则切过去让它走完退出流程再回收
Coroutine::~Coroutine() {
    if (!stack_.begin()) {
        // 主协程分支：没有独立栈（data_ 为空），不可能也不需要在析构时切换上下文，直接返回
    } else if (status_ != Coroutine::EXITED && status_ != Coroutine::NEW) {
        // 阻塞中的协程无法在析构上下文安全续跑（会执行依赖 IO 完成的代码），
        // 析构不能抛异常，按需求裁定保留进程级终止。
        if (status_ == Coroutine::BLOCKED) {
            CORO_VIOLATION(ViolationKind::InternalInvariant, "~Coroutine", "not BLOCKED", statusName(status_));
            std::terminate();
        }
        status_ = Coroutine::DELETED;   // 标记为删除，切过去后 start() 会捕获 ExitException 退出
        swap();
        if (status_ != Coroutine::EXITED) {
            CORO_VIOLATION(ViolationKind::InternalInvariant, "~Coroutine", "EXITED after swap", statusName(status_));
            std::terminate();
        }
    }
}

// 初始化一个新协程：搭好初始栈帧，使其首次被 swap 进来时从 coroStart 开始执行 func
void Coroutine::init(std::function<void()> const& func) {
    coro::main();                       // 确保主协程已创建（副作用：注册信号处理等）
    event_.reset(new Event);
    token_ = hub()->allocateToken();
    completion_.reset(new CompletionRecord(token_));
    hub()->registerRecord(token_, completion_);
    func_ = func;
    status_ = Coroutine::NEW;
    // 校验 stackPointer_ 在对象内存布局中的位置（与汇编偏移对应）；不匹配则无法安全运行
    if ((((uint8_t*)this)+2*sizeof(uint8_t*))!=(uint8_t*)&stackPointer_) {
        CORO_VIOLATION(ViolationKind::InternalInvariant, "Coroutine::init", "stackPointer_ at offset 2*sizeof(void*)", "unexpected layout");
        throw ContractViolation("Coroutine: stackPointer_ layout mismatch");
    }

    StackFrame frame;
    memset(&frame, 0, sizeof(frame));
#ifdef _WIN64
    frame.gs0 = (void*)-1;              // gs:[0] 为 SEH 链头，-1 表示空链
    frame.gs8 = stack_.end();           // gs:[8] 栈基址
    frame.gs16 = stack_.begin();        // gs:[16] 栈界限
#elif defined(_WIN32)
    frame.fs0 = (void*)-1;              // fs:[0] SEH 链头
    frame.fs4 = stack_.end();           // fs:[4] 栈基址
    frame.fs8 = stack_.begin();         // fs:[8] 栈界限
#endif
    frame.returnAddr = (void*)coroStart;  // 首次 ret 跳到 coroStart

    // 把初始栈帧拷贝到栈顶（高地址端），并让 stackPointer_ 指向它
    stackPointer_ = stack_.end();
    stackPointer_ -= sizeof(frame);
    memcpy(stackPointer_, &frame, sizeof(frame));
}

// 状态转移唯一入口：合法性集中在此判定，失败时上报并返回 -1 交由调用方收尾。
// 返回 1 = 已改变；0 = 合法无需改变；-1 = 非法（已上报）。
int Coroutine::applyTransition(Transition op) {
    auto operationName = [&]() -> char const* {
        switch (op) {
        case Transition::Yield: return "yield";
        case Transition::Block: return "block";
        case Transition::Unblock: return "unblock";
        case Transition::Wait: return "wait";
        case Transition::Exit: return "exit";
        case Transition::SwapEnter: return "swap";
        }
        return "unknown";
    };
    auto illegal = [&](char const* expected) {
        CORO_VIOLATION(ViolationKind::StateTransition, operationName(), expected, statusName(status_));
        return -1;
    };

    switch (op) {
    case Transition::Yield:
        if (status_ == RUNNING) { status_ = RUNNABLE; return 1; }
        if (status_ == EXITED || status_ == DELETED) return 0;
        return illegal("RUNNING/EXITED/DELETED");
    case Transition::Block:
        if (status_ == RUNNING) { status_ = BLOCKED; return 1; }
        if (status_ == EXITED || status_ == DELETED) return 0;
        return illegal("RUNNING/EXITED/DELETED");
    case Transition::Wait:
        if (status_ == RUNNING) { status_ = WAITING; return 1; }
        if (status_ == EXITED || status_ == DELETED) return 0;
        return illegal("RUNNING/EXITED/DELETED");
    case Transition::Unblock:
        if (status_ == BLOCKED) { status_ = RUNNABLE; return 1; }
        return illegal("BLOCKED");
    case Transition::Exit:
        if (status_ == RUNNING) { status_ = EXITED; return 1; }
        if (status_ == DELETED || status_ == EXITED) return 0;
        // 恢复动作：非法状态也强制落到 EXITED，保证 join 者被唤醒、不留下悬空状态
        illegal("RUNNING/DELETED");
        status_ = EXITED;
        return 1;
    case Transition::SwapEnter:
        if (status_ == RUNNABLE || status_ == NEW || status_ == BLOCKED) { status_ = RUNNING; return 1; }
        if (status_ == DELETED) return 0;
        if (status_ == RUNNING) return 0;   // 已在运行，调用方据此跳过切换
        return illegal("RUNNABLE/NEW/BLOCKED/DELETED/RUNNING");
    }
    return illegal("known operation");
}

// 主动让出 CPU：RUNNING→RUNNABLE，切回主协程（调度器）
void Coroutine::yield() {
    Ptr<Coroutine> anchor = shared_from_this();   // 持有自身引用，防止切换期间被回收
    if (coroCurrent != this) {
        CORO_VIOLATION(ViolationKind::Contract, "Coroutine::yield", "current coroutine == this", "another coroutine");
        throw ContractViolation("yield: not the current coroutine");
    }
    if (applyTransition(Transition::Yield) < 0) {
        throw ContractViolation("yield: illegal state transition");
    }
    main()->swap();
}

// 阻塞于 IO：RUNNING→BLOCKED，blocked_++，切回主协程等待 IO 完成唤醒
void Coroutine::block() {
    Ptr<Coroutine> anchor = shared_from_this();
    if (coroCurrent != this) {
        CORO_VIOLATION(ViolationKind::Contract, "Coroutine::block", "current coroutine == this", "another coroutine");
        throw ContractViolation("block: not the current coroutine");
    }
    if (applyTransition(Transition::Block) < 0) {
        throw ContractViolation("block: illegal state transition");
    }
    hub()->blocked_++;
    main()->swap();
}

// IO 完成：BLOCKED→RUNNABLE，blocked_--，重新加入就绪队列
void Coroutine::unblock() {
    // 恢复动作：非法状态只上报并直接返回，不改 blocked_、不入就绪队列
    if (applyTransition(Transition::Unblock) < 0) {
        return;
    }
    hub()->blocked_--;
    hub()->schedule(shared_from_this(), Hub::Enqueue::Unblock);
}

// 开始一次新的等待：自增代际号，清空上次结局，返回本次代际号
// 代际号用于区分“过期唤醒”与“本次唤醒”，避免旧 notify 误触发新等待
uint64_t Coroutine::beginWait() {
    ++waitGeneration_;
    waitOutcome_ = WaitOutcome::Pending;
    return waitGeneration_;
}

// 进入等待：RUNNING→WAITING，waiting_++，切回主协程，直到被 completeWait 唤醒
void Coroutine::wait(uint64_t generation) {
    Ptr<Coroutine> anchor = shared_from_this();
    if (coroCurrent != this) {
        CORO_VIOLATION(ViolationKind::Contract, "Coroutine::wait", "current coroutine == this", "another coroutine");
        throw ContractViolation("wait: not the current coroutine");
    }
    // 代际不匹配说明这是一次过期等待：进入 WAITING 后没有对应的唤醒来源，会永久挂起
    if (generation != waitGeneration_) {
        CORO_VIOLATION(ViolationKind::WaitGeneration, "Coroutine::wait", "generation == waitGeneration_", "stale generation");
        throw ContractViolation("wait: stale generation");
    }
    if (applyTransition(Transition::Wait) < 0) {
        throw ContractViolation("wait: illegal state transition");
    }
    hub()->waiting_++;
    main()->swap();
}

// 完成等待：仅当状态/代际/结局都匹配时才唤醒，置结局为 outcome，重新入队
// 返回是否成功唤醒（失败说明这次唤醒已过期或协程已不在等该事件）
bool Coroutine::completeWait(uint64_t generation, WaitOutcome outcome) {
    if (status_ != Coroutine::WAITING || generation != waitGeneration_ || waitOutcome_ != WaitOutcome::Pending) {
        return false;
    }
    waitOutcome_ = outcome;
    status_ = Coroutine::RUNNABLE;
    hub()->waiting_--;
    hub()->schedule(shared_from_this(), Hub::Enqueue::Wake);
    return true;
}

// 查询某代际等待的结局：代际不匹配返回 Pending（说明已开始新一轮等待）
WaitOutcome Coroutine::waitOutcome(uint64_t generation) const {
    return generation == waitGeneration_ ? waitOutcome_ : WaitOutcome::Pending;
}

// 用当前代际号唤醒（事件通知时调用）
void Coroutine::notify() {
    completeWait(waitGeneration_, WaitOutcome::Event);
}

// DEF-02 回收表：协程的自引用不再挂在永不返回的 start() 栈帧上（那会让每个完成
// 协程连对象带栈永久滞留），改为登记到线程局部回收表；协程置 EXITED 后，由运行在
// 主协程栈上的 swap() 回收点清除条目，析构因此发生在主协程栈（安全）。
// 线程退出时仅释放已退出协程；仍未退出的条目故意保留强引用（与旧行为一致：旧码在
// 此场景同样泄漏），避免在非调度上下文触发 ~Coroutine 的强杀切换。
struct ReclaimList {
    std::vector<Ptr<Coroutine>> items;
    ~ReclaimList() {
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i]->status() != Coroutine::EXITED) {
                new Ptr<Coroutine>(std::move(items[i]));
            }
        }
    }
};
static thread_local ReclaimList s_reclaim;

// 从当前协程切换到本协程：更新 coroCurrent，调用汇编 coroSwapContext 切上下文
void Coroutine::swap() {
    Coroutine* current = coroCurrent;
    if (status_ == Coroutine::RUNNING) return;     // 已在运行，无需切换
    if (applyTransition(Transition::SwapEnter) < 0) {
        // 切换一个已退出/非法状态的协程会破坏调度器状态，上下文不可恢复
        std::terminate();
    }
    coroCurrent = this;
    coroSwapContext(current, this);                // 保存 current、恢复 this 的上下文
    // ——切回 current 后从这里继续——
    switch (coroCurrent->status_) {
    case Coroutine::DELETED: if (!coroCurrent->isMain()) { throw ExitException(); } break;  // 被删除：抛异常跳出
    case Coroutine::RUNNING: break;
    default:
        CORO_VIOLATION(ViolationKind::StateTransition, "swap.return", "RUNNING/DELETED", statusName(coroCurrent->status_));
        if (coroCurrent != main().get()) {
            throw ContractViolation("swap: resumed in illegal state");
        }
        break;
    }
    // 回收点：当前正运行在主协程栈上，清除已完成协程的自引用。
    // dying 在本块末尾析构——仍在主协程栈，~Coroutine 对 EXITED 仅释放成员
    // （含 Stack 的 VirtualFree），不再使用已退出协程的栈，安全。
    if (coroCurrent == main().get()) {
        std::vector<Ptr<Coroutine>> dying;
        std::vector<Ptr<Coroutine>> keep;
        for (size_t i = 0; i < s_reclaim.items.size(); ++i) {
            Ptr<Coroutine>& p = s_reclaim.items[i];
            if (p->status() == Coroutine::EXITED) { dying.push_back(std::move(p)); }
            else { keep.push_back(std::move(p)); }
        }
        s_reclaim.items.swap(keep);
    }
}

// 新协程入口（由 coroStart 调用）：执行 func_，正常结束或被删除后走 exit()
void Coroutine::start() throw() {
    s_reclaim.items.push_back(shared_from_this());  // 自引用登记回收表，防止执行期间被回收
    try {
        func_();
        exit();
    } catch(ExitException const&) {                // 被标记 DELETED 时通过抛 ExitException 中断
        exit();
    } catch(...) {
        exception_ = std::current_exception();
        completion_->exception = exception_;
        exit();
    }
    // func_/exit() 均不返回；走到这里说明协程入口被异常恢复，上下文不可恢复
    CORO_VIOLATION(ViolationKind::InternalInvariant, "Coroutine::start", "never returns", "returned");
    std::terminate();
}

// 退出协程：状态置 EXITED，唤醒所有 join 者，切回主协程后再不返回
void Coroutine::exit() {
    if (coroCurrent != this) {
        // exit 只可能由本协程的 start() 调用；上下文不一致时无法安全收尾
        CORO_VIOLATION(ViolationKind::InternalInvariant, "Coroutine::exit", "current coroutine == this", "another coroutine");
        std::terminate();
    }
    applyTransition(Transition::Exit);   // 非法状态也会被强制落到 EXITED（已上报）
    if (completion_) completion_->completed = true;
    event_->notifyAll();   // 唤醒所有等待 join 的协程
    completion_.reset();
    main()->swap();
    // 切回调度器后本协程不应再被恢复；上下文已不可恢复，按需求裁定兜底终止
    CORO_VIOLATION(ViolationKind::InternalInvariant, "Coroutine::exit", "never resumed after exit", "resumed");
    std::terminate();
}

// 无限等待该协程退出：循环 event_.wait() 直到状态变为 EXITED
void Coroutine::join() {
    if (current().get() == this) {     // 不能 join 自己
        CORO_VIOLATION(ViolationKind::SelfJoin, "Coroutine::join", "target != current", "self");
        throw ContractViolation("join: coroutine cannot join itself");
    }
    while (status_ != Coroutine::EXITED) {
        event_->wait();
    }
}

// 带超时的 join：超时立即返回 false
bool Coroutine::join(const Time& timeout) {
    return joinWithPolicy(timeout).completed;
}

// 带策略的 join：可在超时时选择立即返回或继续等到完成
Coroutine::JoinResult Coroutine::joinWithPolicy(const Time& timeout, JoinTimeoutPolicy policy) {
    if (current().get() == this) {
        CORO_VIOLATION(ViolationKind::SelfJoin, "Coroutine::joinWithPolicy", "target != current", "self");
        throw ContractViolation("join: coroutine cannot join itself");
    }
    Time end = Time::now() + timeout;            // 计算截止时刻
    bool timedOut = false;
    while (status_ != Coroutine::EXITED) {
        Time remaining = end - Time::now();
        if (remaining <= Time::sec(0)) {          // 时间已用尽
            timedOut = true;
            if (policy == JoinTimeoutPolicy::ReturnOnTimeout) {
                return {false, true};             // 立即返回：未完成、已超时
            }
            join();                               // 强制等到完成
            return {true, true};                  // 完成、曾超时
        }
        if (!event_->timedWaitFor(remaining)) {   // 带超时等待退出事件
            timedOut = true;
            if (policy == JoinTimeoutPolicy::ReturnOnTimeout && status_ != Coroutine::EXITED) {
                return {false, true};
            }
        }
    }
    return {true, timedOut};
}

/**
 * @brief 取出本协程的完成记录（强引用）
 * @return 完成记录 shared_ptr；若记录已随协程结束被释放则返回空
 *
 * 完成记录放在 Hub 的弱引用表里，所以要先按 token_ 去查、再 lock。
 * joinChecked 系列靠它在「协程对象已销毁」后仍能读到异常，
 * 这是与 exception_ 成员（只在本对象存活时可读）的互补路径。
 */
Ptr<CompletionRecord> Coroutine::lockCompletion() const {
    return hub()->findRecord(token_);
}

/**
 * @brief 等待本协程结束，并把它的异常重新抛给调用方
 * @return {是否完成, 是否超时}——正常返回时一定是 {true, false}
 * @throws 本协程内部逃逸出来的任何异常
 *
 * 这是「带错误传播的 join」：普通 join() 只关心结束，不看是否出错；
 * 若希望父协程能感知子协程的失败，就用这个。
 * 注意 record 要提前取：协程结束后 completion_ 会被重置，事后查可能拿不到。
 */
Coroutine::JoinResult Coroutine::joinChecked() {
    Ptr<CompletionRecord> record = lockCompletion();
    join();
    std::exception_ptr error = record ? record->exception : exception_;
    if (error) std::rethrow_exception(error);
    return {true, false};
}

/**
 * @brief 带超时地等待本协程结束，并传播异常
 * @param timeout 最长等待时长
 * @return {是否完成, 是否超时}；只有真正完成时才可能抛异常
 * @throws 本协程内部逃逸出来的异常（仅当对方已结束）
 *
 * 与无参版本的区别：超时未完成时不会去读/抛异常（对方还活着，异常无意义）。
 */
Coroutine::JoinResult Coroutine::joinChecked(const Time& timeout) {
    Ptr<CompletionRecord> record = lockCompletion();
    JoinResult result = joinWithPolicy(timeout);
    std::exception_ptr error = record ? record->exception : exception_;
    if (result.completed && error) std::rethrow_exception(error);
    return result;
}

// 取本协程逃逸出来的异常（没有则返回空指针）；纯查询，不抛出。
// 只在协程对象还活着时可靠；对象销毁后请改用 joinChecked 的路径。
std::exception_ptr Coroutine::exception() const {
    return exception_;
}

// 本协程是否以异常结束；等价于 exception() 是否非空
bool Coroutine::hasException() const {
    return static_cast<bool>(exception());
}

// 若有异常则重新抛出（典型用法：join 之后需要把子协程的失败上报给自己的调用方）
// 无异常时是空操作，因此可以无条件调用
void Coroutine::rethrowException() const {
    if (exception_) std::rethrow_exception(exception_);
}

// 获取当前正在运行的协程（通过线程局部 coroCurrent）
Ptr<Coroutine> current() {
    return coroCurrent->shared_from_this();
}

// 获取（必要时创建）当前线程的主协程。主协程是线程级单例，
// 也是调度器运行的载体，并在首次创建时注册信号处理。
Ptr<Coroutine> main() {
    // Thread-local storage: each thread has its own main coroutine
    thread_local Ptr<Coroutine> mainCoro;
    if (!mainCoro) {
        mainCoro.reset(new Coroutine);
        registerSignalHandlers();
        // Initialize coroCurrent pointer for current thread
        coroCurrent = mainCoro.get();
    }
    return mainCoro;
}

// 全局 yield：当前协程让出 CPU
void yield() {
    current()->yield();
}

// 若时间片用尽或有更高优先级协程就绪，则让出 CPU（协作式抢占点）
void yield_if_needed() {
    Ptr<Coroutine> coroutine = current();
    if (hub()->shouldYield(*coroutine)) coroutine->yield();
}

// 休眠：登记一个定时器，然后进入等待，直到定时器或事件唤醒
void sleep(Time const& time) {
    Ptr<Coroutine> coroutine = current();
    uint64_t generation = coroutine->beginWait();
    hub()->timeoutIs(time, coroutine, generation);  // 向调度器登记超时
    coroutine->wait(generation);                    // 阻塞等待
}

// 休眠到指定时间点：换算成相对时间后调用 sleep
void sleep_until(Time const& time) {
    Time now = Time::now();
    if (time <= now) {
        return;            // 已到/过时间，直接返回
    }
    sleep(time - now);
}

}
