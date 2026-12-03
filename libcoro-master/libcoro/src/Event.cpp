/**
 * @file Event.cpp
 * @brief 事件同步原语 Event 的实现
 *
 * 实现 EventRecord::dispatch、Event 的 notifyOne/notifyAll/wait/timedWaitFor，
 * 以及号牌机制 waitToken/waitTokenValid/waitTokenDel。
 * 核心思想：用代际号（generation）配合号牌（token）精确控制唤醒，
 * 避免把一次已过期的等待错误地唤醒到下一轮等待。
 */


#include "coro/Common.hpp"
#include "coro/Event.hpp"
#include "coro/Hub.hpp"
#include "coro/Diagnostics.hpp"

namespace coro {


// 构造一条等待记录：弱引用持有协程，记录代际号与可选回调
EventRecord::EventRecord(Ptr<Coroutine> coro, uint64_t generation, std::function<void()> callback) : generation_(generation), callback_(callback) {
    coroutine_ = coro;
}

// 默认构造：一条空记录（不绑定任何协程、代际号为 0）
// 供「先声明后赋值」的场景使用，例如把 EventRecord 放进 std::map 的 emplace、
// 或局部变量稍后再指向真正要等待的协程。
EventRecord::EventRecord() : generation_(0) {}

// 触发该记录：有回调则执行回调（Selector 用），否则直接唤醒协程完成本次等待
void EventRecord::dispatch() const {
    if (callback_) callback_();
    else if (Ptr<Coroutine> coro = lock()) coro->completeWait(generation_, WaitOutcome::Event);
}

// 唤醒一个等待者：从号牌最小的开始找第一个仍有效的，触发后返回
void Event::notifyOne() {
    while (!waiter_.empty()) {
        std::map<EventWaitToken, EventRecord>::iterator it = waiter_.begin();
        EventRecord record = it->second;
        waiter_.erase(it);                  // 先摘除该等待者，避免重复唤醒
        if (record.lock()) { record.dispatch(); return; }  // 协程仍存活：触发并返回
    }
}

// 唤醒所有等待者：把整张表换出，逐个触发
void Event::notifyAll() {
    std::map<EventWaitToken, EventRecord> waiter;
    waiter.swap(waiter_);                  // 换出，期间新的 wait 会进入新表
    for (auto const& item : waiter) {
        if (item.second.lock()) item.second.dispatch();
    }
    if (waiter_.size()!=0) {
        // 等待表换出后又被回调重新注册（如回调内再次 wait）：仅上报，不破坏现场
        CORO_VIOLATION(ViolationKind::InternalInvariant, "Event::notifyAll", "empty waiter table after swap", "non-empty");
    }
}

// 当前协程阻塞等待：注册号牌后进入等待，被唤醒后由调用方决定后续
void Event::wait() {
    Ptr<Coroutine> coro = current();
    uint64_t generation = coro->beginWait();   // 开启新一轮等待，拿到代际号
    waitToken(coro, generation);               // 注册到等待表
    coro->wait(generation);                    // 阻塞，直到被 completeWait 唤醒
}

// 带超时等待：同时登记定时器与等待号牌，被唤醒后清理号牌并返回是否被事件唤醒
bool Event::timedWaitFor(const Time& timeout) {
    Ptr<Coroutine> coro = current();
    uint64_t generation = coro->beginWait();
    EventWaitToken token = waitToken(coro, generation);
    hub()->timeoutIs(timeout, coro, generation);  // 登记超时：到点会用 Timeout 结局唤醒
    coro->wait(generation);
    const bool notified = coro->waitOutcome(generation) == WaitOutcome::Event;  // 是否被事件唤醒（而非超时）
    waiter_.erase(token);                     // 清理号牌（无论事件还是超时都已结束等待）
    return notified;
}

// 注册一个等待者：分配号牌，存入记录，返回号牌
EventWaitToken Event::waitToken(Ptr<Coroutine> waiter, uint64_t generation, std::function<void()> callback) {
    const EventWaitToken token = nextToken_++;
    waiter_.emplace(token, EventRecord(waiter, generation, callback));
    return token;
}

// 判断号牌是否仍有效：存在且属于该协程
bool Event::waitTokenValid(Ptr<Coroutine> waiter, EventWaitToken token) {
    std::map<EventWaitToken, EventRecord>::iterator it = waiter_.find(token);
    return it != waiter_.end() && it->second.lock().get() == waiter.get();
}

// 注销号牌：从等待表中删除
void Event::waitTokenDel(EventWaitToken token) {
    waiter_.erase(token);
}

}
