/**
 * @file SingleConnEcho.cpp
 * @brief 单线程、单连接、串行请求-响应回显基线（b0）。
 *
 * 一次只服务一个连接：accept 后在该线程内阻塞 recv 满 msgSize，再阻塞 send。
 * 用于回答最朴素模型的上限，是 coro / IOCP / thread-per-conn 的绝对下界参照。
 * 一个连接关闭后才 accept 下一个，不创建任何额外线程。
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

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "SingleConnEcho --port 9001 --msg-size 1024 --duration 14 [--high-priority]\n");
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
        ::listen(listener, 64) != 0) {
        std::fprintf(stderr, "listen %d failed\n", port);
        return 2;
    }

    std::fprintf(stdout, "READY %d\n", port);
    std::fflush(stdout);

    const double cpuStart = processCpuMs();
    std::thread watchdog([durationS, port, msgSize, cpuStart] {
        std::this_thread::sleep_for(std::chrono::duration<double>(durationS));
        const double cpuMs = processCpuMs() - cpuStart;
        uint64_t requests = g_requests.load(std::memory_order_relaxed);
        char json[512];
        std::snprintf(json, sizeof(json),
            "{\"kind\":\"server\",\"model\":\"single-conn-sequential\",\"msgSize\":%u,"
            "\"durationS\":%.1f,\"requests\":%llu,\"qps\":%.1f,\"serverCpuMs\":%.1f,"
            "\"peakThreads\":1}",
            msgSize, durationS, static_cast<unsigned long long>(requests),
            durationS > 0 ? double(requests) / durationS : 0.0, cpuMs);
        printJsonLine("SERVER_JSON", json);
        std::fflush(nullptr);
        std::_Exit(0);
    });
    watchdog.detach();

    std::vector<char> buf(msgSize);
    for (;;) {
        SOCKET s = ::accept(listener, nullptr, nullptr);
        if (s == INVALID_SOCKET) break;
        BOOL nodelay = TRUE;
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        while (recvAll(s, buf.data(), msgSize)) {
            if (!sendAll(s, buf.data(), msgSize)) break;
            g_requests.fetch_add(1, std::memory_order_relaxed);
        }
        ::shutdown(s, SD_BOTH);
        ::closesocket(s);
    }
    return 0;
}
