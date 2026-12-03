/**
 * @file Coroutine.Unix.inl
 * @brief Unix 平台的协程辅助函数
 *
 * 提供 registerSignalHandlers() 的 Unix 实现。当前为空实现——
 * 预留给将来用 SIGSEGV/SIGBUS 等信号做协程栈溢出检测与保护。
 * 本文件被 Coroutine.cpp 在非 _WIN32 下内联包含。
 */

namespace coro {

void registerSignalHandlers() {
}

}
