# 迁移自 libcoro/test 的既有测试，保持行为与输出不变。
# 仅快速用例注册进 CTest；长跑/压力/基准由 tests/runner 统一编排。

function(coro_add_legacy_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE coro_testing)
    target_compile_definitions(${target} PRIVATE CORO_TESTING)
    coro_apply_test_options(${target})
endfunction()

coro_add_legacy_test(test_scheduler_enhancements SchedulerEnhancements.cpp)
coro_add_legacy_test(test_reference_model ReferenceModel.cpp)
coro_add_legacy_test(test_long_run_stability LongRunStability.cpp)
coro_add_legacy_test(test_io_stress IOStress/IOStressLoad.cpp)
coro_add_legacy_test(test_workflow_demo WorkflowDemo.cpp)
coro_add_legacy_test(test_workflow_load_demo WorkflowLoadDemo.cpp)
coro_add_legacy_test(test_socket_stress SocketStress.cpp)
coro_add_legacy_test(test07_priority_scheduling Test07_PriorityScheduling.cpp)

# C2 对照组：原生线程阻塞 socket，不链接协程库。
add_executable(test_io_stress_c2 IOStress/C2NativeEcho.cpp)
target_link_libraries(test_io_stress_c2 PRIVATE ws2_32)
coro_apply_test_options(test_io_stress_c2)

add_test(NAME scheduler_enhancements COMMAND test_scheduler_enhancements)
add_test(NAME reference_model COMMAND test_reference_model)
set_tests_properties(scheduler_enhancements reference_model PROPERTIES LABELS "unit;sched")
