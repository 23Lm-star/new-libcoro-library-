/**
 * @file IocpCallbackEcho.cpp
 * @brief 原生 IOCP 完成回调回显服务端（M3 单线程 / M4 共享端口多 worker）。
 *
 * 每连接一个状态机：WSARecv 完成 -> WSASend -> WSASend 完成 -> WSARecv。
 * 完成收割使用 GetQueuedCompletionStatusEx 一次最多 64 个，与 libcoro 的
 * kMaxReapPerPoll 对齐，使 libcoro 与原生回调的差值主要来自协程运行时。
 * 不链接 libcoro。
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

struct Conn;

struct Op {
    OVERLAPPED ov{};
    Conn* conn = nullptr;
    int isRecv = 0;
};

struct Conn {
    SOCKET s = INVALID_SOCKET;
    std::vector<char> buf;
    uint32_t msgSize = 0;
    Op recvOp;
    Op sendOp;
};

HANDLE g_iocp = nullptr;
std::atomic<uint64_t> g_requests{0};
std::atomic<bool> g_stop{false};

bool postRecv(Conn* c) {
    WSABUF b{static_cast<ULONG>(c->msgSize), c->buf.data()};
    DWORD flags = 0, got = 0;
    int rc = ::WSARecv(c->s, &b, 1, &got, &flags, &c->recvOp.ov, nullptr);
    return rc == 0 || WSAGetLastError() == WSA_IO_PENDING;
}

bool postSend(Conn* c) {
    WSABUF b{static_cast<ULONG>(c->msgSize), c->buf.data()};
    DWORD sent = 0;
    int rc = ::WSASend(c->s, &b, 1, &sent, 0, &c->sendOp.ov, nullptr);
    return rc == 0 || WSAGetLastError() == WSA_IO_PENDING;
}

void closeConn(Conn* c) {
    if (c->s != INVALID_SOCKET) {
        ::closesocket(c->s);
        c->s = INVALID_SOCKET;
    }
    delete c;
}

bool createListener(int port, SOCKET& out) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<u_short>(port));
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(s, 4096) != 0) {
        ::closesocket(s);
        return false;
    }
    out = s;
    return true;
}

void acceptLoop(SOCKET listener, uint32_t msgSize) {
    for (;;) {
        SOCKET s = ::accept(listener, nullptr, nullptr);
        if (s == INVALID_SOCKET) {
            if (g_stop) return;
            continue;
        }
        BOOL nodelay = TRUE;
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        Conn* c = new Conn();
        c->s = s;
        c->msgSize = msgSize;
        c->buf.resize(msgSize);
        c->recvOp.conn = c;
        c->recvOp.isRecv = 1;
        c->sendOp.conn = c;
        c->sendOp.isRecv = 0;
        if (!::CreateIoCompletionPort(reinterpret_cast<HANDLE>(s), g_iocp,
                                      reinterpret_cast<ULONG_PTR>(c), 0)) {
            closeConn(c);
            continue;
        }
        if (!postRecv(c)) closeConn(c);
    }
}

void workerLoop() {
    OVERLAPPED_ENTRY entries[64];
    while (!g_stop) {
        DWORD n = 0;
        BOOL ok = ::GetQueuedCompletionStatusEx(g_iocp, entries, 64, &n, 100, FALSE);
        if (!ok) continue;
        for (DWORD i = 0; i < n; ++i) {
            Op* op = reinterpret_cast<Op*>(entries[i].lpOverlapped);
            if (!op) continue;
            Conn* c = op->conn;
            bool good = entries[i].Internal == 0 &&
                        entries[i].dwNumberOfBytesTransferred == c->msgSize;
            if (!good) {
                closeConn(c);
                continue;
            }
            if (op->isRecv) {
                if (!postSend(c)) {
                    closeConn(c);
                }
            } else {
                g_requests.fetch_add(1, std::memory_order_relaxed);
                if (!postRecv(c)) closeConn(c);
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "IocpCallbackEcho --port 9001 --threads 1 --msg-size 1024\n"
            "                 --cores 2,3 --duration 14 --high-priority\n");
        return 0;
    }
    wsaInit();

    int port = static_cast<int>(args.getInt("port", 9001));
    int threads = static_cast<int>(args.getInt("threads", 1));
    uint32_t msgSize = static_cast<uint32_t>(args.getInt("msg-size", 1024));
    std::vector<int> cores = parseCores(args.get("cores", ""));
    double durationS = std::atof(args.get("duration", "14").c_str());
    if (args.has("high-priority")) setHighPriority();
    if (threads < 1) threads = 1;

    g_iocp = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    if (!g_iocp) {
        std::fprintf(stderr, "CreateIoCompletionPort failed\n");
        return 2;
    }

    SOCKET listener = INVALID_SOCKET;
    if (!createListener(port, listener)) {
        std::fprintf(stderr, "listen %d failed\n", port);
        return 2;
    }

    std::thread acceptThread(acceptLoop, listener, msgSize);
    std::vector<std::thread> workers;
    for (int i = 0; i < threads; ++i) {
        int laneCore = cores.empty() ? -1 : cores[static_cast<size_t>(i) % cores.size()];
        workers.emplace_back([laneCore] {
            pinThreadToCore(laneCore);
            workerLoop();
        });
    }

    std::fprintf(stdout, "READY %d\n", port);
    std::fflush(stdout);

    const double cpuStart = processCpuMs();
    std::this_thread::sleep_for(std::chrono::duration<double>(durationS));
    const double cpuMs = processCpuMs() - cpuStart;

    g_stop = true;
    uint64_t requests = g_requests.load(std::memory_order_relaxed);
    char json[512];
    std::snprintf(json, sizeof(json),
        "{\"kind\":\"server\",\"model\":\"iocp-callback\",\"threads\":%d,\"msgSize\":%u,"
        "\"durationS\":%.1f,\"requests\":%llu,\"qps\":%.1f,\"serverCpuMs\":%.1f,"
        "\"reapBatch\":64}",
        threads, msgSize, durationS,
        static_cast<unsigned long long>(requests),
        durationS > 0 ? double(requests) / durationS : 0.0, cpuMs);
    printJsonLine("SERVER_JSON", json);
    std::fflush(nullptr);
    std::_Exit(0);
}
