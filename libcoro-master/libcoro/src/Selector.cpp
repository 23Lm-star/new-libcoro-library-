/**
 * @file Selector.cpp
 * @brief 多路事件选择器 Selector 的实现
 *
 * 实现 Selector::State（协程+代际+模式+触发位图）、链式注册 on()、
 * 以及 wait()：登记超时、阻塞等待，唤醒后对已触发的槽位执行回调并注销号牌。
 * 每个事件通过 waitToken 注册一个回调，回调被调用时标记对应槽位，
 * 并按 Any/All 模式决定是否提前完成等待。
 */

#include "coro/Common.hpp"
#include "coro/Selector.hpp"
#include "coro/Coroutine.hpp"
#include "coro/Hub.hpp"

namespace coro {

/**
 * @brief 构造一条选择器注册记录
 * @param event 被监听的事件（共享持有，等待期间保证有效）
 * @param func  事件触发后要执行的回调（可为空）
 * @param token 在该事件上注册到的号牌，wait() 结束时用于注销
 */
SelectorRecord::SelectorRecord(Ptr<Event> event, SelectorFunc func, EventWaitToken token)
    : event_(event), func_(func), token_(token) {}

// 选择器内部状态：记录等待协程、代际号、模式，以及每个事件的触发位图
struct Selector::State {
    State(Ptr<Coroutine> coroutine, uint64_t generation, Mode mode)
        : coroutine_(coroutine), generation_(generation), mode_(mode), completed_(false) {}

    // 第 index 个事件被触发：标记位图，并按模式判断是否完成本次等待
    void triggered(size_t index) {
        triggered_[index] = true;
        if (completed_) return;    // 已完成（可能由超时或其他事件触发），忽略后续
        // Any 模式：任一触发即完成；All 模式：全部触发才完成
        if (mode_ == Mode::Any || std::find(triggered_.begin(), triggered_.end(), false) == triggered_.end()) {
            completed_ = true;
            coroutine_->completeWait(generation_, WaitOutcome::Event);  // 唤醒等待协程
        }
    }

    Ptr<Coroutine> coroutine_;      // 等待中的协程
    uint64_t generation_;           // 本次等待代际号
    Mode mode_;                     // Any / All
    bool completed_;                // 是否已完成等待
    std::vector<bool> triggered_;   // 每个注册事件的触发位图
};

// 默认构造：Any 模式，绑定当前协程，开启代际
Selector::Selector() : mode_(Mode::Any), explicitWait_(false), waited_(false), hasTimeout_(false) {
    Ptr<Coroutine> coroutine = current();
    state_.reset(new State(coroutine, coroutine->beginWait(), mode_));
}

// 析构：若未显式 wait 且非显式模式，则自动等待一次；最后注销所有号牌
Selector::~Selector() {
    if (!waited_ && !explicitWait_ && !record_.empty()) wait();
    for (auto const& record : record_) record.event()->waitTokenDel(record.token());
}

// 工厂：创建「任一事件触发即完成」的选择器（类似 Go 的 select 任一分支就绪）
//   标记 explicitWait_，使析构时不会自动 wait()——模式是调用方显式声明的
Selector Selector::any() { Selector selector; selector.explicitWait_ = true; return selector; }  // 显式 Any
// 工厂：创建「所有事件都触发才完成」的选择器
//   注意要同时改 state_->mode_：State 是在构造时按当时的 mode_ 拷贝出来的，
//   只改 this->mode_ 不会影响回调里判断用的那份，必须两处都同步
Selector Selector::all() { Selector selector; selector.mode_ = Mode::All; selector.state_->mode_ = Mode::All; selector.explicitWait_ = true; return selector; }  // 显式 All

// 注册一个事件：分配槽位，挂回调（回调里标记槽位并判断是否完成）
Selector& Selector::on(Ptr<Event> event, SelectorFunc func) {
    const size_t index = state_->triggered_.size();   // 该事件的槽位下标
    state_->triggered_.push_back(false);
    WeakPtr<State> state = state_;                    // 弱引用，避免延长 State 生命周期
    // 在该事件上注册号牌：回调触发时标记槽位 index
    EventWaitToken token = event->waitToken(state_->coroutine_, state_->generation_, [state, index]() {
        if (Ptr<State> locked = state.lock()) locked->triggered(index);
    });
    record_.push_back(SelectorRecord(event, func, token));
    return *this;   // 链式
}

/**
 * @brief 设置整体超时（链式）
 * @param value 从调用 wait() 起算的最长等待时长
 * @return *this，便于链式书写
 *
 * 超时在 wait() 里才真正登记到 Hub 的定时器堆；超时到点会以 Timeout 结局
 * 完成本次等待，wait() 返回 timedOut=true（已触发事件的回调仍会执行）。
 */
Selector& Selector::timeout(const Time& value) { timeout_ = value; hasTimeout_ = true; return *this; }  // 设置超时（链式）

// 开始等待：登记超时（若有），阻塞，唤醒后执行已触发事件的回调并清理号牌
SelectorResult Selector::wait() {
    if (waited_) return {state_->completed_, state_->coroutine_->waitOutcome(state_->generation_) == WaitOutcome::Timeout};  // 重复调用：直接返回上次结果
    waited_ = true;
    if (record_.empty()) return {true, false};        // 未注册任何事件：视为已完成
    if (hasTimeout_) hub()->timeoutIs(timeout_, state_->coroutine_, state_->generation_);  // 登记整体超时
    state_->coroutine_->wait(state_->generation_);    // 阻塞等待
    const bool timedOut = state_->coroutine_->waitOutcome(state_->generation_) == WaitOutcome::Timeout;
    // 唤醒后：对已触发的事件执行其回调，并注销所有号牌
    for (size_t i = 0; i < record_.size(); ++i) {
        if (state_->triggered_[i]) record_[i].func()();
        record_[i].event()->waitTokenDel(record_[i].token());
    }
    return {!timedOut, timedOut};
}

}
