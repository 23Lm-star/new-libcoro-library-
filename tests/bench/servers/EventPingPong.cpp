/**
 * @file EventPingPong.cpp
 * @brief L0 归因：同 Hub 两个协程用 Event 来回唤醒，无任何系统调用。
 *
 * 输出每次协程切换的纳秒成本（一次往返 = 2 次派发/切换），
 * 用来把“libcoro 运行时开销”从 socket/内核开销中分离出来。
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <coro/coro.hpp>

#include <cstdio>
#include <cstdlib>

#include "../common/BenchUtil.hpp"

using namespace bench;
using namespace coro;

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);
    uint64_t iterations = static_cast<uint64_t>(args.getInt("iterations", 2000000));
    int core = static_cast<int>(args.getInt("core", -1));
    if (core >= 0) pinThreadToCore(core);
    if (args.has("high-priority")) setHighPriority();

    Event e1, e2;
    uint64_t totalNs = 0;

    // 先启动 responder，使其先获得派发并阻塞在 e1.wait()，随后 initiator 才启动。
    start([&e1, &e2, iterations] {
        for (uint64_t i = 0; i < iterations; ++i) {
            e1.wait();
            e2.notifyOne();
        }
    });
    start([&e1, &e2, iterations, &totalNs] {
        uint64_t t0 = nowNs();
        for (uint64_t i = 0; i < iterations; ++i) {
            e1.notifyOne();
            e2.wait();
        }
        totalNs = nowNs() - t0;
    });

    run();

    double perRound = iterations ? double(totalNs) / double(iterations) : 0.0;
    char json[512];
    std::snprintf(json, sizeof(json),
        "{\"kind\":\"micro\",\"test\":\"event-pingpong\",\"iterations\":%llu,"
        "\"totalNs\":%llu,\"nsPerRoundtrip\":%.1f,\"nsPerSwitch\":%.1f}",
        static_cast<unsigned long long>(iterations),
        static_cast<unsigned long long>(totalNs), perRound, perRound / 2.0);
    printJsonLine("MICRO_JSON", json);
    return 0;
}
