/**
 * @file Coroutine.Win.inl
 * @brief Windows 平台的协程辅助函数
 *
 * 提供 registerSignalHandlers() 的 Windows 实现。当前为空实现——
 * Windows 下协程栈溢出等异常通过 SEH 机制处理，不需要像 Unix 那样注册信号处理器。
 * 本文件被 Coroutine.cpp 在 _WIN32 下内联包含。
 */

namespace coro {

// Windows 下无需注册信号处理器：
//   栈溢出由 SEH（STATUS_STACK_OVERFLOW）捕获，再由 coro::fault() 处理，
//   因此这里保留空实现只是为了与 Unix 版本（sigaction/sigaltstack）保持同一调用点。
void registerSignalHandlers() {
}

}
