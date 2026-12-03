/**
 * @file SoakSupport.hpp
 * @brief 长期运行测试的内存与不变量采样。
 *
 * 测试自身按固定时间间隔输出 CORO_SOAK_JSON（RSS、调度计数、队列长度），
 * 并在结束时做 RSS 趋势判定；runner 只负责总超时与进程清理。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <psapi.h>

namespace soak {

inline uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline uint64_t rssKb() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                sizeof(counters))) {
        return static_cast<uint64_t>(counters.WorkingSetSize / 1024);
    }
    return 0;
}

inline void emitSample(const char* phase, const char* scenario, long long size,
                       uint64_t elapsedMs, uint64_t work, uint64_t rss,
                       uint64_t ready, uint64_t pending, uint64_t blocked, uint64_t waiting) {
    std::printf("CORO_SOAK_JSON {\"phase\":\"%s\",\"scenario\":\"%s\",\"size\":%lld,"
                "\"elapsedMs\":%llu,\"work\":%llu,\"rssKb\":%llu,"
                "\"ready\":%llu,\"pending\":%llu,\"blocked\":%llu,\"waiting\":%llu}\n",
                phase, scenario, size,
                static_cast<unsigned long long>(elapsedMs),
                static_cast<unsigned long long>(work),
                static_cast<unsigned long long>(rss),
                static_cast<unsigned long long>(ready),
                static_cast<unsigned long long>(pending),
                static_cast<unsigned long long>(blocked),
                static_cast<unsigned long long>(waiting));
    std::fflush(stdout);
}

inline uint64_t median(std::vector<uint64_t> values) {
    if (values.empty()) return 0;
    size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + mid, values.end());
    return values[mid];
}

// 趋势判定：后半段 RSS 中位数相对前半段不得持续增长。
// 允许 max(16 MiB, 首段中位数 10%) 的余量，吸收分配器与 socket 缓冲的正常波动。
inline bool rssTrendOk(std::vector<uint64_t> const& samples, std::string& reason) {
    if (samples.size() < 4) {
        reason = "insufficient samples";
        return true;  // 样本太少，不做趋势判定（由测试时长保证）
    }
    const size_t half = samples.size() / 2;
    std::vector<uint64_t> first(samples.begin(), samples.begin() + half);
    std::vector<uint64_t> last(samples.end() - half, samples.end());
    const uint64_t firstMedian = median(first);
    const uint64_t lastMedian = median(last);
    const uint64_t growth = lastMedian > firstMedian ? lastMedian - firstMedian : 0;
    const uint64_t allowed = (std::max)(uint64_t(16 * 1024), firstMedian / 10);
    if (growth > allowed) {
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "rss trend first=%lluKB last=%lluKB growth=%lluKB allowed=%lluKB samples=%zu",
                      static_cast<unsigned long long>(firstMedian),
                      static_cast<unsigned long long>(lastMedian),
                      static_cast<unsigned long long>(growth),
                      static_cast<unsigned long long>(allowed),
                      samples.size());
        reason = buf;
        return false;
    }
    return true;
}

} // namespace soak
