/**
 * @file ThreadPerConnEcho.cpp
 * @brief 线程每连接阻塞 socket 回显服务端（M5）。
 *
 * 经典多线程模型：accept 后为该连接创建一个 OS 线程，阻塞 recv 满 msgSize
 * 后阻塞 send 回显。用于回答“相比普通多线程模型快多少”。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "../common/BenchUtil.hpp"

using namespace bench;

namespace {

std::atomic<uint64_t> g_requests{0};
std::atomic<bool> g_stop{false};
std::atomic<int> g_peakThreads{0};
std::atomic<int> g_liveThreads{0};

bool recvAll(SOCKET s, char* buf, uint32_t size) {
    uint32_t off = 0;
    while (off < size) {
        int n = ::recv(s, buf + off, static_cast<int>(size - off), 0);
        if (n <= 0) return false;
        off += static_cast<uint32_t>(n);
    }
    return true;
}

bool sendAll(SOCKET s, const char* buf, uint32_t size) {
    uint32_t off = 0;
    while (off < size) {
        int n = ::send(s, buf + off, static_cast<int>(size - off), 0);
        if (n <= 0) return false;
        off += static_cast<uint32_t>(n);
    }
    return true;
}

void connThread(SOCKET s, uint32_t msgSize) {
    int live = g_liveThreads.fetch_add(1) + 1;
    int peak = g_peakThreads.load();
    while (live > peak && !g_peakThreads.compare_exchange_weak(peak, live)) {}
    std::vector<char> buf(msgSize);
    for (;;) {
        if (!recvAll(s, buf.data(), msgSize)) break;
        if (!sendAll(s, buf.data(), msgSize)) break;
        g_requests.fetch_add(1, std::memory_order_relaxed);
    }
    ::shutdown(s, SD_BOTH);
    ::closesocket(s);
    g_liveThreads.fetch_sub(1);
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "ThreadPerConnEcho --port 9001 --msg-size 1024\n"
            "                  --duration 14 --high-priority\n");
        return 0;
    }
    wsaInit();

    int port = static_cast<int>(args.getInt("port", 9001));
    uint32_t msgSize = static_cast<uint32_t>(args.getInt("msg-size", 1024));
    double durationS = std::atof(args.get("duration", "14").c_str());
    if (args.has("high-priority")) setHighPriority();

    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<u_short>(port));
    if (listener == INVALID_SOCKET ||
        ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 4096) != 0) {
        std::fprintf(stderr, "listen %d failed\n", port);
        return 2;
    }

    std::fprintf(stdout, "READY %d\n", port);
    std::fflush(stdout);

    const double cpuStart = processCpuMs();
    std::thread watchdog([durationS, port, msgSize, cpuStart] {
        std::this_thread::sleep_for(std::chrono::duration<double>(durationS));
        g_stop = true;
        const double cpuMs = processCpuMs() - cpuStart;
        uint64_t requests = g_requests.load(std::memory_order_relaxed);
        char json[512];
        std::snprintf(json, sizeof(json),
            "{\"kind\":\"server\",\"model\":\"thread-per-conn\",\"msgSize\":%u,"
            "\"durationS\":%.1f,\"requests\":%llu,\"qps\":%.1f,\"serverCpuMs\":%.1f,"
            "\"peakThreads\":%d}",
            msgSize, durationS, static_cast<unsigned long long>(requests),
            durationS > 0 ? double(requests) / durationS : 0.0, cpuMs,
            g_peakThreads.load());
        printJsonLine("SERVER_JSON", json);
        std::fflush(nullptr);
        std::_Exit(0);
    });

    for (;;) {
        SOCKET s = ::accept(listener, nullptr, nullptr);
        if (s == INVALID_SOCKET) {
            if (g_stop) break;
            continue;
        }
        BOOL nodelay = TRUE;
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        try {
            std::thread(connThread, s, msgSize).detach();
        } catch (...) {
            ::closesocket(s);
        }
    }
    watchdog.join();
    return 0;
}
