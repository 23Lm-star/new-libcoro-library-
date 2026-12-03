# 性能基准：与功能测试隔离，仅 CORO_BUILD_BENCH=ON 时构建。
# 服务端链接产品库 coro（绝不链接 coro_testing），避免观测开销污染吞吐。

add_executable(bench_loadgen loadgen/LoadGen.cpp)
target_link_libraries(bench_loadgen PRIVATE ws2_32)
coro_apply_test_options(bench_loadgen)

add_executable(bench_loadgen_blocking loadgen/BlockingLoadGen.cpp)
target_link_libraries(bench_loadgen_blocking PRIVATE ws2_32)
coro_apply_test_options(bench_loadgen_blocking)

add_executable(bench_coro_echo servers/CoroEcho.cpp)
target_link_libraries(bench_coro_echo PRIVATE coro)
coro_apply_test_options(bench_coro_echo)

add_executable(bench_iocp_echo servers/IocpCallbackEcho.cpp)
target_link_libraries(bench_iocp_echo PRIVATE ws2_32)
coro_apply_test_options(bench_iocp_echo)

add_executable(bench_event_pingpong servers/EventPingPong.cpp)
target_link_libraries(bench_event_pingpong PRIVATE coro)
coro_apply_test_options(bench_event_pingpong)

add_executable(bench_tpc_echo servers/ThreadPerConnEcho.cpp)
target_link_libraries(bench_tpc_echo PRIVATE ws2_32)
coro_apply_test_options(bench_tpc_echo)

# b0：单线程、单连接、串行请求-响应基线。
add_executable(bench_single_conn_echo servers/SingleConnEcho.cpp)
target_link_libraries(bench_single_conn_echo PRIVATE ws2_32)
coro_apply_test_options(bench_single_conn_echo)

# 外部 CPU 争用工具，由 runner 作为后台进程启动。
add_executable(cpu_burner tools/CpuBurner.cpp)
target_link_libraries(cpu_burner PRIVATE ws2_32)
coro_apply_test_options(cpu_burner)
