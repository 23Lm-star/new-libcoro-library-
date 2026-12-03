/**
 * @file ReferenceModel.cpp
 * @brief 独立参考模型测试：用普通数据结构复现 stride/WFQ 调度语义，并逐派发与真实调度器比对。
 *
 * 独立性约束：
 *   - 模型使用 std::set 自行实现就绪集合、pass/stride 计算、冻结与 FIFO 序号，
 *     不调用 Hub 的堆、选择函数或任何调度实现。
 *   - 运行时只作为被测系统（SUT），通过 CORO_TESTING 观测接口获取派发与入队事件。
 *
 * 每次派发后比较：
 *   selected / roundCandidates / remainingCandidates / 就绪集合逻辑顺序 / pending /
 *   blocked 与 waiting 计数 / 每个任务的 status、静态优先级、权重、stride、pass、派发次数。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <coro/coro.hpp>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using coro::Coroutine;
using coro::CoroutineToken;
using coro::CoroutineTokenHash;
using coro::DispatchObservation;
using coro::Event;
using coro::Ptr;
using coro::ScheduleCause;
using coro::ScheduleEvent;
using coro::Socket;
using coro::SocketAddr;
using coro::Time;

struct Task {
    enum class St { Runnable, Running, Blocked, Waiting, Exited };

    CoroutineToken token{0, 0};
    int priority = 50;
    uint8_t weight = 2;
    uint8_t stride = 2;
    uint64_t pass = 0;
    uint64_t dispatchCount = 0;
    uint64_t seq = 0;
    St status = St::Runnable;
    bool inReady = false;
    bool inPending = false;
    Ptr<Coroutine> real;
};

static uint8_t weightFor(int priority) {
    return priority >= 80 ? uint8_t(4) : (priority >= 30 ? uint8_t(2) : uint8_t(1));
}

static uint8_t strideFor(int priority) {
    return uint8_t(4 / weightFor(priority));
}

struct ReadyOrder {
    bool operator()(Task const* lhs, Task const* rhs) const {
        if (lhs->pass != rhs->pass) return lhs->pass < rhs->pass;
        if (lhs->priority != rhs->priority) return lhs->priority > rhs->priority;
        return lhs->seq < rhs->seq;
    }
};

struct Model {
    std::string scenario;
    int seed = -1;

    std::vector<std::unique_ptr<Task>> tasks;
    std::unordered_map<CoroutineToken, Task*, CoroutineTokenHash> byToken;
    std::vector<Ptr<Coroutine>> alive;

    std::set<Task*, ReadyOrder> ready;
    std::vector<Task*> pending;
    std::vector<CoroutineToken> frozenCandidates;
    std::vector<CoroutineToken> firstRoundCandidates;
    uint64_t nextQueueSequence = 0;
    uint64_t lastVirtualNow = 0;
    uint64_t curRound = 0;
    uint64_t expectedDispatch = 0;
    uint64_t maxDispatchSeen = 0;
    int maxWaitingSeen = 0;
    int maxBlockedSeen = 0;
    uint64_t maxReadySeen = 0;
    uint64_t maxPassSeen = 0;

    // 轮次中途创建的协程观测
    bool trackMidRoundSpawn = false;
    bool midRoundSpawnSeen = false;
    CoroutineToken midRoundToken{0, 0};
    bool midRoundInFrozenOfSpawnRound = false;
    bool midRoundFirstDispatchSeen = false;

    // 等待/阻塞期间的 pass 观测
    bool waitWatchEnabled = false;
    CoroutineToken waitWatch{0, 0};
    bool waitWasWaiting = false;
    bool waitWoke = false;
    uint64_t waitPassWhileWaiting = 0;
    uint64_t waitPassAtFirstDispatchAfterWake = 0;
    bool waitDispatchAfterWakeSeen = false;

    bool blockWatchEnabled = false;
    CoroutineToken blockWatch{0, 0};
    bool blockWasBlocked = false;
    bool blockWoke = false;

    std::deque<int> startPriorities;
    std::deque<ScheduleEvent> deferredEvents;
    std::unordered_set<CoroutineToken, CoroutineTokenHash> yieldEvents;
    std::unordered_map<CoroutineToken, Ptr<Coroutine>, CoroutineTokenHash> pendingBinds;
    std::deque<std::string> eventRing;

    bool failed = false;
    uint64_t failDispatch = 0;
    uint64_t currentDispatch = 0;
    std::string failField;
    std::string failExpected;
    std::string failActual;
    std::string failEvents;

    explicit Model(std::string name, int seedValue = -1)
        : scenario(std::move(name)), seed(seedValue) {}

    static std::string tokenText(CoroutineToken token) {
        return "#" + std::to_string(token.sequence);
    }

    static std::string vectorText(std::vector<CoroutineToken> const& tokens) {
        std::ostringstream out;
        out << "[";
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (i) out << ",";
            out << tokenText(tokens[i]);
        }
        out << "]";
        return out.str();
    }

    std::string eventText() const {
        std::ostringstream out;
        bool first = true;
        for (auto const& item : eventRing) {
            if (!first) out << " | ";
            first = false;
            out << item;
        }
        return out.str();
    }

    void remember(std::string text) {
        eventRing.push_back(std::move(text));
        while (eventRing.size() > 12) eventRing.pop_front();
    }

    void fail(std::string const& field, std::string expected, std::string actual) {
        if (failed) return;
        failed = true;
        failDispatch = currentDispatch;
        failField = field;
        failExpected = std::move(expected);
        failActual = std::move(actual);
        failEvents = eventText();
    }

    Ptr<Coroutine> spawn(int priority, std::function<void()> body) {
        startPriorities.push_back(priority);
        Ptr<Coroutine> coroutine = coro::hub()->startWithPriority(
            std::move(body), static_cast<Coroutine::Priority>(priority));
        auto it = byToken.find(coroutine->tokenForTest());
        if (it == byToken.end()) {
            pendingBinds[coroutine->tokenForTest()] = coroutine;
        } else {
            it->second->real = coroutine;
        }
        alive.push_back(coroutine);
        return coroutine;
    }

    // 虚拟时间 = 就绪集合与冻结候选中的最小 pass；两者都空时保持最后值。
    uint64_t currentVirtualNow() {
        uint64_t best = lastVirtualNow;
        bool have = false;
        if (!ready.empty()) {
            best = (*ready.begin())->pass;
            have = true;
        }
        for (Task* task : pending) {
            if (!have || task->pass < best) {
                best = task->pass;
                have = true;
            }
        }
        return best;
    }

    // ---- 观测回调：入队事件 ----
    void onSchedule(ScheduleEvent const& event) {
        {
            std::ostringstream text;
            text << "ev(seq=" << event.sequence << ",tok=" << tokenText(event.token) << ",cause=";
            switch (event.cause) {
            case ScheduleCause::Start: text << "Start"; break;
            case ScheduleCause::Yield: text << "Yield"; break;
            case ScheduleCause::Unblock: text << "Unblock"; break;
            case ScheduleCause::Wake: text << "Wake"; break;
            default: text << "Other"; break;
            }
            text << ")";
            remember(text.str());
        }
        if (failed) return;

        if (event.cause == ScheduleCause::Yield) {
            yieldEvents.insert(event.token);
            return;
        }

        if (coro::current().get() == coro::main().get()) {
            applyQueuedEvent(event);
        } else {
            deferredEvents.push_back(event);
            if (trackMidRoundSpawn && event.cause == ScheduleCause::Start && !midRoundSpawnSeen) {
                midRoundSpawnSeen = true;
                midRoundToken = event.token;
                midRoundInFrozenOfSpawnRound =
                    std::find(frozenCandidates.begin(), frozenCandidates.end(), event.token)
                    != frozenCandidates.end();
            }
        }
    }

    void applyQueuedEvent(ScheduleEvent const& event) {
        Task* task = nullptr;
        if (event.cause == ScheduleCause::Start) {
            int priority = startPriorities.empty() ? 50 : startPriorities.front();
            if (!startPriorities.empty()) startPriorities.pop_front();
            std::unique_ptr<Task> created(new Task());
            created->token = event.token;
            created->priority = priority;
            created->weight = weightFor(priority);
            created->stride = strideFor(priority);
            created->status = Task::St::Runnable;
            created->pass = currentVirtualNow();
            task = created.get();
            tasks.push_back(std::move(created));
            byToken[event.token] = task;
            auto bind = pendingBinds.find(event.token);
            if (bind != pendingBinds.end()) {
                task->real = bind->second;
                pendingBinds.erase(bind);
            }
        } else {
            auto it = byToken.find(event.token);
            if (it == byToken.end()) {
                fail("schedule.unknownTask", "token exists", tokenText(event.token));
                return;
            }
            task = it->second;
            if (task->inReady || task->inPending) {
                fail("schedule.duplicateEnqueue", "task not queued", tokenText(event.token));
                return;
            }
            task->status = Task::St::Runnable;
            if (event.cause == ScheduleCause::Wake || event.cause == ScheduleCause::Unblock) {
                const uint64_t now = currentVirtualNow();
                if (task->pass < now) task->pass = now;
            }
        }

        task->seq = ++nextQueueSequence;
        task->inReady = true;
        ready.insert(task);
        lastVirtualNow = currentVirtualNow();
        maxReadySeen = (std::max)(maxReadySeen, uint64_t(ready.size()));
    }

    // ---- 冻结本轮候选：按 (pass,-priority,seq) 取最小 7 个 ----
    void freeze() {
        pending.clear();
        frozenCandidates.clear();
        size_t budget = (std::min)(ready.size(), size_t(7));
        pending.reserve(budget);
        for (size_t turn = 0; turn < budget; ++turn) {
            auto it = ready.begin();
            Task* task = *it;
            ready.erase(it);
            task->inReady = false;
            task->inPending = true;
            if (turn == 0) lastVirtualNow = task->pass; // 堆空时保留本轮最小虚拟时间
            task->pass += task->stride;
            pending.push_back(task);
            frozenCandidates.push_back(task->token);
        }
        if (curRound == 1) firstRoundCandidates = frozenCandidates;
    }

    std::vector<CoroutineToken> pendingTokens(size_t from = 0) const {
        std::vector<CoroutineToken> out;
        for (size_t i = from; i < pending.size(); ++i) out.push_back(pending[i]->token);
        return out;
    }

    std::vector<CoroutineToken> readyTokens() const {
        std::vector<CoroutineToken> out;
        for (Task* task : ready) out.push_back(task->token);
        return out;
    }

    void compareVectors(std::string const& field,
                        std::vector<CoroutineToken> const& expected,
                        std::vector<CoroutineToken> const& actual) {
        if (expected != actual) {
            fail(field, vectorText(expected), vectorText(actual));
        }
    }

    // ---- 观测回调：派发 ----
    void onDispatch(DispatchObservation const& observation) {
        ++maxDispatchSeen;
        if (failed) return;

        currentDispatch = observation.dispatchIndex;
        if (currentDispatch != expectedDispatch + 1) {
            fail("dispatchIndex", std::to_string(expectedDispatch + 1),
                 std::to_string(currentDispatch));
            return;
        }
        expectedDispatch = currentDispatch;

        if (observation.roundIndex != curRound) {
            curRound = observation.roundIndex;
            freeze();
        }
        if (pending.empty()) {
            fail("round.pending", "non-empty pending", "empty");
            return;
        }

        Task* selected = pending.front();

        if (!(selected->token == observation.selected)) {
            fail("selected", tokenText(selected->token), tokenText(observation.selected));
            return;
        }
        compareVectors("roundCandidates", frozenCandidates, observation.roundCandidates);
        if (failed) return;
        compareVectors("remainingCandidates", pendingTokens(1), observation.remainingCandidates);
        if (failed) return;

        // 运行时在执行前已把当前候选移出 pending；事件中的 virtualNow 依赖这一点。
        pending.erase(pending.begin());
        selected->inPending = false;

        // 本次 swap 期间发生的入队事件（发生在当前派发语义之后）
        while (!deferredEvents.empty()) {
            ScheduleEvent deferred = deferredEvents.front();
            deferredEvents.pop_front();
            applyQueuedEvent(deferred);
            if (failed) return;
        }

        // 派发：次数 +1；pass 已在冻结时增加 stride。
        ++selected->dispatchCount;
        selected->status = Task::St::Running;

        Coroutine::Status realStatus = selected->real ? selected->real->status() : Coroutine::NEW;
        switch (realStatus) {
        case Coroutine::RUNNABLE: {
            auto it = yieldEvents.find(selected->token);
            if (it == yieldEvents.end()) {
                fail("post.yieldEvent", "yield event present", "missing");
                return;
            }
            yieldEvents.erase(it);
            selected->status = Task::St::Runnable;
            selected->seq = ++nextQueueSequence;
            selected->inReady = true;
            ready.insert(selected);
            lastVirtualNow = currentVirtualNow();
            break;
        }
        case Coroutine::BLOCKED:
            selected->status = Task::St::Blocked;
            break;
        case Coroutine::WAITING:
            selected->status = Task::St::Waiting;
            break;
        case Coroutine::EXITED:
        case Coroutine::DELETED:
            selected->status = Task::St::Exited;
            break;
        default:
            fail("post.status", "RUNNABLE/BLOCKED/WAITING/EXITED",
                 std::to_string(static_cast<int>(realStatus)));
            return;
        }

        // 与运行时状态逐项比对
        Ptr<coro::Hub> hub = coro::hub();
        compareVectors("queue.ready", readyTokens(), hub->readyQueueTokensForTest());
        if (failed) return;
        compareVectors("queue.pending", pendingTokens(), hub->pendingTokensForTest());
        if (failed) return;
        if (hub->virtualNowForTest() != currentVirtualNow()) {
            fail("virtualNow", std::to_string(currentVirtualNow()),
                 std::to_string(hub->virtualNowForTest()));
            return;
        }

        int modelBlocked = 0;
        int modelWaiting = 0;
        for (auto const& owned : tasks) {
            if (owned->status == Task::St::Blocked) ++modelBlocked;
            if (owned->status == Task::St::Waiting) ++modelWaiting;
        }
        if (modelBlocked != hub->blockedCountForTest()) {
            fail("blockedCount", std::to_string(modelBlocked),
                 std::to_string(hub->blockedCountForTest()));
            return;
        }
        if (modelWaiting != hub->waitingCountForTest()) {
            fail("waitingCount", std::to_string(modelWaiting),
                 std::to_string(hub->waitingCountForTest()));
            return;
        }
        maxWaitingSeen = (std::max)(maxWaitingSeen, modelWaiting);
        maxBlockedSeen = (std::max)(maxBlockedSeen, modelBlocked);

        for (auto const& owned : tasks) {
            Task* task = owned.get();
            if (!task->real) continue;
            if (!statusMatches(task->status, task->real->status())) {
                fail("task.status " + tokenText(task->token),
                     statusText(task->status), statusText(task->real->status()));
                return;
            }
            if (static_cast<int>(task->real->priorityForTest()) != task->priority) {
                fail("task.staticPriority " + tokenText(task->token),
                     std::to_string(task->priority),
                     std::to_string(task->real->priorityForTest()));
                return;
            }
            if (task->real->weightForTest() != task->weight) {
                fail("task.weight " + tokenText(task->token),
                     std::to_string(task->weight),
                     std::to_string(task->real->weightForTest()));
                return;
            }
            if (task->real->strideForTest() != task->stride) {
                fail("task.stride " + tokenText(task->token),
                     std::to_string(task->stride),
                     std::to_string(task->real->strideForTest()));
                return;
            }
            if (task->real->passForTest() != task->pass) {
                fail("task.pass " + tokenText(task->token),
                     std::to_string(task->pass),
                     std::to_string(task->real->passForTest()));
                return;
            }
            if (task->real->dispatchCountForTest() != task->dispatchCount) {
                fail("task.dispatchCount " + tokenText(task->token),
                     std::to_string(task->dispatchCount),
                     std::to_string(task->real->dispatchCountForTest()));
                return;
            }
            maxPassSeen = (std::max)(maxPassSeen, task->pass);

            if (waitWatchEnabled && task->token == waitWatch) {
                if (task->status == Task::St::Waiting) {
                    waitWasWaiting = true;
                    waitPassWhileWaiting = task->pass;
                } else if (waitWasWaiting && task->status == Task::St::Runnable) {
                    if (!waitWoke) {
                        waitWoke = true;
                        // 唤醒后 pass 不得小于当前虚拟时间。
                        if (task->pass < currentVirtualNow()) {
                            fail("effect.wakePass", ">= " + std::to_string(currentVirtualNow()),
                                 std::to_string(task->pass));
                            return;
                        }
                    }
                }
                if (waitDispatchAfterWakeSeen && waitPassAtFirstDispatchAfterWake == 0
                    && task->dispatchCount > 0) {
                    waitPassAtFirstDispatchAfterWake = task->pass;
                }
            }
            if (blockWatchEnabled && task->token == blockWatch) {
                if (task->status == Task::St::Blocked) {
                    blockWasBlocked = true;
                } else if (blockWasBlocked && task->status == Task::St::Runnable) {
                    blockWoke = true;
                }
            }
            if (midRoundSpawnSeen && task->token == midRoundToken && task->dispatchCount > 0) {
                midRoundFirstDispatchSeen = true;
            }
        }
    }

    static bool statusMatches(Task::St model, Coroutine::Status real) {
        switch (model) {
        case Task::St::Runnable: return real == Coroutine::NEW || real == Coroutine::RUNNABLE;
        case Task::St::Running: return real == Coroutine::RUNNING;
        case Task::St::Blocked: return real == Coroutine::BLOCKED;
        case Task::St::Waiting: return real == Coroutine::WAITING;
        case Task::St::Exited: return real == Coroutine::EXITED || real == Coroutine::DELETED;
        }
        return false;
    }

    static std::string statusText(Task::St status) {
        switch (status) {
        case Task::St::Runnable: return "Runnable";
        case Task::St::Running: return "Running";
        case Task::St::Blocked: return "Blocked";
        case Task::St::Waiting: return "Waiting";
        case Task::St::Exited: return "Exited";
        }
        return "?";
    }

    static std::string statusText(Coroutine::Status status) {
        switch (status) {
        case Coroutine::NEW: return "NEW";
        case Coroutine::RUNNABLE: return "RUNNABLE";
        case Coroutine::RUNNING: return "RUNNING";
        case Coroutine::BLOCKED: return "BLOCKED";
        case Coroutine::WAITING: return "WAITING";
        case Coroutine::DELETED: return "DELETED";
        case Coroutine::EXITED: return "EXITED";
        }
        return "?";
    }

    void finish() {
        if (failed) return;
        Ptr<coro::Hub> hub = coro::hub();
        compareVectors("final.ready", {}, hub->readyQueueTokensForTest());
        compareVectors("final.pending", {}, hub->pendingTokensForTest());
        if (failed) return;
        if (hub->blockedCountForTest() != 0) {
            fail("final.blockedCount", "0", std::to_string(hub->blockedCountForTest()));
            return;
        }
        if (hub->waitingCountForTest() != 0) {
            fail("final.waitingCount", "0", std::to_string(hub->waitingCountForTest()));
            return;
        }
        for (auto const& owned : tasks) {
            Task* task = owned.get();
            if (!task->real) continue;
            Coroutine::Status real = task->real->status();
            if (real != Coroutine::EXITED && real != Coroutine::DELETED) {
                fail("final.taskStatus " + tokenText(task->token), "EXITED", statusText(real));
                return;
            }
        }
    }

    void require(bool condition, std::string const& field,
                 std::string expected, std::string actual) {
        if (!condition) fail(field, std::move(expected), std::move(actual));
    }

    void report() const {
        std::cout << "MISMATCH scenario=\"" << scenario << "\"";
        if (seed >= 0) std::cout << " seed=" << seed;
        std::cout << " dispatch=" << failDispatch << " field=" << failField << "\n"
                  << "  expected: " << failExpected << "\n"
                  << "  actual:   " << failActual << "\n"
                  << "  event fragment: " << failEvents << "\n";
    }
};

thread_local Model* g_model = nullptr;

void installObservers() {
    coro::setDispatchObserverForTest([](DispatchObservation const& observation) {
        if (g_model) g_model->onDispatch(observation);
    });
    coro::setScheduleObserverForTest([](ScheduleEvent const& event) {
        if (g_model) g_model->onSchedule(event);
    });
}

bool runScenario(std::string const& name, int seed, std::function<void(Model&)> setup,
                 std::function<void(Model&)> check = nullptr,
                 uint64_t* dispatchesOut = nullptr) {
    coro::cleanupHub();
    Model model(name, seed);
    g_model = &model;
    setup(model);
    coro::run();
    model.finish();
    if (!model.failed && check) check(model);
    g_model = nullptr;
    if (dispatchesOut) *dispatchesOut = model.maxDispatchSeen;
    bool ok = !model.failed;
    if (model.failed) model.report();
    coro::cleanupHub();
    return ok;
}

// ---------------------------------------------------------------------------
// 固定场景
// ---------------------------------------------------------------------------

std::function<void()> yielding(int times) {
    return [times] {
        for (int i = 0; i < times; ++i) coro::yield();
    };
}

void fixedScenarios(int& passed, int& failed) {
    auto run = [&](std::string const& name, std::function<void(Model&)> setup,
                   std::function<void(Model&)> check = nullptr) {
        if (runScenario(name, -1, std::move(setup), std::move(check))) ++passed; else ++failed;
    };

    // 1) 单协程：priority 50 -> weight 2 / stride 2，11 次派发后 pass=22
    run("1-single-yield-stride", [](Model& model) {
        model.spawn(50, yielding(10));
    }, [](Model& model) {
        model.require(model.tasks.size() == 1, "check.tasks", "1",
                      std::to_string(model.tasks.size()));
        model.require(model.tasks[0]->weight == 2, "check.weight", "2",
                      std::to_string(model.tasks[0]->weight));
        model.require(model.tasks[0]->stride == 2, "check.stride", "2",
                      std::to_string(model.tasks[0]->stride));
        model.require(model.tasks[0]->dispatchCount == 11, "check.dispatches", "11",
                      std::to_string(model.tasks[0]->dispatchCount));
        model.require(model.tasks[0]->pass == 22, "check.pass", "22",
                      std::to_string(model.tasks[0]->pass));
    });

    // 2) 7 个就绪：一轮全部冻结；8 个就绪：一轮只冻结 7 个
    run("2a-ready-7-all-selected", [](Model& model) {
        for (int i = 0; i < 7; ++i) model.spawn(50, yielding(1));
    }, [](Model& model) {
        model.require(model.maxDispatchSeen == 14, "check.ready7Dispatches", "14",
                      std::to_string(model.maxDispatchSeen));
        model.require(model.firstRoundCandidates.size() == 7, "check.ready7Frozen", "7",
                      std::to_string(model.firstRoundCandidates.size()));
    });
    run("2b-ready-8-one-skipped", [](Model& model) {
        for (int i = 0; i < 8; ++i) model.spawn(50, yielding(1));
    }, [](Model& model) {
        model.require(model.firstRoundCandidates.size() == 7, "check.ready8Frozen", "7",
                      std::to_string(model.firstRoundCandidates.size()));
        model.require(model.maxDispatchSeen == 16, "check.ready8Dispatches", "16",
                      std::to_string(model.maxDispatchSeen));
    });

    // 3) 权重映射与同 pass 时静态优先级排序
    run("3-weights-and-tiebreak", [](Model& model) {
        model.spawn(90, yielding(3));
        model.spawn(50, yielding(3));
        model.spawn(10, yielding(3));
    }, [](Model& model) {
        model.require(model.tasks.size() == 3, "check.weightTasks", "3",
                      std::to_string(model.tasks.size()));
        model.require(model.tasks[0]->weight == 4 && model.tasks[0]->stride == 1,
                      "check.highWeight", "4/1",
                      std::to_string(model.tasks[0]->weight) + "/" + std::to_string(model.tasks[0]->stride));
        model.require(model.tasks[1]->weight == 2 && model.tasks[1]->stride == 2,
                      "check.normalWeight", "2/2",
                      std::to_string(model.tasks[1]->weight) + "/" + std::to_string(model.tasks[1]->stride));
        model.require(model.tasks[2]->weight == 1 && model.tasks[2]->stride == 4,
                      "check.lowWeight", "1/4",
                      std::to_string(model.tasks[2]->weight) + "/" + std::to_string(model.tasks[2]->stride));
        model.require(model.firstRoundCandidates.size() == 3
                      && model.firstRoundCandidates[0] == model.tasks[0]->token
                      && model.firstRoundCandidates[1] == model.tasks[1]->token
                      && model.firstRoundCandidates[2] == model.tasks[2]->token,
                      "check.tiebreak", "high,normal,low",
                      Model::vectorText(model.firstRoundCandidates));
    });

    // 4) Event 唤醒：等待期间 pass 不增加；唤醒时 pass = max(pass, virtualNow)
    run("4-event-wake-pass", [](Model& model) {
        Ptr<Event> event = std::make_shared<Event>();
        model.waitWatchEnabled = true;
        model.waitWatch = model.spawn(50, [event] {
            event->wait();
            for (int i = 0; i < 6; ++i) coro::yield();
        })->tokenForTest();
        model.spawn(60, [event] {
            for (int i = 0; i < 12; ++i) coro::yield();
            event->notifyOne();
            coro::yield();
        });
        for (int i = 0; i < 5; ++i) model.spawn(50, yielding(8));
    }, [](Model& model) {
        model.require(model.maxWaitingSeen > 0, "check.waitObserved", ">0",
                      std::to_string(model.maxWaitingSeen));
        model.require(model.waitWasWaiting, "check.waitWatched", "true", "false");
        model.require(model.waitWoke, "check.waitWoke", "true", "false");
    });

    // 5) 轮次中途新增：不在本轮冻结列表中，pass = 当前 virtualNow
    run("5-start-mid-round", [](Model& model) {
        model.trackMidRoundSpawn = true;
        model.spawn(50, yielding(8));
        model.spawn(50, yielding(8));
        model.spawn(50, yielding(8));
        model.spawn(50, [&model] {
            model.spawn(50, yielding(5));
            coro::yield();
            coro::yield();
        });
    }, [](Model& model) {
        model.require(model.midRoundSpawnSeen, "check.midRoundSpawned", "true", "false");
        model.require(!model.midRoundInFrozenOfSpawnRound,
                      "check.midRoundAbsentFromFrozen", "false", "true");
        model.require(model.midRoundFirstDispatchSeen,
                      "check.midRoundFirstDispatch", "true", "false");
    });

    // 6) 正常退出与异常退出：无残留、无重复入队
    run("6-normal-and-exception-exit", [](Model& model) {
        model.spawn(50, yielding(3));
        model.spawn(50, [] {
            coro::yield();
            coro::yield();
            throw std::runtime_error("reference-model exception path");
        });
        for (int i = 0; i < 4; ++i) model.spawn(50, yielding(5));
    }, [](Model& model) {
        model.require(model.tasks.size() == 6, "check.exitTasks", "6",
                      std::to_string(model.tasks.size()));
        bool sawExitedAfterDispatch = false;
        for (auto const& task : model.tasks) {
            if (task->status == Task::St::Exited && task->dispatchCount > 0) {
                sawExitedAfterDispatch = true;
            }
        }
        model.require(sawExitedAfterDispatch, "check.exitedObserved", "true", "false");
    });

    // 7) Windows 回环 socket：BLOCKED 期间不在就绪集合，恢复后重新入队
    run("7-socket-loopback", [](Model& model) {
        model.blockWatchEnabled = true;
        model.blockWatch = model.spawn(60, [] {
            Ptr<Socket> listener = std::make_shared<Socket>();
            listener->setsockopt(SOL_SOCKET, SO_REUSEADDR, 1);
            listener->bind(SocketAddr("127.0.0.1", 27871));
            listener->listen(16);
            Ptr<Socket> connection = listener->accept();
            char request[5] = {0};
            connection->readAll(request, 5);
            connection->writeAll("ok", 2);
            connection->close();
            listener->close();
            for (int i = 0; i < 10; ++i) coro::yield();
        })->tokenForTest();
        model.spawn(60, [] {
            Ptr<Socket> connection = std::make_shared<Socket>();
            connection->connect(SocketAddr("127.0.0.1", 27871));
            connection->writeAll("hello", 5);
            char reply[2] = {0};
            connection->readAll(reply, 2);
            connection->close();
        });
        for (int i = 0; i < 6; ++i) model.spawn(50, yielding(20));
    }, [](Model& model) {
        model.require(model.maxBlockedSeen > 0, "check.blockedObserved", ">0",
                      std::to_string(model.maxBlockedSeen));
        model.require(model.blockWasBlocked, "check.blockWatched", "true", "false");
        model.require(model.blockWoke, "check.blockWoke", "true", "false");
    });
}

// ---------------------------------------------------------------------------
// 种子随机事件序列
// ---------------------------------------------------------------------------

struct RAction {
    enum class Kind { Yield, Exit, TimedWait, Wake, Sleep, Spawn } kind = Kind::Yield;
    int priority = 50;
    std::shared_ptr<struct RScript> child;
};

struct RScript {
    std::vector<RAction> actions;
    size_t index = 0;
};

Ptr<Event> g_randomEvent;

std::shared_ptr<RScript> makeScript(uint64_t seed, int id, int depth);
std::function<void()> makeBody(std::shared_ptr<RScript> script);

std::shared_ptr<RScript> makeScript(uint64_t seed, int id, int depth) {
    std::mt19937_64 rng(seed * 1000003ULL + static_cast<uint64_t>(id) * 7919ULL + 17ULL);
    std::shared_ptr<RScript> script = std::make_shared<RScript>();
    const int length = depth == 0 ? 70 : 30;
    int children = 0;
    for (int i = 0; i < length; ++i) {
        RAction action;
        if (i == length - 1) {
            action.kind = RAction::Kind::Exit;
        } else {
            uint64_t roll = rng() % 100;
            if (roll < 50) {
                action.kind = RAction::Kind::Yield;
            } else if (roll < 65) {
                action.kind = RAction::Kind::TimedWait;
            } else if (roll < 75) {
                action.kind = RAction::Kind::Wake;
            } else if (roll < 85) {
                action.kind = RAction::Kind::Sleep;
            } else if (depth < 2 && children < 2) {
                action.kind = RAction::Kind::Spawn;
                action.priority = static_cast<int>(20 + (rng() % 81));
                int childId = id * 3 + (++children);
                action.child = makeScript(seed, childId, depth + 1);
            } else {
                action.kind = RAction::Kind::Yield;
            }
        }
        script->actions.push_back(std::move(action));
    }
    return script;
}

std::function<void()> makeBody(std::shared_ptr<RScript> script) {
    return [script] {
        RScript& state = *script;
        while (state.index < state.actions.size()) {
            RAction action = state.actions[state.index++];
            switch (action.kind) {
            case RAction::Kind::Yield:
                coro::yield();
                break;
            case RAction::Kind::Exit:
                return;
            case RAction::Kind::TimedWait:
                g_randomEvent->timedWaitFor(Time::millisec(1));
                break;
            case RAction::Kind::Wake:
                g_randomEvent->notifyOne();
                break;
            case RAction::Kind::Sleep:
                coro::sleep(Time::millisec(1));
                break;
            case RAction::Kind::Spawn:
                if (g_model) g_model->spawn(action.priority, makeBody(action.child));
                break;
            }
        }
    };
}

void randomScenarios(int& passed, int& failed) {
    const int seeds = 20;
    int priorities[6] = {95, 85, 60, 50, 35, 20};
    for (int seed = 1; seed <= seeds; ++seed) {
        std::string name = "B-seeded-random";
        uint64_t dispatches = 0;
        bool ok = runScenario(name, seed, [&](Model& model) {
            g_randomEvent = std::make_shared<Event>();
            for (int i = 0; i < 6; ++i) {
                model.spawn(priorities[i], makeBody(makeScript(static_cast<uint64_t>(seed), i + 1, 0)));
            }
        }, nullptr, &dispatches);
        if (ok) {
            ++passed;
        } else {
            ++failed;
        }
        if (ok && dispatches < 200) {
            std::cout << "MISMATCH scenario=\"B-seeded-random\" seed=" << seed
                      << " dispatch=" << dispatches
                      << " field=coverage\n  expected: >=200 dispatches\n"
                      << "  actual:   " << dispatches << "\n";
            ++failed;
            --passed;
        }
        g_randomEvent.reset();
    }
}

} // namespace

int main() {
    std::cout << "Reference model: comparing independent WFQ scheduler model against Hub at every dispatch\n";
    installObservers();

    int passed = 0;
    int failed = 0;

    fixedScenarios(passed, failed);
    randomScenarios(passed, failed);

    coro::clearObserversForTest();
    coro::cleanupHub();

    std::cout << "scenario groups passed=" << passed << " failed=" << failed << "\n";
    if (failed != 0) {
        std::cout << "Reference model FAILED\n";
        return 1;
    }
    std::cout << "Reference model passed\n";
    return 0;
}
