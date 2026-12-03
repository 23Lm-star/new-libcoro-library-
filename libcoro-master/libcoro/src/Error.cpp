/**
 * @file Error.cpp
 * @brief SystemError 的跨平台实现
 *
 * 负责把系统错误码翻译成可读字符串：Windows 用 FormatMessageA 从系统获取描述，
 * Unix 用 strerror。无参构造会自动取当前系统错误（GetLastError / errno）。
 */

#include "coro/Common.hpp"
#include "coro/Error.hpp"

namespace coro {

#ifdef _WIN32
// 把 Windows 错误码通过 FormatMessage 转成本地化可读字符串
std::string winErrorMsg(DWORD error) {
    std::string buffer(1024,'0');
    LPSTR buf = (LPSTR)buffer.c_str();
    DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM;           // 从系统消息表查找
    DWORD len = FormatMessageA(flags, 0, error, 0, buf, (DWORD)buffer.size(), 0);
    buffer.resize(len);                                 // 按实际长度截断
    return buffer;
}
#endif

// 无参构造：自动取当前线程最近的系统错误码
SystemError::SystemError() :
#ifdef _WIN32
    SystemError(GetLastError()) {                       // Windows：取 GetLastError()
#else
    SystemError(errno) {                                // Unix：取 errno
#endif

}

// 按指定错误码构造，并立即翻译成可读消息
SystemError::SystemError(int error) :
#ifdef _WIN32
    error_(error),
    msg_(winErrorMsg(error_)) {                         // Windows：用 winErrorMsg 翻译
#else
    error_(error),
    msg_(strerror(error)) {                             // Unix：用 strerror 翻译

#endif
}

}
