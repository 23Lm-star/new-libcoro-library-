/**
 * @file Error.hpp
 * @brief 系统错误封装类 SystemError 的声明
 *
 * 把操作系统层面的错误码（Windows 的 GetLastError / Unix 的 errno）
 * 连同可读字符串包成一个小对象，方便在协程库各处抛出与传递。
 * 注意：它继承自……啥也不继承，是个独立小体量错误值类型，不可赋值。
 */

#pragma once

#include "coro/Common.hpp"

namespace coro {

class SystemError {
public:
    SystemError(int error);                         // 用指定错误码构造
    SystemError(std::string const& msg) : error_(0), msg_(msg) {}  // 直接用自定义消息构造（错误码置 0）
    SystemError();                                  // 自动取当前系统错误（GetLastError/errno）

    int error() const { return error_; }            // 返回原始错误码
    std::string const& what() const { return msg_; }  // 返回可读错误消息
private:
    void operator=(SystemError const&) {}           // 禁止赋值（成员含 const，本来也无法赋值，这里显式声明）

    int error_;                                     // 系统错误码
    std::string const msg_;                         // 可读错误消息（const，构造后不可变）
};

}
