/**
 * @file Event.hpp
 * @brief 事件同步原语 Event 的声明
 *
 * Event 是 libcoro 的核心同步原语，类似条件变量但面向协程：
 *   - wait()        当前协程阻塞，直到有人 notifyOne/notifyAll；
 *   - notifyOne()   唤醒一个等待者（若有）；
 *   - notifyAll()   唤醒所有等待者；
 *   - timedWaitFor() 带超时的等待；
 *   - wait(cond)    循环等待直到条件 cond 成立（类似 while(!cond) wait()）。
 *
 * 实现上用 EventWaitToken（自增整数）给每个等待者发“号牌”，
 * EventRecord 以弱引用持有协程并记录代际号，唤醒时校验，避免唤醒已失效的等待。
 * Selector 也复用这套 waitToken 机制来多路等待多个事件。
 */


#pragma once

#include "coro/Common.hpp"
#include "coro/Time.hpp"

namespace coro {

// 一条等待记录：记录谁在等、第几代等待、以及可选的自定义回调
class EventRecord {
public:
    // 构造一条等待记录
    //   参数 coro       : 正在等待的协程（只存弱引用，不延长其生命周期）
    //   参数 generation : 该次等待的代际号，唤醒时与协程的 waitGeneration_ 比对，防止过期唤醒
    //   参数 callback   : 可选回调；Selector 用它替代「直接唤醒协程」，普通 wait 传空即可
    EventRecord(Ptr<Coroutine> coro, uint64_t generation, std::function<void()> callback = std::function<void()>());
    EventRecord();                                          // 默认构造：空记录（无协程、代际 0），供容器占位/默认参数使用
    Ptr<Coroutine> lock() const { return coroutine_.lock(); }  // 尝试提升弱引用为强引用（协程可能已销毁）
    uint64_t generation() const { return generation_; }     // 取本记录登记时的代际号
    void dispatch() const;   // 触发：有回调则调回调，否则唤醒协程完成本次等待

private:
    WeakPtr<Coroutine> coroutine_;   // 弱引用：不延长协程生命周期
    uint64_t generation_;            // 等待代际号（防过期唤醒）
    std::function<void()> callback_; // 可选回调（Selector 用它来标记某事件触发）
};

typedef uint64_t EventWaitToken;     // 等待号牌类型：自增整数，唯一标识一次等待注册

class Event {
public:
    virtual ~Event() {}              // 虚析构：允许继承扩展（Socket 的读写互斥事件即通过 Ptr<Event> 持有）
    void notifyOne();                // 唤醒一个等待者（按号牌顺序）
    void notifyAll();                // 唤醒所有等待者
    void wait();                     // 当前协程阻塞等待
    bool timedWaitFor(const Time& timeout);  // 带超时等待，返回是否被事件唤醒（非超时）

    // 条件等待：循环 wait 直到 cond() 为真（典型用法：等待队列非空等）
    template <typename F>
    void wait(F cond) {
        while (!cond()) {
            wait();
        }
    }

private:
    size_t waiters() const { return waiter_.size(); }  // 当前等待者数量
    // 注册一个等待者，返回号牌；callback 非空时唤醒走回调而非直接唤醒协程
    EventWaitToken waitToken(Ptr<Coroutine> waiter, uint64_t generation, std::function<void()> callback = std::function<void()>());
    bool waitTokenValid(Ptr<Coroutine> waiter, EventWaitToken token);  // 号牌是否仍有效且属于该协程
    void waitTokenDel(EventWaitToken token);                           // 注销号牌（等待结束/取消时）

    std::map<EventWaitToken, EventRecord> waiter_;  // 等待者表：号牌 → 等待记录
    EventWaitToken nextToken_ = 1;                   // 下一个待分配的号牌
    friend class Selector;   // 选择器要复用 waitToken/waitTokenValid/waitTokenDel 三件套做多路等待
};

}
