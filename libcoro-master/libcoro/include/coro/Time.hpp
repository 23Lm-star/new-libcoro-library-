/**
 * @file Time.hpp
 * @brief 时间表示类 Time 的声明
 *
 * Time 内部以“微秒”为基本单位存储一个时间点或时间长度，并提供
 * 秒/毫秒/微秒三种静态工厂构造、比较运算与加减运算。
 * now() 跨平台获取当前高精度时间（Windows 用 QPC，Unix 用 gettimeofday）。
 * 在 Unix 下还提供到 timespec 的转换，方便传给 kevent 等系统调用。
 */


#pragma once

#include "coro/Common.hpp"

namespace coro {

class Time {
public:
    Time() : Time(0) {}                                              // 默认构造：0 微秒（即时间原点）
    static Time sec(double sec) { return Time((int64_t)(sec*1000000)); }       // 由“秒（可带小数）”构造
    static Time millisec(int64_t ms) { return Time(ms*1000); }                 // 由“毫秒”构造
    static Time microsec(int64_t us) { return Time(us); }                      // 由“微秒”构造
    static Time now();                                              // 获取当前时间点（高精度）
#ifdef _WIN32
    static Time fromQpc(int64_t ticks, int64_t frequency);          // QPC 计数换算微秒（先除后乘防溢出），now() 内部调用
#endif

    // 一组比较运算符，全部基于内部微秒值比较
    bool operator<(Time const& rhs) const { return microsec_ < rhs.microsec_; }
    bool operator>(Time const& rhs) const { return microsec_ > rhs.microsec_; }
    bool operator==(Time const& rhs) const { return microsec_ == rhs.microsec_; }
    bool operator<=(Time const& rhs) const { return !operator>(rhs); }
    bool operator>=(Time const& rhs) const { return !operator<(rhs); }
    bool operator!=(Time const& rhs) const { return !operator==(rhs); }

    // 加减运算，结果仍是 Time（可表示时间段或时间点）
    Time operator-(Time const& rhs) const { return Time(microsec_ - rhs.microsec_); }
    Time operator+(Time const& rhs) const { return Time(microsec_ + rhs.microsec_); }
    Time& operator+=(Time const& rhs) { microsec_ += rhs.microsec_; return *this; }
    Time& operator-=(Time const& rhs) { microsec_ -= rhs.microsec_; return *this; }

#ifndef _WIN32
    struct timespec timespec() const;   // 转成 timespec，供 Unix 系统 API（如 kevent 超时）使用
#endif
    int64_t millisec() const { return microsec_/1000; }    // 取毫秒整数部分
    int64_t microsec() const { return microsec_; }         // 取微秒值
    double sec() const { return (double)microsec_/1000000.; }  // 转成秒（浮点）
private:
    Time(int64_t microsec) : microsec_(microsec) {}        // 私有构造：直接用微秒值初始化
    int64_t microsec_;                                     // 内部存储：微秒
};

}
