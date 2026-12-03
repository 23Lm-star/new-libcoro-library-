// Catch2 接入示范：验证「用例编写 -> JSON 报告 -> runner 归一化」链路。
#include <catch_amalgamated.hpp>
#include <coro/coro.hpp>

using namespace coro;

TEST_CASE("单协程派发一次", "[sched][smoke]") {
    int dispatches = 0;
    bool finished = false;

    start([&] {
        ++dispatches;
        finished = true;
    });
    run();

    REQUIRE(finished);
    REQUIRE(dispatches == 1);
}

TEST_CASE("优先级映射到权重与步长", "[sched][smoke]") {
    Ptr<Coroutine> high = hub()->startWithPriority([] {}, 90);
    Ptr<Coroutine> normal = hub()->startWithPriority([] {}, 50);
    Ptr<Coroutine> low = hub()->startWithPriority([] {}, 10);

    REQUIRE(high->priorityForTest() == 90);
    REQUIRE(normal->priorityForTest() == 50);
    REQUIRE(low->priorityForTest() == 10);

    REQUIRE(high->weightForTest() == 4);
    REQUIRE(normal->weightForTest() == 2);
    REQUIRE(low->weightForTest() == 1);

    REQUIRE(high->strideForTest() == 1);
    REQUIRE(normal->strideForTest() == 2);
    REQUIRE(low->strideForTest() == 4);

    run();
}
