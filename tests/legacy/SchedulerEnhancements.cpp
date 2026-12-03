#include <cassert>
#include <atomic>
#include <coro/coro.hpp>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace coro;

static void requireCondition(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        std::cerr << "Requirement failed: " << expression << " at " << file << ":" << line << std::endl;
        std::exit(3);
    }
}

#undef assert
#define assert(expression) requireCondition((expression), #expression, __FILE__, __LINE__)

// 方案 B 语义：排在当前协程之后（pass_ 更大）的低优先级候选不触发强制让出，
// 高优先级自旋协程跑满自身迭代上限后才让出给 peer（时间片未到、队首不排前）。
static void verifyQueuedBehindPeerDoesNotForceYield() {
    bool peerRan = false;
    int yields = 0;
    startWithPriority([&] {
        while (!peerRan && yields < 100) {
            ++yields;
            yield_if_needed();
        }
    }, 90);
    startWithPriority([&] { peerRan = true; }, 10);
    run();
    assert(peerRan);
    assert(yields == 100);
    std::cout << "Queued-behind peer passed: lower-priority peer behind no longer forces a yield" << std::endl;
}

static void verifyPendingCandidateYield() {
    bool peerRan = false;
    bool firstObservedPeer = false;
    int firstIterations = 0;
    start([&] {
        while (!peerRan && firstIterations++ < 10) {
            yield_if_needed();
        }
        firstObservedPeer = peerRan;
    });
    start([&] { peerRan = true; });
    run();
    // 方案 B 语义：同优先级、排在当前协程之后（pass_/priority 相同、sequence 更大）的
    // 候选不再触发强制让出——first 跑满自身片后 peer 照常派发，无饥饿。
    assert(!firstObservedPeer);
    assert(peerRan);
    assert(firstIterations == 11);  // 后置自增：条件检查 10<10 失败时计数已推到 11
    std::cout << "Pending candidate yield passed: same-priority queued-behind peer no longer forces a yield" << std::endl;
}

static void verifyWeightsAndStrides() {
    Ptr<Coroutine> high = hub()->startWithPriority([] {}, 90);
    Ptr<Coroutine> normal = hub()->startWithPriority([] {}, 50);
    Ptr<Coroutine> low = hub()->startWithPriority([] {}, 10);
    assert(high->weightForTest() == 4 && high->strideForTest() == 1);
    assert(normal->weightForTest() == 2 && normal->strideForTest() == 2);
    assert(low->weightForTest() == 1 && low->strideForTest() == 4);
    assert(high->priorityForTest() == 90 && normal->priorityForTest() == 50 && low->priorityForTest() == 10);
    run();
    std::cout << "Weights/strides passed: 90->4/1, 50->2/2, 10->1/4" << std::endl;
}

static void verifyFrozenRoundNoRepeat() {
    std::vector<Ptr<Coroutine>> tasks;
    for (int i = 0; i < 8; ++i) {
        tasks.push_back(hub()->startWithPriority([] {}, 50));
    }
    const uint64_t roundBefore = hub()->roundCountForTest();
    hub()->quiesce();
    assert(hub()->roundCountForTest() == roundBefore + 1);
    assert(hub()->readyCountForTest() == 1);
    assert(hub()->pendingCountForTest() == 0);
    int dispatched = 0;
    int skipped = 0;
    for (Ptr<Coroutine> const& task : tasks) {
        if (task->dispatchCountForTest() == 0) ++skipped;
        else ++dispatched;
    }
    assert(dispatched == 7 && skipped == 1);
    run();
    std::cout << "Frozen-round passed: 8 ready -> 7 dispatched, 1 deferred to next round" << std::endl;
}

static void verifyPassOrderingAndStrides() {
    std::vector<Coroutine::Priority> order;
    bool keepRunning = true;
    hub()->startWithPriority([&] {
        while (keepRunning) { order.push_back(90); yield(); }
    }, 90);
    hub()->startWithPriority([&] {
        while (keepRunning) { order.push_back(50); yield(); }
    }, 50);
    hub()->startWithPriority([&] {
        while (keepRunning) { order.push_back(10); yield(); }
    }, 10);

    hub()->quiesce();
    assert(order.size() == 3);
    assert(order[0] == 90 && order[1] == 50 && order[2] == 10);
    hub()->quiesce();
    assert(order.size() == 6);
    assert(order[3] == 90 && order[4] == 50 && order[5] == 10);

    // 两轮后 pass：high 2*1=2，normal 2*2=4，low 2*4=8。
    keepRunning = false;
    run();
    std::cout << "Pass ordering passed: low pass advances slower (stride 4) than high (stride 1)" << std::endl;
}

static void verifyWeightedServiceShares() {
    // 每轮最多冻结 7 个候选，因此必须让就绪数明显大于 7 才能观察权重份额。
    const int target = 21000;
    const int members = 10;
    std::atomic<int> total{0};
    int work[3] = {0, 0, 0};
    const Coroutine::Priority priorities[] = {90, 50, 10};
    for (int group = 0; group < 3; ++group) {
        for (int member = 0; member < members; ++member) {
            hub()->startWithPriority([&, group] {
                while (total.load(std::memory_order_relaxed) < target) {
                    ++work[group];
                    ++total;
                    yield();
                }
            }, priorities[group], 64 * 1024);
        }
    }
    run();
    assert(total.load() == target);
    const double shares[3] = {
        double(work[0]) / target, double(work[1]) / target, double(work[2]) / target};
    std::cout << "Weighted shares: high=" << shares[0]
              << " normal=" << shares[1]
              << " low=" << shares[2] << std::endl;
    assert(shares[0] > 0.50 && shares[0] < 0.64);
    assert(shares[1] > 0.22 && shares[1] < 0.34);
    assert(shares[2] > 0.09 && shares[2] < 0.20);
    const double ratioHighLow = shares[0] / shares[2];
    assert(ratioHighLow > 3.4 && ratioHighLow < 4.6);
}

static void verifyWakeDoesNotAccumulatePass() {
    Ptr<Event> gate(new Event);
    bool waiterStarted = false;
    bool waiterResumed = false;
    Ptr<Coroutine> waiter;
    uint64_t passWhileWaiting = 0;
    uint64_t passAfterWake = 0;

    waiter = startWithPriority([&] {
        waiterStarted = true;
        gate->wait();
        waiterResumed = true;
    }, 50);
    startWithPriority([&] {
        while (!waiterStarted) yield();
        for (int i = 0; i < 10; ++i) yield();
        passWhileWaiting = waiter->passForTest();
        for (int i = 0; i < 5; ++i) yield();
        assert(waiter->passForTest() == passWhileWaiting); // 等待期间不得累计虚拟时间
        gate->notifyOne();
    }, 90);
    run();
    passAfterWake = waiter->passForTest();
    assert(waiterResumed);
    assert(passAfterWake >= passWhileWaiting);
    std::cout << "Wake pass passed: waiting keeps pass=" << passWhileWaiting
              << ", wake pass=" << passAfterWake << std::endl;
}

// 定时器只持弱引用：提前被事件唤醒并退出的协程，不应被未到期的超时条目拖住。
static void verifyExpiredTimerDoesNotRetainCoroutine() {
    Ptr<Event> event(new Event);
    WeakPtr<Coroutine> weak;
    {
        Ptr<Coroutine> coro = start([event] {
            event->timedWaitFor(Time::sec(60));  // 事件先到，60s 定时器成为遗留条目
        });
        weak = coro;
    }  // 释放外部强引用
    start([event] {
        sleep(Time::millisec(1));
        event->notifyOne();
    });
    run();
    assert(weak.expired());
    std::cout << "Timer weak reference passed: finished coroutine released before its 60s timer" << std::endl;
}

int main() {
    verifyPendingCandidateYield();
    verifyExpiredTimerDoesNotRetainCoroutine();
    Ptr<Event> event(new Event);
    bool firstTimedOut = false;
    bool secondWokeByEvent = false;
    int priorityOrder = 0;

    start([&] {
        firstTimedOut = !event->timedWaitFor(Time::millisec(1));
        event->wait();
        secondWokeByEvent = true;
    });
    start([&] {
        sleep(Time::millisec(5));
        event->notifyOne();
    });

    startWithPriority([&] { assert(priorityOrder == 0); priorityOrder = 1; }, 90);
    startWithPriority([&] { assert(priorityOrder == 1); priorityOrder = 2; }, 10);

    run();
    SchedulerStats stats = hub()->stats();
    assert(firstTimedOut);
    assert(secondWokeByEvent);
    assert(priorityOrder == 2);
    assert(stats.coroutineCreated >= 4);
    assert(stats.runnable == 0 && stats.waiting == 0);

    bool selectorTimedOut = false;
    Ptr<Event> never(new Event);
    start([&] {
        SelectorResult result = Selector::any()
            .on(never, [] {})
            .timeout(Time::millisec(1))
            .wait();
        selectorTimedOut = !result.completed && result.timedOut;
    });
    run();
    assert(selectorTimedOut);

    std::atomic<int> yielded{0};
    startWithPriority([&] { ++yielded; yield_if_needed(); ++yielded; }, 90);
    startWithPriority([&] { ++yielded; yield_if_needed(); ++yielded; }, 10);
    run();
    assert(yielded == 4);

    verifyWeightsAndStrides();
    verifyFrozenRoundNoRepeat();
    verifyPassOrderingAndStrides();
    verifyWeightedServiceShares();
    verifyWakeDoesNotAccumulatePass();
    verifyQueuedBehindPeerDoesNotForceYield();

    std::cout << "Scheduler enhancements passed" << std::endl;
    return 0;
}
