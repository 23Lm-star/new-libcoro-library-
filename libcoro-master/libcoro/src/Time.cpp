/**
 * @file Time.cpp
 * @brief Time 类的跨平台实现
 *
 * 主要实现 now()：Windows 下用 QueryPerformanceCounter/Frequency 取高精度计数，
 * 经 fromQpc() 先除后乘换算成微秒（避免 1e6×计数 在长时间运行下溢出）；
 * Unix 下用 gettimeofday 取秒+微秒拼成 Time。
 * 另外在非 Windows 平台实现 timespec() 转换，方便喂给 kevent 的超时参数。
 */

#include "coro/Common.hpp"
#include "coro/Time.hpp"

namespace coro {

/**
 * @brief 取当前时间点（高精度）
 * @return 以微秒计数表示的当前时间点 Time
 *
 * 平台差异：
 *   - Windows：QueryPerformanceCounter 取计数 + QueryPerformanceFrequency 取频率，
 *     交给 fromQpc() 换算成微秒（单调递增、不受系统时间调整影响）；
 *   - Unix：gettimeofday 取秒 + 微秒相加（受系统时间调整影响，非单调）。
 * 注意：超时判断用的是「两点的差值」，因此只要求同一平台上换算一致，
 * 不要求与墙上时钟绝对对齐。
 */
Time Time::now() {
#ifdef _WIN32
    // Windows：用高精度性能计数器（QPC）换算微秒。QPC 频率固定，精度通常优于微秒。
    LARGE_INTEGER count{0};
    QueryPerformanceCounter(&count);        // 取当前计数器值
    LARGE_INTEGER freq{0};
    QueryPerformanceFrequency(&freq);       // 取计数器频率（每秒滴答数）
    return Time::fromQpc(count.QuadPart, freq.QuadPart);  // 计数换算委托给 fromQpc
#else
    // Unix：gettimeofday 给出秒与微秒，两者相加即得到当前时间点。
    struct timeval ts{0};
    gettimeofday(&ts, 0);
    return Time::sec(ts.tv_sec)+Time::microsec(ts.tv_usec);
#endif
}

#ifdef _WIN32
// 把 QPC 计数换算为微秒：先除得到整秒，余数（<频率，不超过约 3.3e9）再乘 1e6 除回，
// 全程不超出 int64 范围。旧实现 1e6*计数 在计数 > 9.22e12 时溢出（10MHz 频率下约 10.7 天）。
Time Time::fromQpc(int64_t ticks, int64_t frequency) {
    int64_t secs = ticks / frequency;
    int64_t rem = ticks % frequency;
    return Time::sec((double)secs) + Time::microsec(rem * 1000000 / frequency);
}
#endif

#ifndef _WIN32
// 把内部微秒值拆成 timespec 的秒 + 纳秒，供 kevent 等系统调用使用
struct timespec Time::timespec() const {
    struct timespec out{0};
    out.tv_sec = microsec_/1000000;              // 整秒部分
    out.tv_nsec = (microsec_%1000000)*1000;      // 剩余微秒转成纳秒
    return out;
}
#endif

}
