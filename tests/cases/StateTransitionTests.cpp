/**
 * @file StateTransitionTests.cpp
 * @brief REQ-007 正确性与边界测试：违规诊断、状态恢复动作、类型化错误
 *
 * 覆盖 PRD 验收一/二/三/四及边界：
 *   1) 诊断通道：直接上报、默认 handler、并发计数、正常路径零上报；
 *   2) 调用方契约：自 join（join/joinWithPolicy）、未捕获异常被边界吸收、非主协程 run()；
 *   3) unblock 非法状态恢复：NEW/RUNNING/EXITED 均上报且 blocked_、就绪队列不变；
 *   4) 已退出协程出现在派发候选：上报 DeadCoroutine、跳过、健康协程继续、队列清空；
 *   5) 调度器主协程状态在跳过路径后保持 RUNNING（上下文不被恢复动作破坏）；
 *   6) 栈分配失败注入：抛 std::bad_alloc、上报 Resource、后续协程可正常运行；
 *   7) socket 地址解析失败抛类型化 SystemError；空主机/合法 IP 边界不变。
 */

#include <catch_amalgamated.hpp>

#include "coro/Common.hpp"
#include "coro/Coroutine.hpp"
#include "coro/Diagnostics.hpp"
#include "coro/Error.hpp"
#include "coro/Hub.hpp"
#include "coro/Socket.hpp"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace coro;

namespace {

// Catch2 的非致命 CHECK + 说明信息；迁移自旧的失败计数宏。
#define ECHECK(cond, msg) do { INFO(msg); CHECK(cond); } while (0)

// 记录违规：kinds 与 operations 一一对应；handler 可能在多线程调用，内部加锁
struct Recorder {
    std::mutex mutex;
    std::vector<ViolationKind> kinds;
    std::vector<std::string> operations;

    void install() {
        setViolationHandler([this](ViolationInfo const& info) {
            std::lock_guard<std::mutex> lock(mutex);
            kinds.push_back(info.kind);
            operations.emplace_back(info.operation ? info.operation : "");
        });
    }

    size_t count(ViolationKind kind) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t n = 0;
        for (auto k : kinds) { if (k == kind) ++n; }
        return n;
    }

    size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return kinds.size();
    }
};

void resetHandler() {
    setViolationHandler(ViolationHandler());
}

// 1) 诊断通道基础语义 + 并发边界
void testDiagnostics() {
    uint64_t before = violationCount();
    {
        Recorder rec;
        rec.install();
        reportViolation({ViolationKind::Contract, "unit-op", "expected-x", "actual-y", __FILE__, __LINE__});
        ECHECK(violationCount() == before + 1, "direct report increments count");
        ECHECK(rec.size() == 1, "handler invoked exactly once");
        ECHECK((rec.size() == 1 && rec.kinds[0] == ViolationKind::Contract), "handler receives kind");
        ECHECK((rec.size() == 1 && rec.operations[0] == "unit-op"), "handler receives operation");

        // 正常路径零上报：创建并运行健康协程
        bool ran = false;
        start([&] { ran = true; });
        run();
        ECHECK(ran, "healthy coroutine ran");
        ECHECK(rec.size() == 1, "normal path reports nothing");
    }

    // 恢复默认 handler 后仍计数（默认输出到 stderr）
    setViolationHandler(ViolationHandler());
    reportViolation({ViolationKind::InternalInvariant, "unit-default", "e", "a", __FILE__, __LINE__});
    ECHECK(violationCount() == before + 2, "default handler still counts");

    // 并发上报：计数与回调次数都必须精确
    uint64_t concurrentBefore = violationCount();
    constexpr int kThreads = 4;
    constexpr int kPerThread = 2500;
    std::atomic<int> handled{0};
    setViolationHandler([&](ViolationInfo const&) { handled.fetch_add(1, std::memory_order_relaxed); });
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([kPerThread] {
            for (int i = 0; i < kPerThread; ++i) {
                reportViolation({ViolationKind::Contract, "concurrent", "e", "a", __FILE__, __LINE__});
            }
        });
    }
    for (auto& thread : threads) { thread.join(); }
    ECHECK(violationCount() == concurrentBefore + kThreads * kPerThread, "concurrent violation count exact");
    ECHECK(handled.load() == kThreads * kPerThread, "concurrent handler invocations exact");
    resetHandler();
}

// 2) 调用方契约违规：可捕获、只结束当前协程、其余协程不受影响
void testCallerContract() {
    Recorder rec;
    rec.install();
    uint64_t before = violationCount();

    bool selfJoinThrew = false;
    bool selfJoinPolicyThrew = false;
    bool othersRan = false;
    bool nonMainRunThrew = false;

    start([&] {
        Ptr<Coroutine> self = current();
        try { self->join(); } catch (ContractViolation const&) { selfJoinThrew = true; }
        try { self->joinWithPolicy(Time::sec(1)); } catch (ContractViolation const&) { selfJoinPolicyThrew = true; }
    });
    start([&] { othersRan = true; });
    Ptr<Coroutine> escaping = start([&] {
        Ptr<Coroutine> self = current();
        self->join();   // 不捕获：验证协程边界吸收且不影响进程
    });
    start([&] {
        try { coro::run(); } catch (ContractViolation const&) { nonMainRunThrew = true; }
    });

    run();

    ECHECK(selfJoinThrew, "self join throws ContractViolation");
    ECHECK(selfJoinPolicyThrew, "self joinWithPolicy throws ContractViolation");
    ECHECK(othersRan, "other coroutines continue after violations");
    ECHECK(nonMainRunThrew, "non-main run() throws ContractViolation");
    ECHECK(escaping->status() == Coroutine::EXITED, "escaping coroutine still exits");
    ECHECK(escaping->hasException(), "escaping ContractViolation captured at boundary");

    bool escapedIsContract = false;
    try {
        escaping->rethrowException();
    } catch (ContractViolation const&) {
        escapedIsContract = true;
    } catch (...) {
    }
    ECHECK(escapedIsContract, "captured exception type is ContractViolation");

    bool escapedIsLogicError = false;
    try {
        escaping->rethrowException();
    } catch (std::logic_error const&) {
        escapedIsLogicError = true;
    } catch (...) {
    }
    ECHECK(escapedIsLogicError, "ContractViolation derives from std::logic_error");

    ECHECK(rec.count(ViolationKind::SelfJoin) == 3, "three self-join violations reported");
    ECHECK(rec.count(ViolationKind::SchedulerContext) == 1, "one scheduler-context violation reported");
    ECHECK(violationCount() == before + rec.size(), "violation counter matches reports");
    resetHandler();
}

// 2b) 过期代际等待：上报 WaitGeneration 并抛 ContractViolation，不进入等待
void testStaleWait() {
    Recorder rec;
    rec.install();
    uint64_t before = violationCount();

    bool threw = false;
    bool stillRunning = false;
    start([&] {
        Ptr<Coroutine> self = current();
        try {
            self->waitForTest(~uint64_t(0));
        } catch (ContractViolation const&) {
            threw = true;
        }
        stillRunning = (self->status() == Coroutine::RUNNING);
    });
    run();

    ECHECK(threw, "stale generation wait throws ContractViolation");
    ECHECK(stillRunning, "stale generation wait leaves coroutine RUNNING");
    ECHECK(rec.count(ViolationKind::WaitGeneration) == 1, "stale generation reported");
    ECHECK(violationCount() == before + rec.size(), "violation counter matches reports");
    resetHandler();
}

// 3) unblock 非法状态：只上报，blocked_ 与就绪队列不变
void testUnblockRecovery() {
    Recorder rec;
    rec.install();
    uint64_t before = violationCount();
    Ptr<Hub> h = hub();

    // 3a) NEW：构造但未入队
    Ptr<Coroutine> fresh(new Coroutine([] {}));
    ECHECK(fresh->status() == Coroutine::NEW, "fresh coroutine is NEW");
    int blockedBefore = h->blockedCountForTest();
    size_t readyBefore = h->readyCountForTest();
    fresh->unblockForTest();
    ECHECK(fresh->status() == Coroutine::NEW, "NEW status unchanged after illegal unblock");
    ECHECK(h->blockedCountForTest() == blockedBefore, "blocked counter unchanged after illegal unblock");
    ECHECK(h->readyCountForTest() == readyBefore, "ready queue unchanged after illegal unblock");
    ECHECK(rec.count(ViolationKind::StateTransition) == 1, "NEW illegal unblock reported");

    // 3b) RUNNING：当前协程自触发
    bool runningPreserved = false;
    start([&] {
        Ptr<Coroutine> self = current();
        self->unblockForTest();
        runningPreserved = (self->status() == Coroutine::RUNNING);
    });
    run();
    ECHECK(runningPreserved, "RUNNING status unchanged after illegal unblock");
    ECHECK(h->blockedCountForTest() == blockedBefore, "blocked counter unchanged (RUNNING)");
    ECHECK(rec.count(ViolationKind::StateTransition) == 2, "RUNNING illegal unblock reported");

    // 3c) EXITED：已退出协程仍被外部持有
    Ptr<Coroutine> dead = start([] {});
    run();
    ECHECK(dead->status() == Coroutine::EXITED, "target coroutine exited");
    size_t readyAfterRun = h->readyCountForTest();
    dead->unblockForTest();
    ECHECK(dead->status() == Coroutine::EXITED, "EXITED status unchanged after illegal unblock");
    ECHECK(h->blockedCountForTest() == blockedBefore, "blocked counter unchanged (EXITED)");
    ECHECK(h->readyCountForTest() == readyAfterRun, "ready queue unchanged (EXITED)");
    ECHECK(rec.count(ViolationKind::StateTransition) == 3, "EXITED illegal unblock reported");
    ECHECK(violationCount() == before + rec.size(), "violation counter matches reports");
    resetHandler();
}

// 4) 已退出协程出现在派发候选：跳过、上报、健康协程继续、队列清空
void testDeadCandidateDispatch() {
    Recorder rec;
    rec.install();
    uint64_t before = violationCount();
    Ptr<Hub> h = hub();

    Ptr<Coroutine> dead = start([] {});
    run();
    ECHECK(dead->status() == Coroutine::EXITED, "candidate coroutine exited");

    uint64_t dispatchCountBefore = dead->dispatchCountForTest();
    h->injectReadyForTest(dead);
    bool healthy1 = false;
    bool healthy2 = false;
    start([&] { healthy1 = true; });
    start([&] { healthy2 = true; });
    run();

    ECHECK((healthy1 && healthy2), "healthy coroutines continue after dead candidate");
    ECHECK(h->readyCountForTest() == 0, "ready queue drained");
    ECHECK(h->pendingCountForTest() == 0, "pending candidates drained");
    ECHECK(h->blockedCountForTest() == 0, "blocked counter not corrupted");
    ECHECK(dead->dispatchCountForTest() == dispatchCountBefore, "skipped candidate dispatch count unchanged");
    ECHECK(rec.count(ViolationKind::DeadCoroutine) == 1, "dead candidate reported once");
    ECHECK(violationCount() == before + rec.size(), "violation counter matches reports");

    // 5) 仅死候选时，quiesce 的跳过路径不能把主协程状态留在 RUNNABLE
    h->injectReadyForTest(dead);
    run();
    ECHECK(dead->status() == Coroutine::EXITED, "dead candidate still exited");
    ECHECK(main()->status() == Coroutine::RUNNING, "main coroutine status restored to RUNNING");
    ECHECK(rec.count(ViolationKind::DeadCoroutine) == 2, "second dead dispatch reported");
    resetHandler();
}

// 6) 栈分配失败注入：类型化异常、可恢复
void testStackAllocationFailure() {
    Recorder rec;
    rec.install();
    uint64_t before = violationCount();

    Ptr<Hub> h = hub();
    (void)h;
    setStackAllocationFailureForTest(true);
    bool badAlloc = false;
    try {
        start([] {});
    } catch (std::bad_alloc const&) {
        badAlloc = true;
    } catch (...) {
    }
    setStackAllocationFailureForTest(false);

    ECHECK(badAlloc, "stack allocation failure throws std::bad_alloc");
    ECHECK(rec.count(ViolationKind::Resource) == 1, "stack allocation failure reported as Resource");

    bool recovered = false;
    start([&] { recovered = true; });
    run();
    ECHECK(recovered, "scheduler recovers after allocation failure");
    ECHECK(violationCount() == before + rec.size(), "violation counter matches reports");
    resetHandler();
}

// 7) 地址解析错误类型化；空主机与合法 IP 边界不变
void testAddressResolution() {
    Recorder rec;
    rec.install();
    uint64_t before = violationCount();

    bool threw = false;
    try {
        SocketAddr("256.256.256.256", 1).inaddr();
    } catch (SystemError const&) {
        threw = true;
    } catch (...) {
    }
    ECHECK(threw, "unresolvable address throws SystemError");

    bool emptyOk = false;
    try {
        struct in_addr in = SocketAddr("", 0).inaddr();
        emptyOk = (in.s_addr == 0);
    } catch (...) {
    }
    ECHECK(emptyOk, "empty host still resolves to 0.0.0.0");

    bool literalOk = false;
    try {
        struct in_addr in = SocketAddr("127.0.0.1", 0).inaddr();
        literalOk = (in.s_addr != 0);
    } catch (...) {
    }
    ECHECK(literalOk, "numeric IPv4 literal still resolves");

    ECHECK(violationCount() == before, "address parsing does not emit violations");
    resetHandler();
}

}

TEST_CASE("诊断通道语义与并发计数", "[state][unit]") { testDiagnostics(); }
TEST_CASE("调用方契约违规", "[state][unit]") { testCallerContract(); }
TEST_CASE("过期代际等待", "[state][unit]") { testStaleWait(); }
TEST_CASE("非法 unblock 恢复", "[state][unit]") { testUnblockRecovery(); }
TEST_CASE("已退出协程候选派发", "[state][unit]") { testDeadCandidateDispatch(); }
TEST_CASE("栈分配失败恢复", "[state][unit]") { testStackAllocationFailure(); }
TEST_CASE("地址解析错误", "[state][unit]") { testAddressResolution(); }
