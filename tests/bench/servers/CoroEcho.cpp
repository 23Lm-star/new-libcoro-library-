/**
 * @file CoroEcho.cpp
 * @brief libcoro 回显服务端（M1 单 Hub / M2 多 Hub）。
 *
 * 每个 Hub 线程独立监听端口；每连接一个 handler 协程：
 * readAll(msgSize) -> writeAll(msgSize) 循环，不做任何计算/日志。
 * 使用产品库 coro，不定义 CORO_TESTING，无观测开销。
 * 协程栈显式 256 KiB（与库头文件默认一致，避免 CMake 的 1 MiB 覆盖）。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <coro/coro.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/BenchUtil.hpp"

using namespace bench;
using namespace coro;

namespace {

std::vector<int> parseCores(const std::string& text) {
    std::vector<int> cores;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t comma = text.find(',', pos);
        std::string part = text.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (!part.empty()) cores.push_back(std::atoi(part.c_str()));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return cores;
}

constexpr uint32_t kStackSize = 262144;
alignas(64) std::atomic<uint64_t> g_laneRequests[64];
std::atomic<int> g_ready{0};
std::atomic<bool> g_failed{false};

struct ReadySync {
    std::mutex m;
    std::condition_variable cv;
    int target = 0;
};

void handler(Ptr<Socket> sock, uint32_t msgSize, int lane) {
    std::vector<char> buf(msgSize);
    for (;;) {
        try {
            sock->readAll(buf.data(), msgSize);
            sock->writeAll(buf.data(), msgSize);
        } catch (...) {
            break;
        }
        g_laneRequests[lane].fetch_add(1, std::memory_order_relaxed);
    }
}

void laneThread(int lane, const std::string& bindHost, int port, uint32_t msgSize,
                int core, ReadySync& sync) {
    if (core >= 0) pinThreadToCore(core);
    try {
        Ptr<Socket> listener(new Socket());
        listener->bind(SocketAddr(bindHost, static_cast<short>(port)));
        listener->listen(4096);

        start([listener, msgSize, lane] {
            for (;;) {
                try {
                    Ptr<Socket> client = listener->accept();
                    BOOL nodelay = TRUE;
                    client->setsockopt(IPPROTO_TCP, TCP_NODELAY,
                                       static_cast<int>(nodelay));
                    start([client, msgSize, lane] { handler(client, msgSize, lane); },
                          kStackSize);
                } catch (...) {
                    // 监听套接字被关闭/进程退出路径
                    break;
                }
            }
        });

        {
            std::lock_guard<std::mutex> lk(sync.m);
            ++g_ready;
        }
        sync.cv.notify_all();
        run();
    } catch (std::exception const& e) {
        std::fprintf(stderr, "lane %d failed: %s\n", lane, e.what());
        g_failed = true;
        sync.cv.notify_all();
    }
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "CoroEcho --port 9001 --threads 1 --msg-size 1024\n"
            "         --cores 2,3 --duration 14 --high-priority\n");
        return 0;
    }

    int basePort = static_cast<int>(args.getInt("port", 9001));
    int threads = static_cast<int>(args.getInt("threads", 1));
    uint32_t msgSize = static_cast<uint32_t>(args.getInt("msg-size", 1024));
    std::vector<int> cores = parseCores(args.get("cores", ""));
    double durationS = std::atof(args.get("duration", "14").c_str());
    std::string bindHost = args.get("bind", "0.0.0.0");
    if (args.has("high-priority")) setHighPriority();
    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;

    ReadySync sync;
    sync.target = threads;
    std::vector<std::thread> lanes;
    for (int i = 0; i < threads; ++i) {
        int laneCore = cores.empty() ? -1 : cores[static_cast<size_t>(i) % cores.size()];
        lanes.emplace_back(laneThread, i, std::cref(bindHost), basePort + i,
                           msgSize, laneCore, std::ref(sync));
    }

    {
        std::unique_lock<std::mutex> lk(sync.m);
        sync.cv.wait_for(lk, std::chrono::seconds(10), [&] { return int(g_ready) == threads; });
    }
    if (g_failed || int(g_ready) != threads) {
        std::fprintf(stderr, "server failed to become ready\n");
        std::_Exit(2);
    }

    char ready[2048];
    int n = std::snprintf(ready, sizeof(ready), "READY");
    for (int i = 0; i < threads && n > 0 && n < int(sizeof(ready)) - 16; ++i) {
        n += std::snprintf(ready + n, sizeof(ready) - n, " %d", basePort + i);
    }
    std::fprintf(stdout, "%s\n", ready);
    std::fflush(stdout);

    const double cpuStart = processCpuMs();
    std::this_thread::sleep_for(std::chrono::duration<double>(durationS));
    const double cpuMs = processCpuMs() - cpuStart;

    uint64_t requests = 0;
    for (int i = 0; i < threads; ++i) {
        requests += g_laneRequests[i].load(std::memory_order_relaxed);
    }
    char json[512];
    std::snprintf(json, sizeof(json),
        "{\"kind\":\"server\",\"model\":\"coro\",\"hubs\":%d,\"msgSize\":%u,"
        "\"durationS\":%.1f,\"requests\":%llu,\"qps\":%.1f,\"serverCpuMs\":%.1f,"
        "\"stackBytes\":%u}",
        threads, msgSize, durationS,
        static_cast<unsigned long long>(requests),
        durationS > 0 ? double(requests) / durationS : 0.0, cpuMs, kStackSize);
    printJsonLine("SERVER_JSON", json);
    std::fflush(nullptr);
    std::_Exit(0);
}
