/**
 * @file Selector.hpp
 * @brief 多路事件选择器 Selector 的声明
 *
 * Selector 允许一个协程同时等待多个 Event，支持两种模式：
 *   - Any：任一事件触发即完成（类似 Go 的 select）；
 *   - All：所有事件都触发才完成。
 * 用链式 API 注册：Selector::any().on(ev1, fn1).on(ev2, fn2).timeout(t).wait()。
 * 内部复用 Event 的 waitToken 机制，给每个事件挂一个回调，回调被触发时
 * 标记对应槽位并按模式判断是否完成等待。
 */


#pragma once

#include "coro/Common.hpp"
#include "coro/Event.hpp"

namespace coro {

typedef std::function<void()> SelectorFunc;   // 事件触发时执行的回调
struct SelectorResult { bool completed; bool timedOut; };  // 等待结果：是否完成、是否超时

// 一条选择器注册记录：绑定一个事件、一个回调、一个号牌
class SelectorRecord {
public:
    // 构造一条注册记录
    //   参数 event : 被监听的事件（共享持有，保证等待期间事件不被销毁）
    //   参数 func  : 该事件触发时要执行的回调（可为空，表示只关心「触发了」）
    //   参数 token : 在该事件上注册到的号牌，selector 结束时用它精确注销
    SelectorRecord(Ptr<Event> event, SelectorFunc func, EventWaitToken token);

    Ptr<Event> event() const { return event_; }        // 取被监听的事件
    SelectorFunc func() const { return func_; }         // 取该事件对应的回调
    EventWaitToken token() const { return token_; }     // 取注销时用的号牌

private:
    Ptr<Event> event_;        // 被监听的事件
    SelectorFunc func_;       // 该事件触发时要执行的回调
    EventWaitToken token_;    // 在该事件上注册的号牌（用于结束时注销）
};

class Selector {
public:
    enum class Mode { Any, All };   // Any=任一触发即完成；All=全部触发才完成
    Selector();                                         // 构造：默认 Any 模式、无超时、未等待
    ~Selector();                                        // 析构：若还没 wait() 过，会把已注册的号牌全部注销，避免事件表里残留失效记录
    static Selector any();                              // 创建“任一触发”模式的选择器
    static Selector all();                              // 创建“全部触发”模式的选择器
    Selector& on(Ptr<Event> event, SelectorFunc func);  // 注册一个事件与其回调（链式）
    Selector& timeout(const Time& value);               // 设置整体超时（链式）
    SelectorResult wait();                              // 开始等待，返回结果；超时返回 {false,true}

private:
    std::vector<SelectorRecord> record_;   // 已注册的事件记录列表
    struct State;                          // 内部状态（在 .cpp 中定义），持有协程、代际、模式、触发位图
    Ptr<State> state_;                     // 等待期间共享的内部状态（首次 wait() 时创建，含触发计数与代际号）
    Mode mode_;                            // 当前模式
    bool explicitWait_;                    // 是否显式声明模式（any/all）——影响析构时是否自动等待
    bool waited_;                          // 是否已调用过 wait()
    bool hasTimeout_;                      // 是否设置了超时
    Time timeout_;                         // 超时时长
};


}
