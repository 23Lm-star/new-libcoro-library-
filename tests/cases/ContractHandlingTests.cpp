/**
 * @file ContractHandlingTests.cpp
 * @brief REQ-007 验收：调用方契约违规可观测且不影响进程（Catch2 版）。
 *
 * 覆盖：
 *   1) 自 join 抛 ContractViolation，被协程边界捕获后其余协程继续运行；
 *   2) 非主协程调用 Hub::run() 抛 ContractViolation；
 *   3) 违规通过 handler 上报且计数递增（Debug/Release 行为一致）。
 */

#include <catch_amalgamated.hpp>

#include <coro/Common.hpp>
#include <coro/Coroutine.hpp>
#include <coro/Diagnostics.hpp>
#include <coro/Hub.hpp>

using namespace coro;

TEST_CASE("调用方契约违规可观测且不终止进程", "[contract][unit]") {
    int reported = 0;
    ViolationKind lastKind = ViolationKind::InternalInvariant;
    setViolationHandler([&](ViolationInfo const& info) {
        ++reported;
        lastKind = info.kind;
    });

    bool selfJoinThrew = false;
    bool othersRan = false;
    start([&] {
        Ptr<Coroutine> self = current();
        try {
            self->join();
        } catch (ContractViolation const&) {
            selfJoinThrew = true;
        }
    });
    start([&] { othersRan = true; });
    run();

    INFO("self-join containment");
    REQUIRE(selfJoinThrew);
    REQUIRE(othersRan);
    REQUIRE(reported == 1);
    REQUIRE(lastKind == ViolationKind::SelfJoin);

    bool runThrew = false;
    start([&] {
        try {
            coro::run();
        } catch (ContractViolation const&) {
            runThrew = true;
        }
    });
    run();

    INFO("non-main run() contract");
    REQUIRE(runThrew);
    REQUIRE(reported == 2);
    REQUIRE(lastKind == ViolationKind::SchedulerContext);
    REQUIRE(violationCount() == 2);
}
