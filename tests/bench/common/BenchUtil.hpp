/**
 * @file BenchUtil.hpp
 * @brief 基准程序共用的参数解析、绑核、时间与统计工具。
 */
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "Protocol.hpp"

namespace bench {

struct Args {
    std::unordered_map<std::string, std::string> kv;

    bool has(const std::string& k) const { return kv.count(k) != 0; }
    std::string get(const std::string& k, const std::string& d) const {
        auto it = kv.find(k);
        return it == kv.end() ? d : it->second;
    }
    long long getInt(const std::string& k, long long d) const {
        auto it = kv.find(k);
        return it == kv.end() ? d : std::atoll(it->second.c_str());
    }
};

inline Args parseArgs(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string key = argv[i];
        if (key.rfind("--", 0) != 0) continue;
        key = key.substr(2);
        if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
            a.kv[key] = argv[++i];
        } else {
            a.kv[key] = "1";
        }
    }
    return a;
}

// 把当前线程绑定到指定逻辑核；core < 0 表示不绑定。
inline bool pinThreadToCore(int core) {
    if (core < 0) return true;
    DWORD_PTR mask = (DWORD_PTR(1) << core);
    return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
}

// 整个进程绑定到核集合（0x... 位图）；<=0 表示不绑定。
inline bool pinProcessToMask(unsigned long long mask) {
    if (mask == 0) return true;
    return SetProcessAffinityMask(GetCurrentProcess(),
                                  static_cast<DWORD_PTR>(mask)) != 0;
}

inline void setHighPriority() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
}

// 进程 CPU 时间（用户+内核），毫秒。
inline double processCpuMs() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0.0;
    ULARGE_INTEGER ku, uu;
    ku.LowPart = k.dwLowDateTime; ku.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime; uu.HighPart = u.dwHighDateTime;
    return double(ku.QuadPart + uu.QuadPart) / 10000.0;
}

inline int logicalCores() {
    return static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
}

// RTT 样本（微秒）。容量按目标 QPS × 窗口预留，超出则按 1/16 抽样。
class RttSamples {
public:
    explicit RttSamples(size_t reserve = 1 << 20) { v_.reserve(reserve); }
    void add(uint64_t ns) {
        if (v_.size() < v_.capacity()) {
            v_.push_back(static_cast<uint32_t>(ns / 1000));
        } else {
            // 容量打满后抽样，避免内存把被测进程压垮
            if ((mask_++ & 15) == 0) v_.push_back(static_cast<uint32_t>(ns / 1000));
            else sampledAway_++;
        }
    }
    size_t size() const { return v_.size(); }
    uint64_t sampledAway() const { return sampledAway_; }
    std::vector<uint32_t>& raw() { return v_; }
    void merge(RttSamples& o) {
        v_.insert(v_.end(), o.v_.begin(), o.v_.end());
        sampledAway_ += o.sampledAway_;
    }
    uint32_t pct(double p) const {
        if (v_.empty()) return 0;
        std::vector<uint32_t> s = v_;
        size_t idx = static_cast<size_t>(p * double(s.size() - 1));
        std::nth_element(s.begin(), s.begin() + idx, s.end());
        return s[idx];
    }
    uint32_t maxValue() const {
        return v_.empty() ? 0 : *std::max_element(v_.begin(), v_.end());
    }
private:
    std::vector<uint32_t> v_;
    uint64_t mask_ = 0;
    uint64_t sampledAway_ = 0;
};

inline void printJsonLine(const char* prefix, const std::string& json) {
    std::fprintf(stdout, "%s %s\n", prefix, json.c_str());
    std::fflush(stdout);
}

inline void wsaInit() {
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d) != 0) {
        std::fprintf(stderr, "WSAStartup failed\n");
        std::exit(2);
    }
}

} // namespace bench
