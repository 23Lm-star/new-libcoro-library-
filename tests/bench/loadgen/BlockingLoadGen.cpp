/**
 * @file BlockingLoadGen.cpp
 * @brief 阻塞 socket + 线程每连接压测客户端（不链接 libcoro）。
 *
 * 与 LoadGen（IOCP）互补：某些 Windows 机器上 IOCP 完成包开销本身就会成为
 * 客户端瓶颈（本机单连接 IOCP 客户端约 14k QPS，阻塞客户端可达数万）。
 * 该客户端每连接一个线程、closed-loop pipeline=1，把所有 CPU 花在
 * send/recv 与统计上，服务端才更可能成为被测瓶颈。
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
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/BenchUtil.hpp"

using namespace bench;

namespace {

struct StartGate {
    std::mutex m;
    std::condition_variable cv;
    int ready = 0;
    bool go = false;
    uint64_t t0 = 0;
};

struct LaneResult {
    uint64_t requests = 0;
    uint64_t errors = 0;
    RttSamples rtt;
};

std::vector<int> parseList(const std::string& text) {
    std::vector<int> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t comma = text.find(',', pos);
        std::string part = text.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (!part.empty()) out.push_back(std::atoi(part.c_str()));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return out;
}

SOCKET connectTo(const std::string& host, int port) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    BOOL nodelay = TRUE;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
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

bool recvAll(SOCKET s, char* buf, uint32_t size) {
    uint32_t off = 0;
    while (off < size) {
        int n = ::recv(s, buf + off, static_cast<int>(size - off), 0);
        if (n <= 0) return false;
        off += static_cast<uint32_t>(n);
    }
    return true;
}

void connThread(const std::string& host, int port, uint32_t msgSize,
                uint64_t warmupNs, uint64_t windowNs, int core,
                StartGate& gate, LaneResult& result) {
    if (core >= 0) pinThreadToCore(core);
    SOCKET s = connectTo(host, port);
    if (s == INVALID_SOCKET) {
        result.errors++;
        {
            std::lock_guard<std::mutex> lk(gate.m);
            ++gate.ready;
        }
        gate.cv.notify_all();
        return;
    }

    uint64_t t0 = 0;
    {
        std::unique_lock<std::mutex> lk(gate.m);
        ++gate.ready;
        gate.cv.notify_all();
        gate.cv.wait(lk, [&] { return gate.go; });
        t0 = gate.t0;
    }
    const uint64_t measureStart = t0 + warmupNs;
    const uint64_t stopTime = measureStart + windowNs;

    std::vector<char> buf(msgSize);
    uint64_t seq = 0;
    while (true) {
        uint64_t ts = nowNs();
        if (ts >= stopTime) break;
        fillMessage(buf.data(), msgSize, ++seq, ts);
        if (!sendAll(s, buf.data(), msgSize) || !recvAll(s, buf.data(), msgSize)) {
            result.errors++;
            break;
        }
        uint64_t t = nowNs();
        if (t >= measureStart && t < stopTime) {
            ++result.requests;
            result.rtt.add(t - ts);
        }
    }
    ::shutdown(s, SD_BOTH);
    ::closesocket(s);
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    if (args.has("help")) {
        std::fprintf(stdout,
            "BlockingLoadGen --host 127.0.0.1 --ports 9001 --conns 128 --msg-size 1024\n"
            "                --warmup 2 --duration 10 --cores 8,10,12,14 [--high-priority]\n");
        return 0;
    }
    wsaInit();

    std::string host = args.get("host", "127.0.0.1");
    std::vector<int> ports = parseList(args.get("ports", "9001"));
    std::vector<int> cores = parseList(args.get("cores", ""));
    int conns = static_cast<int>(args.getInt("conns", 128));
    uint32_t msgSize = static_cast<uint32_t>(args.getInt("msg-size", 1024));
    double warmupS = std::atof(args.get("warmup", "2").c_str());
    double windowS = std::atof(args.get("duration", "10").c_str());
    if (args.has("high-priority")) setHighPriority();
    if (ports.empty()) ports.push_back(9001);
    if (conns < 1) conns = 1;

    const uint64_t warmupNs = static_cast<uint64_t>(warmupS * 1e9);
    const uint64_t windowNs = static_cast<uint64_t>(windowS * 1e9);

    std::vector<LaneResult> lanes(static_cast<size_t>(conns));
    StartGate gate;
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(conns));
    for (int i = 0; i < conns; ++i) {
        int core = cores.empty() ? -1 : cores[static_cast<size_t>(i) % cores.size()];
        workers.emplace_back(connThread, std::cref(host),
                             ports[static_cast<size_t>(i) % ports.size()],
                             msgSize, warmupNs, windowNs, core,
                             std::ref(gate), std::ref(lanes[static_cast<size_t>(i)]));
    }

    {
        std::unique_lock<std::mutex> lk(gate.m);
        gate.cv.wait(lk, [&] { return gate.ready == conns; });
        gate.t0 = nowNs();
        gate.go = true;
    }
    gate.cv.notify_all();

    const double cpuStart = processCpuMs();
    for (auto& t : workers) t.join();
    const double cpuMs = processCpuMs() - cpuStart;

    uint64_t requests = 0, errors = 0;
    RttSamples all;
    for (auto& lane : lanes) {
        requests += lane.requests;
        errors += lane.errors;
        all.merge(lane.rtt);
    }
    double qps = windowS > 0 ? double(requests) / windowS : 0.0;

    char json[1024];
    std::snprintf(json, sizeof(json),
        "{\"kind\":\"client\",\"mode\":\"blocking\",\"conns\":%d,\"msgSize\":%u,"
        "\"pipeline\":1,\"threads\":%d,\"warmupS\":%.1f,\"windowS\":%.1f,"
        "\"requests\":%llu,\"qps\":%.1f,"
        "\"rttUs\":{\"p50\":%u,\"p90\":%u,\"p99\":%u,\"max\":%u},"
        "\"clientCpuMs\":%.1f,\"errors\":%llu,\"sampledAway\":%llu}",
        conns, msgSize, conns, warmupS, windowS,
        static_cast<unsigned long long>(requests), qps,
        all.pct(0.50), all.pct(0.90), all.pct(0.99), all.maxValue(),
        cpuMs, static_cast<unsigned long long>(errors),
        static_cast<unsigned long long>(all.sampledAway()));
    printJsonLine("LOADGEN_JSON", json);
    return errors == 0 ? 0 : 1;
}
