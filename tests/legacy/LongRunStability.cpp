/**
 * @file LongRunStability.cpp
 * @brief 阶段 B：每协程 stride/WFQ 调度的长期稳定性与公平性观测。
 *
 * 通过 CORO_TESTING 观测钩子记录每次真实派发，输出结构化指标（PHASEB_JSON 行）：
 *   - 每协程实际服务次数、服务比与权重比、最大服务间隔；
 *   - 虚拟时间滞后分布（就绪集合 max(pass)-min(pass)）；
 *   - 零服务协程数、最终 ready/waiting/blocked/pending；
 *   - 遗漏/重复/未知 Token/计数不一致/残留/异常退出检查。
 *
 * 额外提供四个验收场景：
 *   inversion_high_heavy / inversion_low_heavy / balanced_tiers / arrivals_mixed。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <coro/coro.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "SoakSupport.hpp"

using namespace coro;

namespace {

static int tierOf(int priority) {
    return priority >= 80 ? 0 : (priority >= 30 ? 1 : 2);
}

static const char* tierName(int tier) {
    return tier == 0 ? "high" : (tier == 1 ? "normal" : "low");
}

struct TaskState {
    Ptr<Coroutine> coro;
    int staticPriority = 50;
    int tier = 1;
    int weight = 2;
    int stride = 2;
    bool permanent = false;
    uint64_t observedDispatches = 0;
    uint64_t firstDispatch = 0;
    uint64_t lastDispatch = 0;
    uint64_t maxInterval = 0;
};

struct GroupMetrics {
    std::string scenario;
    int size = 0;
    uint64_t seed = 0;
    uint64_t target = 0;

    uint64_t dispatchCount = 0;
    uint64_t scheduleCount = 0;
    uint64_t retiredTasks = 0;
    uint64_t taskCount = 0;

    uint64_t serviceByTier[3] = {0, 0, 0};
    uint64_t taskCountByTier[3] = {0, 0, 0};
    uint64_t weightSumByTier[3] = {0, 0, 0};
    uint64_t maxIntervalByTier[3] = {0, 0, 0};
    uint64_t sumTaskMaxInterval = 0;

    uint64_t zeroService = 0;
    uint64_t permanentTasks = 0;

    uint64_t lagSamples = 0;
    uint64_t lagSum = 0;
    uint64_t maxLag = 0;
    std::array<uint64_t, 9> lagHistogram{};

    uint64_t dispatchIndexErrors = 0;
    uint64_t roundOrderErrors = 0;
    uint64_t duplicateCandidateErrors = 0;
    uint64_t unknownTokenErrors = 0;
    uint64_t countMismatches = 0;
    uint64_t selectedInRemainingErrors = 0;
    uint64_t arrivalPassErrors = 0;

    uint64_t finalReady = 0;
    uint64_t finalPending = 0;
    uint64_t finalBlocked = 0;
    uint64_t finalWaiting = 0;
    uint64_t liveAtEnd = 0;

    std::string firstError;
    uint64_t firstErrorDispatch = 0;
    bool fatal = false;

    uint64_t lastRound = 0;
    uint64_t expectedInRound = 0;
    uint64_t lastRoundCandidateCount = 0;

    // 长稳采样：秒级输出 RSS 与队列长度，结束后做趋势判定。
    uint64_t runStartNs = 0;
    uint64_t lastSoakSampleNs = 0;
    std::vector<uint64_t> rssSamples;

    uint64_t generation = 0;
    std::unordered_map<CoroutineToken, TaskState*, CoroutineTokenHash> byToken;
    std::vector<std::unique_ptr<TaskState>> states;
    std::unordered_set<uint64_t> roundCandidateIds;

    TaskState* registerTask(Ptr<Coroutine> const& coro, bool permanent) {
        auto state = std::make_unique<TaskState>();
        state->coro = coro;
        state->staticPriority = coro->priorityForTest();
        state->tier = tierOf(state->staticPriority);
        state->weight = coro->weightForTest();
        state->stride = coro->strideForTest();
        state->permanent = permanent;
        TaskState* raw = state.get();
        byToken[coro->tokenForTest()] = raw;
        ++taskCount;
        ++taskCountByTier[state->tier];
        weightSumByTier[state->tier] += state->weight;
        if (permanent) ++permanentTasks;
        states.push_back(std::move(state));
        return raw;
    }

    void fail(uint64_t dispatch, std::string const& message) {
        if (fatal) return;
        fatal = true;
        firstErrorDispatch = dispatch;
        firstError = message;
    }

    void onSchedule(ScheduleEvent const&) {
        ++scheduleCount;
    }

    static uint64_t tokenId(CoroutineToken const& token) {
        return token.hubId ^ (token.sequence + 0x9e3779b97f4a7c15ULL
            + (token.hubId << 6) + (token.hubId >> 2));
    }

    void retireIfExited(TaskState& state) {
        Ptr<Coroutine> coro = state.coro;
        if (!coro) return;
        Coroutine::Status status = coro->status();
        if (status != Coroutine::EXITED && status != Coroutine::DELETED) return;
        if (coro->dispatchCountForTest() != state.observedDispatches) {
            ++countMismatches;
            fail(dispatchCount, "per-task dispatch count differs from observer");
        }
        byToken.erase(coro->tokenForTest());
        coro.reset();
        state.coro.reset();
        ++retiredTasks;
    }

    void observeSelected(TaskState& state, uint64_t dispatch) {
        if (state.observedDispatches == 0) {
            state.firstDispatch = dispatch;
        } else {
            const uint64_t interval = dispatch - state.lastDispatch;
            if (interval > state.maxInterval) state.maxInterval = interval;
        }
        state.lastDispatch = dispatch;
        ++state.observedDispatches;
        ++serviceByTier[state.tier];
        if (state.maxInterval > maxIntervalByTier[state.tier]) {
            maxIntervalByTier[state.tier] = state.maxInterval;
        }
    }

    void sampleLag(uint64_t dispatch) {
        std::vector<CoroutineToken> tokens = hub()->readyQueueTokensForTest();
        std::vector<CoroutineToken> pending = hub()->pendingTokensForTest();
        tokens.insert(tokens.end(), pending.begin(), pending.end());

        uint64_t minimum = UINT64_MAX;
        uint64_t maximum = 0;
        for (CoroutineToken const& token : tokens) {
            auto it = byToken.find(token);
            if (it == byToken.end()) {
                ++unknownTokenErrors;
                std::ostringstream out;
                out << "ready token has no registered task state at dispatch " << dispatch;
                fail(dispatch, out.str());
                continue;
            }
            const uint64_t pass = it->second->coro->passForTest();
            minimum = (std::min)(minimum, pass);
            maximum = (std::max)(maximum, pass);
        }
        if (tokens.empty()) return;
        const uint64_t lag = maximum - minimum;
        ++lagSamples;
        lagSum += lag;
        if (lag > maxLag) maxLag = lag;
        size_t bucket = 8;
        if (lag == 0) bucket = 0;
        else if (lag <= 2) bucket = 1;
        else if (lag <= 4) bucket = 2;
        else if (lag <= 8) bucket = 3;
        else if (lag <= 16) bucket = 4;
        else if (lag <= 32) bucket = 5;
        else if (lag <= 64) bucket = 6;
        else if (lag <= 128) bucket = 7;
        ++lagHistogram[bucket];
    }

    void onDispatch(DispatchObservation const& observation) {
        ++dispatchCount;
        if (runStartNs != 0) {
            const uint64_t now = soak::nowNs();
            if (lastSoakSampleNs == 0) {
                lastSoakSampleNs = now;
            } else if (now - lastSoakSampleNs >= 1000000000ULL) {
                lastSoakSampleNs = now;
                const uint64_t rss = soak::rssKb();
                rssSamples.push_back(rss);
                soak::emitSample("sched", scenario.c_str(), size,
                                 (now - runStartNs) / 1000000ULL, dispatchCount, rss,
                                 hub()->readyCountForTest(), hub()->pendingCountForTest(),
                                 hub()->blockedCountForTest(), hub()->waitingCountForTest());
            }
        }
        if (observation.dispatchIndex != dispatchCount) {
            ++dispatchIndexErrors;
            std::ostringstream out;
            out << "dispatch index mismatch: observed " << observation.dispatchIndex
                << ", expected " << dispatchCount;
            fail(dispatchCount, out.str());
        }

        if (observation.roundIndex != lastRound) {
            if (lastRound != 0 && expectedInRound != lastRoundCandidateCount) {
                ++roundOrderErrors;
                fail(dispatchCount, "previous round omitted a frozen candidate");
            }
            lastRound = observation.roundIndex;
            lastRoundCandidateCount = observation.roundCandidates.size();
            expectedInRound = 1;
            roundCandidateIds.clear();
            for (auto const& token : observation.roundCandidates) {
                if (!roundCandidateIds.insert(tokenId(token)).second) {
                    ++duplicateCandidateErrors;
                    fail(dispatchCount, "duplicate token inside frozen round candidates");
                }
            }
        } else {
            ++expectedInRound;
        }

        if (observation.roundCandidates.size() < expectedInRound ||
            tokenId(observation.roundCandidates[expectedInRound - 1]) != tokenId(observation.selected)) {
            ++roundOrderErrors;
            fail(dispatchCount, "selected coroutine differs from frozen round order");
        }
        for (CoroutineToken const& token : observation.remainingCandidates) {
            if (tokenId(token) == tokenId(observation.selected)) {
                ++selectedInRemainingErrors;
                fail(dispatchCount, "selected coroutine still present in remaining candidates");
            }
        }

        auto selectedIt = byToken.find(observation.selected);
        if (selectedIt == byToken.end()) {
            ++unknownTokenErrors;
            fail(dispatchCount, "selected token has no registered task state");
        } else {
            TaskState& selected = *selectedIt->second;
            observeSelected(selected, dispatchCount);
            if (selected.coro->dispatchCountForTest() != selected.observedDispatches) {
                ++countMismatches;
                fail(dispatchCount, "selected task dispatch count differs from observer");
            }
            retireIfExited(selected);
        }

        if ((dispatchCount & 4095) == 0) sampleLag(dispatchCount);
    }

    bool reachedTarget() const { return dispatchCount >= target; }

    double servicePerTask(int tier) const {
        return taskCountByTier[tier] == 0 ? 0.0
            : double(serviceByTier[tier]) / double(taskCountByTier[tier]);
    }
    double weightPerTask(int tier) const {
        return taskCountByTier[tier] == 0 ? 0.0
            : double(weightSumByTier[tier]) / double(taskCountByTier[tier]);
    }
    double serviceShare(int tier) const {
        const uint64_t total = serviceByTier[0] + serviceByTier[1] + serviceByTier[2];
        return total == 0 ? 0.0 : double(serviceByTier[tier]) / double(total);
    }
};

struct Options {
    bool single = false;
    int size = 0;
    std::string distribution;
    uint64_t seed = 0;
    uint64_t target = 1000000;
};

std::atomic<bool> gStop{false};
std::atomic<bool> gFatal{false};

Ptr<Coroutine> startRegistered(GroupMetrics& metrics, std::function<void()> body,
                               Coroutine::Priority priority, bool permanent = true,
                               uint32_t stackSize = CORO_STACK_SIZE) {
    Ptr<Coroutine> coro = hub()->startWithPriority(std::move(body), priority, stackSize);
    metrics.registerTask(coro, permanent);
    return coro;
}

void runGroup(GroupMetrics& metrics, std::string const& distribution) {
    metrics.scenario = distribution;
    const int n = metrics.size;
    gStop = false;
    gFatal = false;

    setDispatchObserverForTest([&](DispatchObservation const& observation) {
        metrics.onDispatch(observation);
        if (metrics.reachedTarget() || metrics.fatal) {
            gStop = true;
            if (metrics.fatal) gFatal = true;
        }
    });
    setScheduleObserverForTest([&](ScheduleEvent const& event) {
        metrics.onSchedule(event);
    });

    auto yieldingForever = [] {
        while (!gStop.load(std::memory_order_relaxed)) yield();
    };

    if (distribution == "balanced") {
        for (int i = 0; i < n; ++i) {
            const Coroutine::Priority priority =
                (i % 3 == 0) ? 90 : ((i % 3 == 1) ? 50 : 10);
            startRegistered(metrics, yieldingForever, priority);
        }
    } else if (distribution == "high_heavy") {
        const int lowCount = (std::min)(2, (std::max)(1, n / 8));
        const int normalCount = (n > 4) ? 1 : 0;
        const int highCount = n - lowCount - normalCount;
        for (int i = 0; i < highCount; ++i) startRegistered(metrics, yieldingForever, 90);
        for (int i = 0; i < normalCount; ++i) startRegistered(metrics, yieldingForever, 50);
        for (int i = 0; i < lowCount; ++i) startRegistered(metrics, yieldingForever, 10);
    } else if (distribution == "high_arrivals") {
        startRegistered(metrics, yieldingForever, 10);
        startRegistered(metrics, yieldingForever, 50);
        const int targetHigh = (std::max)(2, n / 4);
        auto live = std::make_shared<size_t>(0);
        startRegistered(metrics, [&metrics, targetHigh, live] {
            while (!gStop.load(std::memory_order_relaxed)) {
                while (*live < size_t(targetHigh) && !gStop.load(std::memory_order_relaxed)) {
                    ++*live;
                    startRegistered(metrics, [live] {
                        for (int i = 0; i < 5 && !gStop.load(std::memory_order_relaxed); ++i) yield();
                        --*live;
                    }, 90, false, 64 * 1024);
                }
                yield();
            }
        }, 90);
    } else if (distribution == "short_long") {
        const int longCount = (std::max)(2, n / 8);
        for (int i = 0; i < longCount; ++i) {
            const Coroutine::Priority priority = (i % 3 == 0) ? 90 : ((i % 3 == 1) ? 50 : 10);
            startRegistered(metrics, yieldingForever, priority);
        }
        const int liveTarget = (std::max)(2, (n * 3) / 4);
        auto live = std::make_shared<size_t>(0);
        startRegistered(metrics, [&metrics, liveTarget, live] {
            uint64_t created = 0;
            while (!gStop.load(std::memory_order_relaxed)) {
                while (*live < size_t(liveTarget) && !gStop.load(std::memory_order_relaxed)) {
                    ++created;
                    ++*live;
                    const uint64_t token = created;
                    const Coroutine::Priority priority =
                        (token % 3 == 0) ? 90 : ((token % 3 == 1) ? 50 : 10);
                    startRegistered(metrics, [live, token] {
                        uint64_t state = token * 6364136223846793005ULL + 1442695040888963407ULL;
                        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
                        const int iterations = 5 + int((state >> 33) % 11);
                        for (int i = 0; i < iterations && !gStop.load(std::memory_order_relaxed); ++i) yield();
                        --*live;
                    }, priority, false, 64 * 1024);
                }
                yield();
            }
        }, 50);
    } else if (distribution == "wait_wake") {
        Ptr<Event> event(new Event);
        const int waiters = (std::max)(1, n - 1);
        for (int i = 0; i < waiters; ++i) {
            const Coroutine::Priority priority = (i % 3 == 0) ? 90 : ((i % 3 == 1) ? 50 : 10);
            startRegistered(metrics, [event] {
                while (!gStop.load(std::memory_order_relaxed)) event->wait();
            }, priority);
        }
        startRegistered(metrics, [event] {
            while (!gStop.load(std::memory_order_relaxed)) {
                event->notifyAll();
                yield();
            }
            event->notifyAll();
        }, 50);
    } else if (distribution == "inversion_high_heavy") {
        for (int i = 0; i < 100; ++i) startRegistered(metrics, yieldingForever, 90);
        startRegistered(metrics, yieldingForever, 10);
    } else if (distribution == "inversion_low_heavy") {
        startRegistered(metrics, yieldingForever, 90);
        for (int i = 0; i < 100; ++i) startRegistered(metrics, yieldingForever, 10);
    } else if (distribution == "balanced_tiers") {
        for (int i = 0; i < 100; ++i) startRegistered(metrics, yieldingForever, 90);
        for (int i = 0; i < 100; ++i) startRegistered(metrics, yieldingForever, 50);
        for (int i = 0; i < 100; ++i) startRegistered(metrics, yieldingForever, 10);
    } else if (distribution == "arrivals_mixed") {
        startRegistered(metrics, yieldingForever, 10);
        startRegistered(metrics, yieldingForever, 50);
        for (int i = 0; i < 4; ++i) startRegistered(metrics, yieldingForever, 90);
        const size_t liveTarget = 8;
        auto live = std::make_shared<size_t>(0);
        startRegistered(metrics, [&metrics, liveTarget, live] {
            while (!gStop.load(std::memory_order_relaxed)) {
                while (*live < liveTarget && !gStop.load(std::memory_order_relaxed)) {
                    const uint64_t expectedPass = hub()->virtualNowForTest();
                    ++*live;
                    Ptr<Coroutine> child = startRegistered(metrics, [live] {
                        for (int i = 0; i < 6 && !gStop.load(std::memory_order_relaxed); ++i) yield();
                        --*live;
                    }, 90, false, 64 * 1024);
                    if (child->passForTest() != expectedPass) {
                        ++metrics.arrivalPassErrors;
                        metrics.fail(metrics.dispatchCount,
                            "new coroutine pass differs from current virtual time");
                    }
                }
                yield();
            }
        }, 50);
    } else {
        throw std::runtime_error("unknown distribution: " + distribution);
    }

    metrics.runStartNs = soak::nowNs();
    metrics.lastSoakSampleNs = 0;
    const auto started = std::chrono::steady_clock::now();
    std::string exceptionText;
    try {
        hub()->run();
    } catch (std::exception const& error) {
        exceptionText = error.what();
    } catch (...) {
        exceptionText = "unknown exception";
    }
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    metrics.runStartNs = 0;

    // 收尾采样与 RSS 趋势判定（样本不足时不做判定）。
    metrics.rssSamples.push_back(soak::rssKb());
    {
        std::string trendReason;
        if (!soak::rssTrendOk(metrics.rssSamples, trendReason)) {
            metrics.fail(metrics.dispatchCount, trendReason);
        }
    }

    clearObserversForTest();

    SchedulerStats finalStats = hub()->stats();
    metrics.finalReady = hub()->readyCountForTest();
    metrics.finalPending = hub()->pendingCountForTest();
    metrics.finalBlocked = size_t(hub()->blockedCountForTest());
    metrics.finalWaiting = size_t(hub()->waitingCountForTest());

    uint64_t summedDispatches = 0;
    for (auto& statePtr : metrics.states) {
        TaskState& state = *statePtr;
        if (state.coro) {
            ++metrics.liveAtEnd;
            const uint64_t observed = state.coro->dispatchCountForTest();
            summedDispatches += observed;
            if (observed != state.observedDispatches) {
                ++metrics.countMismatches;
                metrics.fail(metrics.dispatchCount, "per-task dispatch count differs from observer");
            }
            Coroutine::Status status = state.coro->status();
            if (status != Coroutine::EXITED && status != Coroutine::DELETED) {
                metrics.fail(metrics.dispatchCount, "task still alive after scheduler stopped");
            }
        } else {
            summedDispatches += state.observedDispatches;
        }
        if (state.permanent && state.observedDispatches == 0) ++metrics.zeroService;
        metrics.sumTaskMaxInterval += state.maxInterval;
    }
    if (summedDispatches != metrics.dispatchCount) {
        std::ostringstream out;
        out << "dispatch count mismatch: per-task sum " << summedDispatches
            << ", observer " << metrics.dispatchCount;
        metrics.fail(metrics.dispatchCount, out.str());
    }

    const double meanLag = metrics.lagSamples == 0 ? 0.0
        : double(metrics.lagSum) / double(metrics.lagSamples);
    auto shareOf = [&](int tier) { return metrics.serviceShare(tier); };
    auto expectedShare = [](int tier) {
        return tier == 0 ? 4.0 / 7.0 : (tier == 1 ? 2.0 / 7.0 : 1.0 / 7.0);
    };

    std::cout << "PHASEB_JSON {"
              << "\"scenario\":\"" << distribution << "\""
              << ",\"size\":" << metrics.size
              << ",\"seed\":" << metrics.seed
              << ",\"target\":" << metrics.target
              << ",\"dispatchCount\":" << metrics.dispatchCount
              << ",\"scheduleEvents\":" << metrics.scheduleCount
              << ",\"elapsedMs\":" << elapsedMs
              << ",\"taskCount\":" << metrics.taskCount
              << ",\"retiredTasks\":" << metrics.retiredTasks
              << ",\"permanentTasks\":" << metrics.permanentTasks
              << ",\"zeroService\":" << metrics.zeroService
              << ",\"serviceByTier\":[" << metrics.serviceByTier[0] << ","
              << metrics.serviceByTier[1] << "," << metrics.serviceByTier[2] << "]"
              << ",\"taskCountByTier\":[" << metrics.taskCountByTier[0] << ","
              << metrics.taskCountByTier[1] << "," << metrics.taskCountByTier[2] << "]"
              << ",\"servicePerTask\":[" << metrics.servicePerTask(0) << ","
              << metrics.servicePerTask(1) << "," << metrics.servicePerTask(2) << "]"
              << ",\"weightPerTask\":[" << metrics.weightPerTask(0) << ","
              << metrics.weightPerTask(1) << "," << metrics.weightPerTask(2) << "]"
              << ",\"share\":[" << shareOf(0) << "," << shareOf(1) << "," << shareOf(2) << "]"
              << ",\"expectedShare\":[" << expectedShare(0) << "," << expectedShare(1)
              << "," << expectedShare(2) << "]"
              << ",\"maxIntervalByTier\":[" << metrics.maxIntervalByTier[0] << ","
              << metrics.maxIntervalByTier[1] << "," << metrics.maxIntervalByTier[2] << "]"
              << ",\"meanTaskMaxInterval\":"
              << (metrics.taskCount == 0 ? 0.0 : double(metrics.sumTaskMaxInterval) / double(metrics.taskCount))
              << ",\"virtualLag\":{\"samples\":" << metrics.lagSamples
              << ",\"mean\":" << meanLag
              << ",\"max\":" << metrics.maxLag
              << ",\"histogram\":[";
    for (size_t i = 0; i < metrics.lagHistogram.size(); ++i) {
        if (i) std::cout << ",";
        std::cout << metrics.lagHistogram[i];
    }
    std::cout << "]}"
              << ",\"finalReady\":" << metrics.finalReady
              << ",\"finalPending\":" << metrics.finalPending
              << ",\"finalWaiting\":" << metrics.finalWaiting
              << ",\"finalBlocked\":" << metrics.finalBlocked
              << ",\"liveAtEnd\":" << metrics.liveAtEnd
              << ",\"dispatchIndexErrors\":" << metrics.dispatchIndexErrors
              << ",\"roundOrderErrors\":" << metrics.roundOrderErrors
              << ",\"duplicateCandidateErrors\":" << metrics.duplicateCandidateErrors
              << ",\"unknownTokenErrors\":" << metrics.unknownTokenErrors
              << ",\"countMismatches\":" << metrics.countMismatches
              << ",\"selectedInRemainingErrors\":" << metrics.selectedInRemainingErrors
              << ",\"arrivalPassErrors\":" << metrics.arrivalPassErrors
              << ",\"firstErrorDispatch\":" << metrics.firstErrorDispatch
              << ",\"firstError\":\"" << (metrics.firstError.empty() ? "" : metrics.firstError) << "\""
              << ",\"exception\":\"" << exceptionText << "\""
              << ",\"status\":\""
              << ((metrics.fatal || !exceptionText.empty()
                   || metrics.finalReady != 0 || metrics.finalPending != 0
                   || metrics.finalBlocked != 0 || metrics.finalWaiting != 0
                   || metrics.liveAtEnd != 0) ? "FAIL" : "PASS")
              << "\"}"
              << std::endl;

    cleanupHub();
}

// 验收断言：返回空字符串表示通过，否则返回具体反例。
std::string verifyAcceptance(GroupMetrics const& m) {
    std::ostringstream out;
    if (m.fatal) {
        out << "fatal error at dispatch " << m.firstErrorDispatch << ": " << m.firstError;
        return out.str();
    }
    if (m.zeroService != 0) {
        out << "zero-service coroutines=" << m.zeroService;
        return out.str();
    }
    const double high = m.servicePerTask(0);
    const double normal = m.servicePerTask(1);
    const double low = m.servicePerTask(2);
    if (m.scenario == "inversion_high_heavy") {
        if (low <= 0) {
            out << "low-priority coroutine received no service";
            return out.str();
        }
        const double ratio = high / low;
        if (ratio < 3.5 || ratio > 4.5) {
            out << "high/low per-coroutine ratio=" << ratio;
            return out.str();
        }
        if (m.maxIntervalByTier[2] > 500) {
            out << "low max service interval=" << m.maxIntervalByTier[2];
            return out.str();
        }
        if (m.maxIntervalByTier[0] > 150) {
            out << "high max service interval=" << m.maxIntervalByTier[0];
            return out.str();
        }
    } else if (m.scenario == "inversion_low_heavy") {
        if (high <= low) {
            out << "high per-coroutine service=" << high
                << " not above low=" << low;
            return out.str();
        }
        const double ratio = high / low;
        if (ratio < 3.5 || ratio > 4.5) {
            out << "high/low per-coroutine ratio=" << ratio;
            return out.str();
        }
    } else if (m.scenario == "balanced_tiers") {
        const double expected[3] = {4.0 / 7.0, 2.0 / 7.0, 1.0 / 7.0};
        for (int tier = 0; tier < 3; ++tier) {
            const double share = m.serviceShare(tier);
            if (std::abs(share - expected[tier]) > expected[tier] * 0.05) {
                out << "tier " << tierName(tier) << " share=" << share
                    << " expected=" << expected[tier];
                return out.str();
            }
        }
    } else if (m.scenario == "arrivals_mixed") {
        if (m.arrivalPassErrors != 0) {
            out << "new coroutine pass errors=" << m.arrivalPassErrors;
            return out.str();
        }
        if (m.maxIntervalByTier[2] > 1000) {
            out << "permanent low-priority max interval=" << m.maxIntervalByTier[2];
            return out.str();
        }
        if (m.maxIntervalByTier[1] > 1000) {
            out << "permanent normal-priority max interval=" << m.maxIntervalByTier[1];
            return out.str();
        }
    }
    return std::string();
}

void printUsage(char const* name) {
    std::cout << "usage: " << name << " [--size N --dist NAME --seed N --target N]\n"
              << "distributions: balanced, high_heavy, high_arrivals, short_long, wait_wake,\n"
              << "               inversion_high_heavy, inversion_low_heavy, balanced_tiers, arrivals_mixed\n";
}

uint64_t parseU64(char const* text) {
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') throw std::runtime_error(std::string("invalid number: ") + text);
    return uint64_t(value);
}

struct RunSpec { int size; std::string distribution; uint64_t seed; };

} // namespace

int main(int argc, char** argv) {
    Options options;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--size") {
                options.size = int(parseU64(argv[++i]));
                options.single = true;
            } else if (arg == "--dist") {
                options.distribution = argv[++i];
                options.single = true;
            } else if (arg == "--seed") {
                options.seed = parseU64(argv[++i]);
            } else if (arg == "--target") {
                options.target = parseU64(argv[++i]);
            } else if (arg == "--help") {
                printUsage(argv[0]);
                return 0;
            } else {
                throw std::runtime_error("unknown argument: " + arg);
            }
        }
    } catch (std::exception const& error) {
        std::cerr << error.what() << std::endl;
        printUsage(argv[0]);
        return 2;
    }

    const std::vector<int> sizes = {8, 32, 128, 512};
    const std::vector<std::string> distributions = {
        "balanced", "high_heavy", "high_arrivals", "short_long", "wait_wake"
    };

    std::vector<RunSpec> runs;
    if (options.single) {
        if (options.size <= 0 || options.distribution.empty()) {
            printUsage(argv[0]);
            return 2;
        }
        runs.push_back({options.size, options.distribution, options.seed});
    } else {
        for (int size : sizes) {
            for (size_t d = 0; d < distributions.size(); ++d) {
                const uint64_t seed = 0x5eed0000ULL + uint64_t(size) * 131 + uint64_t(d);
                runs.push_back({size, distributions[d], seed});
            }
        }
        runs.push_back({101, "inversion_high_heavy", 0x1a2b3c4dULL});
        runs.push_back({101, "inversion_low_heavy", 0x1a2b3c4eULL});
        runs.push_back({300, "balanced_tiers", 0x1a2b3c4fULL});
        runs.push_back({512, "arrivals_mixed", 0x1a2b3c50ULL});
    }

    bool failed = false;
    for (RunSpec const& run : runs) {
        GroupMetrics metrics;
        metrics.size = run.size;
        metrics.seed = run.seed;
        metrics.target = options.target;
        metrics.scenario = run.distribution;
        std::cout << "PHASEB_BEGIN scenario=" << run.distribution
                  << " size=" << run.size
                  << " seed=" << run.seed
                  << " target=" << options.target << std::endl;
        runGroup(metrics, run.distribution);
        const std::string acceptance = verifyAcceptance(metrics);
        if (!acceptance.empty()) {
            std::cout << "PHASEB_ACCEPTANCE_FAIL scenario=" << run.distribution
                      << " size=" << run.size << " reason=\"" << acceptance << "\"" << std::endl;
            failed = true;
        }
    }
    std::cout << "PHASEB_MATRIX " << (failed ? "FAIL" : "PASS") << std::endl;
    return failed ? 1 : 0;
}
