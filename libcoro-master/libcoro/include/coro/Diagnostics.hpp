/**
 * @file Diagnostics.hpp
 * @brief 运行时违规诊断通道：Debug/Release 行为一致的错误上报与计数
 *
 * 替代 assert 承担「状态转移非法、内部不变量破坏」等检测点的上报职责。
 * 默认 handler 只向 stderr 打印一行结构化文本并累加计数，不抛异常、不终止进程；
 * 调用方可通过 setViolationHandler 安装自定义处理（测试用于断言违规被观测到）。
 * 正常路径不产生任何开销，只有检测点失败时才构造 ViolationInfo。
 */

#pragma once

#include "coro/Common.hpp"

namespace coro {

// 违规类别：决定调用方应如何理解该问题
enum class ViolationKind {
    StateTransition,   // 非法状态转移
    DeadCoroutine,     // 对已退出协程执行派发/唤醒
    SelfJoin,          // 协程 join 自己
    SchedulerContext,  // 在错误上下文调用调度器
    WaitGeneration,    // 等待代际号不匹配（过期唤醒）
    Resource,          // 栈/资源申请失败
    InternalInvariant, // 内部不变量被破坏
    Contract,          // 调用方违反接口契约
};

// 一次违规的描述：全部为静态字符串或编译期字面量，不持有所有权
struct ViolationInfo {
    ViolationKind kind;
    char const* operation; // 发生违规的操作名
    char const* expected;  // 期望的状态/前提
    char const* actual;    // 实际观测到的状态
    char const* file;      // 触发位置（源文件）
    int line;              // 触发位置（行号）
};

// 违规处理回调；默认实现打印到 stderr 并计数
using ViolationHandler = std::function<void(ViolationInfo const&)>;

// 安装违规处理回调（空回调恢复默认行为）
void setViolationHandler(ViolationHandler handler);

// 累计违规次数（进程级，原子递增）
uint64_t violationCount();

// 上报一次违规；由检测点在失败分支调用
void reportViolation(ViolationInfo const& info);

// 调用方违反接口契约时抛出的异常（继承 std::logic_error）
class ContractViolation : public std::logic_error {
public:
    explicit ContractViolation(std::string const& what) : std::logic_error(what) {}
};

}

// 检测点便捷宏：自动携带当前文件与行号
#define CORO_VIOLATION(kind, operation, expected, actual) \
    ::coro::reportViolation(::coro::ViolationInfo{(kind), (operation), (expected), (actual), __FILE__, __LINE__})
