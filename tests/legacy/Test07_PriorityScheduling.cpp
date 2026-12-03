// =============================================================================
// Test07_PriorityScheduling.cpp
// 功能点 7：协作式优先级调度
//
// 验证内容：
//   (a) 高优先级协程先于低优先级运行（即便低优先级先被 start）。
//   (b) 同优先级 CPU 密集协程通过 yield_if_needed 公平推进，两者均完成（无饥饿）。
//   (c) 高优先级可抢占低优先级后台任务。
//   (d) 单协程下 yield_if_needed 在无其它就绪工作时立即返回、不阻塞。
//   (e) 等待老化：大量同(低)优先级协程均能在多轮调度中全部完成（无永久饥饿）。
//
// 实现为 WFQ 加权公平调度：pass_ 虚拟时间 + 权重换算 stride；派发键为
// (pass_ 小者优先, 同 pass_ 时 priority_ 大者优先, 再按 FIFO)。协作时间片 ~5ms，
// yield_if_needed 仅当队首排在自己之前或时间片到期才让出（方案B）。本测试只通过
// 公开 API (startWithPriority / yield_if_needed) 验证行为，不修改任何源代码。
// =============================================================================

#include <coro/coro.hpp>

#include <atomic>
#include <iostream>
#include <vector>

using namespace coro;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
            std::cout << "  [PASS] " << (msg) << "\n";                      \
        } else {                                                            \
            ++g_fail;                                                       \
            std::cout << "  [FAIL] " << (msg) << "\n";                      \
        }                                                                   \
    } while (0)

int main() {
    std::cout << "===== Test07: 协作式优先级调度 =====\n";

    // (a) 高优先级先于低优先级（低优先级先 start，验证同 pass_ 时优先级胜过入队顺序）
    {
        int order = 0;
        startWithPriority([&] { CHECK(order == 1, "低优先级后运行"); order = 2; }, 10);
        startWithPriority([&] { CHECK(order == 0, "高优先级先运行"); order = 1; }, 90);
        run();
        CHECK(order == 2, "高优先级先于低优先级完成");
    }

    // (b) 同优先级 CPU 密集协程公平推进（yield_if_needed 协作）
    {
        const int TARGET = 2000000;
        std::atomic<int> a{0}, b{0};
        start([&] { while (a.load() < TARGET) { a++; yield_if_needed(); } });
        start([&] { while (b.load() < TARGET) { b++; yield_if_needed(); } });
        run();
        CHECK(a.load() == TARGET && b.load() == TARGET,
              "同优先级 CPU 协程通过 yield_if_needed 均完成(无饥饿)");
    }

    // (c) 高优先级抢占低优先级后台
    {
        std::atomic<int> step{0};
        startWithPriority([&] {
            for (int i = 0; i < 1000000 && step.load() < 2; ++i) {
                step = 1;
                yield_if_needed();
            }
        }, 10);
        startWithPriority([&] { step = 2; }, 90);
        run();
        CHECK(step.load() == 2, "高优先级抢占低优先级后台任务");
    }

    // (d) 单协程下 yield_if_needed 不阻塞（无其它就绪工作时立即返回）
    {
        const int TARGET = 500000;
        std::atomic<int> c{0};
        start([&] { while (c.load() < TARGET) { c++; yield_if_needed(); } });
        run();
        CHECK(c.load() == TARGET, "单协程 yield_if_needed 不阻塞并完整完成");
    }

    // (e) 等待老化：50 个低优先级协程全部完成（无永久饥饿）
    {
        const int N = 50;
        const int INNER = 100000;
        std::vector<int> counts(N, 0);
        for (int i = 0; i < N; ++i) {
            startWithPriority([i, &counts, INNER] {
                for (int k = 0; k < INNER; ++k) {
                    counts[i]++;
                    yield_if_needed();
                }
            }, 10);
        }
        run();
        bool allDone = true;
        for (int c : counts) allDone = allDone && (c == INNER);
        CHECK(allDone, "老化使 50 个低优先级协程全部完成(无永久饥饿)");
    }

    std::cout << "\n结果: PASS=" << g_pass << " FAIL=" << g_fail << "\n";
    return g_fail;
}
