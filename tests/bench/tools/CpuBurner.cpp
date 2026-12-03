/**
 * @file CpuBurner.cpp
 * @brief 可配置的外部 CPU 争用工具。
 *
 * 启动 N 个自旋线程并可选绑核，持续计算直到 --duration 到期。
 * 用途：由统一 runner 在性能/压力用例前作为后台进程启动，测量外部 CPU
 * 竞争下的吞吐退化、尾延迟与服务比变化，而不是只报告无争用的绝对值。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "../common/BenchUtil.hpp"

using namespace bench;

namespace {

std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_iterations{0};

void burnLoop(int core) {
    if (core >= 0) pinThreadToCore(core);
    uint64_t x = 0x9e3779b97f4a7c15ULL ^ uint64_t(core + 1);
    uint64_t iterations = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        for (int k = 0; k < 10000; ++k) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            x += 0x2545f4914f6cdd1dULL;
        }
        iterations += 10000;
    }
    g_iterations.fetch_add(iterations, std::memory_order_relaxed);
}

std::vector<int> parseCores(const std::string& text) {
    std::vector<int> cores;
    size_t start = 0;
    while (start <= text.size() && !text.empty()) {
        size_t comma = text.find(',', start);
        std::string token = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!token.empty()) cores.push_back(std::atoi(token.c_str()));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return cores;
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "CpuBurner --threads 4 [--cores 0,2,4,6] --duration 20 [--high-priority]\n");
        return 0;
    }

    int threads = static_cast<int>(args.getInt("threads", 1));
    double durationS = std::atof(args.get("duration", "10").c_str());
    std::vector<int> cores = parseCores(args.get("cores", ""));
    if (args.has("high-priority")) setHighPriority();

    std::vector<std::thread> workers;
    for (int i = 0; i < threads; ++i) {
        int core = cores.empty() ? -1 : cores[size_t(i) % cores.size()];
        workers.emplace_back(burnLoop, core);
    }
    std::this_thread::sleep_for(std::chrono::duration<double>(durationS));
    g_stop.store(true, std::memory_order_relaxed);
    for (auto& worker : workers) worker.join();

    char json[256];
    std::snprintf(json, sizeof(json),
        "{\"kind\":\"cpu-burner\",\"threads\":%d,\"durationS\":%.1f,\"iterations\":%llu}",
        threads, durationS, static_cast<unsigned long long>(g_iterations.load()));
    printJsonLine("CPUBURN_JSON", json);
    return 0;
}
