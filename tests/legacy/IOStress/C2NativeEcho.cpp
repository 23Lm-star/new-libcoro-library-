/**
 * @file C2NativeEcho.cpp
 * @brief 对照组 C2：原生线程 + 阻塞 socket 的 127.0.0.1 回显天花板（无线程协程参与）。
 *
 * 每连接一个 OS 线程（客户端线程与 handler 线程各一），recv/send 同步语义，
 * 量化 Windows 回环 TCP + 线程调度的消息吞吐上限，作为协程负载组的天花板参照。
 * 输出单行 C2_JSON（字段风格对齐 IOSTRESS_JSON）。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

uint64_t nowNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint64_t parseU64(char const* text) {
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        std::cerr << "invalid number: " << text << std::endl;
        std::exit(2);
    }
    return uint64_t(value);
}

void stampPayload(char* buf, uint64_t t0, uint64_t seq) {
    std::memcpy(buf, &t0, 8);
    std::memcpy(buf + 8, &seq, 8);
}
uint64_t readStamp(char const* buf) {
    uint64_t t0 = 0;
    std::memcpy(&t0, buf, 8);
    return t0;
}

bool sendAll(SOCKET s, char const* buf, int len) {
    while (len > 0) {
        int n = ::send(s, buf, len, 0);
        if (n <= 0) return false;
        buf += n;
        len -= n;
    }
    return true;
}

bool recvAll(SOCKET s, char* buf, int len) {
    while (len > 0) {
        int n = ::recv(s, buf, len, 0);
        if (n <= 0) return false;
        buf += n;
        len -= n;
    }
    return true;
}

struct Shared {
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> msgs{0};
    std::atomic<uint64_t> halfClose{0};
};

void handlerLoop(SOCKET peer, Shared& shared, int msgSize) {
    char buf[2048];
    for (;;) {
        if (!recvAll(peer, buf, msgSize)) break;
        if (!sendAll(peer, buf, msgSize)) break;
        ++shared.msgs;  // 服务端完成计数（与客户端计数互相校验）
    }
    ++shared.halfClose;
    ::closesocket(peer);
}

} // namespace

int main(int argc, char** argv) {
    int size = 32;
    int msgSize = 1024;
    int64_t durationMs = 2000;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--size") size = int(parseU64(argv[++i]));
        else if (arg == "--msg-size") msgSize = int(parseU64(argv[++i]));
        else if (arg == "--duration") durationMs = int64_t(parseU64(argv[++i]));
        else { std::cerr << "unknown argument: " << arg << std::endl; return 2; }
    }
    if (msgSize < 16 || msgSize > 2048 || size <= 0 || size > 512) {
        std::cerr << "usage: C2NativeEcho [--size N<=512] [--msg-size 16..2048] [--duration MS]" << std::endl;
        return 2;
    }

    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) { std::cerr << "WSAStartup failed" << std::endl; return 1; }

    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (char*)&one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listener, (sockaddr*)&addr, sizeof(addr)) != 0) { std::cerr << "bind failed" << std::endl; return 1; }
    int nameLen = sizeof(addr);
    ::getsockname(listener, (sockaddr*)&addr, &nameLen);
    const short port = ntohs(addr.sin_port);
    if (::listen(listener, size * 2 + 128) != 0) { std::cerr << "listen failed" << std::endl; return 1; }

    Shared shared;
    std::vector<std::vector<uint64_t>> clientRtt(size);
    std::vector<std::thread> threads;

    // accept 线程：每连接一个 handler 线程
    threads.emplace_back([&] {
        while (!shared.stop.load(std::memory_order_relaxed)) {
            SOCKET peer = ::accept(listener, nullptr, nullptr);
            if (peer == INVALID_SOCKET) break;
            ::setsockopt(peer, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof(one));
            std::thread(handlerLoop, peer, std::ref(shared), msgSize).detach();
        }
    });

    const uint64_t startNs = nowNs();
    const uint64_t deadlineNs = startNs + uint64_t(durationMs) * 1000000ULL;

    for (int i = 0; i < size; ++i) {
        threads.emplace_back([&, i] {
            std::this_thread::sleep_for(std::chrono::microseconds(i * 200));
            SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof(one));
            sockaddr_in peer{};
            peer.sin_family = AF_INET;
            peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            peer.sin_port = htons(port);
            if (::connect(s, (sockaddr*)&peer, sizeof(peer)) != 0) { ++shared.halfClose; ::closesocket(s); return; }
            std::vector<char> buf(msgSize, 0);
            uint64_t seq = 0;
            while (!shared.stop.load(std::memory_order_relaxed)) {
                uint64_t t0 = nowNs();
                stampPayload(buf.data(), t0, seq);
                if (!sendAll(s, buf.data(), msgSize)) break;
                if (!recvAll(s, buf.data(), msgSize)) break;
                clientRtt[i].push_back((nowNs() - readStamp(buf.data())) / 1000);
                ++seq;
            }
            ++shared.halfClose;
            ::closesocket(s);
        });
    }

    while (nowNs() < deadlineNs) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    shared.stop.store(true);
    ::closesocket(listener);  // 打断 accept 线程
    for (auto& t : threads) t.join();

    // 收尾等待：轮询 detached handler 线程退出（以 halfClose 计数达到 2*size 为界，带超时）
    const uint64_t drainDeadline = nowNs() + 500000000ULL;
    while (shared.halfClose.load(std::memory_order_relaxed) < uint64_t(size) * 2 && nowNs() < drainDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::vector<uint64_t> rtt;
    for (auto& v : clientRtt) rtt.insert(rtt.end(), v.begin(), v.end());
    std::sort(rtt.begin(), rtt.end());
    double mean = 0.0;
    uint64_t p99 = 0, max = 0;
    if (!rtt.empty()) {
        uint64_t sum = 0;
        for (uint64_t v : rtt) sum += v;
        mean = double(sum) / double(rtt.size());
        p99 = rtt[(std::min)(rtt.size() - 1, rtt.size() * 99 / 100)];
        max = rtt.back();
    }
    const double elapsedSec = double(durationMs) / 1000.0;  // 测量窗口本身；收尾等待不计入
    const uint64_t msgs = shared.msgs.load();
    std::cout << "C2_JSON {\"load\":\"native-thread-echo\",\"size\":" << size
              << ",\"msgSize\":" << msgSize
              << ",\"threads\":" << (size * 2 + 1)
              << ",\"windowMs\":" << durationMs
              << ",\"wallMs\":" << int64_t(double(nowNs() - startNs) / 1e6)
              << ",\"msgs\":" << msgs
              << ",\"msgPerS\":" << (elapsedSec == 0 ? 0.0 : double(msgs) / elapsedSec)
              << ",\"rtt\":{\"n\":" << rtt.size() << ",\"mean\":" << mean
              << ",\"p99\":" << p99 << ",\"max\":" << max << "}"
              << ",\"halfClose\":" << shared.halfClose.load() << "}" << std::endl;

    WSACleanup();
    return 0;
}
