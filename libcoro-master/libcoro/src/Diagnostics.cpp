/**
 * @file Diagnostics.cpp
 * @brief 违规诊断通道的实现
 */

#include "coro/Diagnostics.hpp"
#include <atomic>

namespace coro {

namespace {

std::mutex& handlerMutex() {
    static std::mutex mutex;
    return mutex;
}

ViolationHandler& handlerSlot() {
    static ViolationHandler handler;
    return handler;
}

std::atomic<uint64_t>& violationCounter() {
    static std::atomic<uint64_t> count(0);
    return count;
}

char const* kindName(ViolationKind kind) {
    switch (kind) {
    case ViolationKind::StateTransition: return "state-transition";
    case ViolationKind::DeadCoroutine: return "dead-coroutine";
    case ViolationKind::SelfJoin: return "self-join";
    case ViolationKind::SchedulerContext: return "scheduler-context";
    case ViolationKind::WaitGeneration: return "wait-generation";
    case ViolationKind::Resource: return "resource";
    case ViolationKind::InternalInvariant: return "internal-invariant";
    case ViolationKind::Contract: return "contract";
    }
    return "unknown";
}

}

void setViolationHandler(ViolationHandler handler) {
    std::lock_guard<std::mutex> lock(handlerMutex());
    handlerSlot() = std::move(handler);
}

uint64_t violationCount() {
    return violationCounter().load(std::memory_order_relaxed);
}

void reportViolation(ViolationInfo const& info) {
    violationCounter().fetch_add(1, std::memory_order_relaxed);

    ViolationHandler handler;
    {
        std::lock_guard<std::mutex> lock(handlerMutex());
        handler = handlerSlot();
    }
    if (handler) {
        handler(info);
    } else {
        std::fprintf(stderr, "[coro violation] kind=%s operation=%s expected=%s actual=%s at %s:%d\n",
                     kindName(info.kind), info.operation, info.expected, info.actual, info.file, info.line);
        std::fflush(stderr);
    }
#ifdef CORO_VIOLATION_FATAL
    std::terminate();
#endif
}

}
