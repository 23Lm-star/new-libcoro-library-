/**
 * @file LoadGen.cpp
 * @brief 原生 IOCP 压测客户端（不链接 libcoro）。
 *
 * 每线程独立 IOCP，连接集合固定；closed-loop pipeline=1：
 * WSASend -> 完成 -> WSARecv -> 完成 -> 记录 RTT -> 再 WSASend。
 * 负载窗口外的请求只驱动连接、不计数。服务端与客户端必须分进程。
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
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/BenchUtil.hpp"

using namespace bench;

namespace {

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
    uint64_t seq = 0;
    bool broken = false;
    Op recvOp;
    Op sendOp;
};

struct LaneResult {
    uint64_t requests = 0;
    uint64_t errors = 0;
    uint64_t gqcsCalls = 0;
    uint64_t gqcsEntries = 0;
    uint64_t inlineSend = 0;
    uint64_t inlineRecv = 0;
    RttSamples rtt;
};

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

std::vector<int> parsePorts(const std::string& text) {
    std::vector<int> ports;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t comma = text.find(',', pos);
        std::string part = text.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (!part.empty()) ports.push_back(std::atoi(part.c_str()));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    if (ports.empty()) ports.push_back(9001);
    return ports;
}

SOCKET connectTo(const std::string& host, int port, uint32_t msgSize, Conn& conn) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    BOOL nodelay = TRUE;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        ::closesocket(s);
        return INVALID_SOCKET;
    }
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(s);
        return INVALID_SOCKET;
    }
    conn.buf.resize(msgSize);
    conn.msgSize = msgSize;
    conn.seq = 0;
    conn.recvOp.conn = &conn;
    conn.recvOp.isRecv = 1;
    conn.sendOp.conn = &conn;
    conn.sendOp.isRecv = 0;
    return s;
}

bool postSend(Conn& c, LaneResult* r) {
    fillMessage(c.buf.data(), c.msgSize, ++c.seq, nowNs());
    WSABUF b{static_cast<ULONG>(c.msgSize), c.buf.data()};
    DWORD sent = 0;
    int rc = ::WSASend(c.s, &b, 1, &sent, 0, &c.sendOp.ov, nullptr);
    if (rc == 0 && r) ++r->inlineSend;
    return rc == 0 || WSAGetLastError() == WSA_IO_PENDING;
}

bool postRecv(Conn& c, LaneResult* r) {
    WSABUF b{static_cast<ULONG>(c.msgSize), c.buf.data()};
    DWORD flags = 0, got = 0;
    int rc = ::WSARecv(c.s, &b, 1, &got, &flags, &c.recvOp.ov, nullptr);
    if (rc == 0 && r) ++r->inlineRecv;
    return rc == 0 || WSAGetLastError() == WSA_IO_PENDING;
}


void runLane(const std::string& host, const std::vector<int>& ports, int conns,
             uint32_t msgSize, uint64_t warmupNs, uint64_t windowNs,
             int core, LaneResult& result) {
    pinThreadToCore(core);
    HANDLE iocp = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    if (!iocp) {
        result.errors++;
        return;
    }

    std::vector<Conn> connList(static_cast<size_t>(conns));
    for (int i = 0; i < conns; ++i) {
        Conn& c = connList[static_cast<size_t>(i)];
        c.s = connectTo(host, ports[static_cast<size_t>(i) % ports.size()], msgSize, c);
        if (c.s == INVALID_SOCKET) {
            result.errors++;
            c.broken = true;
            continue;
        }
        ::CreateIoCompletionPort(reinterpret_cast<HANDLE>(c.s), iocp,
                                 reinterpret_cast<ULONG_PTR>(&c), 0);
    }

    for (Conn& c : connList) {
        if (!c.broken && !postSend(c, &result)) c.broken = true;
    }

    const uint64_t t0 = nowNs();
    const uint64_t measureStart = t0 + warmupNs;
    const uint64_t stopTime = measureStart + windowNs;

    OVERLAPPED_ENTRY entries[64];
    while (nowNs() < stopTime) {
        DWORD n = 0;
        BOOL ok = ::GetQueuedCompletionStatusEx(iocp, entries, 64, &n, 50, FALSE);
        ++result.gqcsCalls;
        if (!ok) continue;
        result.gqcsEntries += n;
        for (DWORD i = 0; i < n; ++i) {
            Op* op = reinterpret_cast<Op*>(entries[i].lpOverlapped);
            if (!op) continue;
            Conn& c = *op->conn;
            if (c.broken) continue;
            // GetQueuedCompletionStatusEx 已给出状态与字节数，避免额外的 WSAGetOverlappedResult 调用
            bool doneOk = entries[i].Internal == 0 &&
                          entries[i].dwNumberOfBytesTransferred == c.msgSize;
            if (!doneOk) {
                result.errors++;
                c.broken = true;
                continue;
            }
            if (op->isRecv) {
                MsgHeader h{};
                uint64_t t = nowNs();
                if (parseMessage(c.buf.data(), c.msgSize, h) && t >= measureStart && t < stopTime) {
                    ++result.requests;
                    result.rtt.add(t - h.sendTsNs);
                }
                if (t < stopTime) {
                    if (!postSend(c, &result)) c.broken = true;
                }
            } else {
                if (!postRecv(c, &result)) c.broken = true;
            }
        }
    }

    for (Conn& c : connList) {
        if (c.s != INVALID_SOCKET) {
            ::CancelIoEx(reinterpret_cast<HANDLE>(c.s), nullptr);
            ::closesocket(c.s);
            c.s = INVALID_SOCKET;
        }
    }
    ::CloseHandle(iocp);
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "LoadGen --host 127.0.0.1 --ports 9001 --conns 128 --msg-size 1024\n"
            "        --threads 1 --warmup 2 --duration 10 --cores 0,4,6,8 [--high-priority]\n");
        return 0;
    }
    wsaInit();

    std::string host = args.get("host", "127.0.0.1");
    std::vector<int> ports = parsePorts(args.get("ports", "9001"));
    int conns = static_cast<int>(args.getInt("conns", 128));
    uint32_t msgSize = static_cast<uint32_t>(args.getInt("msg-size", 1024));
    int threads = static_cast<int>(args.getInt("threads", 1));
    double warmupS = std::atof(args.get("warmup", "2").c_str());
    double windowS = std::atof(args.get("duration", "10").c_str());
    std::vector<int> cores = parseCores(args.get("cores", ""));
    if (args.has("high-priority")) setHighPriority();
    if (threads < 1) threads = 1;
    if (conns < threads) threads = conns;

    const uint64_t warmupNs = static_cast<uint64_t>(warmupS * 1e9);
    const uint64_t windowNs = static_cast<uint64_t>(windowS * 1e9);

    std::vector<LaneResult> lanes(static_cast<size_t>(threads));
    std::vector<std::thread> workers;
    int base = conns / threads;
    int rem = conns % threads;
    for (int i = 0; i < threads; ++i) {
        int mine = base + (i < rem ? 1 : 0);
        int laneCore = cores.empty() ? -1 : cores[static_cast<size_t>(i) % cores.size()];
        LaneResult* r = &lanes[static_cast<size_t>(i)];
        workers.emplace_back([&, mine, laneCore, r] {
            runLane(host, ports, mine, msgSize, warmupNs, windowNs, laneCore, *r);
        });
    }

    const double cpuStart = processCpuMs();
    for (auto& t : workers) t.join();
    const double cpuMs = processCpuMs() - cpuStart;

    uint64_t requests = 0, errors = 0, gqcsCalls = 0, gqcsEntries = 0, inlineIo = 0;
    RttSamples all;
    for (auto& lane : lanes) {
        requests += lane.requests;
        errors += lane.errors;
        gqcsCalls += lane.gqcsCalls;
        gqcsEntries += lane.gqcsEntries;
        inlineIo += lane.inlineSend + lane.inlineRecv;
        all.merge(lane.rtt);
    }
    double qps = windowS > 0 ? double(requests) / windowS : 0.0;

    char json[1024];
    std::snprintf(json, sizeof(json),
        "{\"kind\":\"client\",\"conns\":%d,\"msgSize\":%u,\"pipeline\":1,\"threads\":%d,"
        "\"warmupS\":%.1f,\"windowS\":%.1f,\"requests\":%llu,\"qps\":%.1f,"
        "\"rttUs\":{\"p50\":%u,\"p90\":%u,\"p99\":%u,\"max\":%u},"
        "\"clientCpuMs\":%.1f,\"errors\":%llu,\"sampledAway\":%llu,"
        "\"gqcsCalls\":%llu,\"gqcsEntries\":%llu,\"inlineIo\":%llu}",
        conns, msgSize, threads, warmupS, windowS,
        static_cast<unsigned long long>(requests), qps,
        all.pct(0.50), all.pct(0.90), all.pct(0.99), all.maxValue(),
        cpuMs, static_cast<unsigned long long>(errors),
        static_cast<unsigned long long>(all.sampledAway()),
        static_cast<unsigned long long>(gqcsCalls),
        static_cast<unsigned long long>(gqcsEntries),
        static_cast<unsigned long long>(inlineIo));
    printJsonLine("LOADGEN_JSON", json);
    return errors == 0 ? 0 : 1;
}
