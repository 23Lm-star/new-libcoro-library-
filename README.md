# libcoro（C++ 用户态协程库）

基于 libcoro 扩展的 C++ 协程库。提供栈式协程、汇编上下文切换、协作式加权公平调度（WFQ）、Windows I/O 完成端口（IOCP）异步套接字，以及 Event、Selector 和 Channel 同步原语。

## 构建

需 Windows x64、Visual Studio 2022（MSVC v143 和 MASM）。测试工程需 CMake 3.20 或更新版本，仓库已包含 Catch2。

```powershell
cmake -S libcoro-master/libcoro -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --target coro
```

## 测试

测试与性能基准使用独立构建目录。运行器需要 Python。

```powershell
cmake --preset test
cmake --build --preset test-debug
python tests/runner/coro_test.py run --preset smoke --config Debug
```

使用 `python tests/runner/coro_test.py list` 查看已配置的测试组和用例。

## 文档

- [项目实现](libcoro-master/docs/agent.md)介绍模块、公共接口和运行流程。
- [加权调度设计](docs/design/REQ-WEIGHTED-SCHED/design.md)说明调度算法及已知边界。
- [测试体系](docs/testing.md)说明预设、结果格式和新增用例的方式。
- [性能基准](tests/bench/README.md)提供运行方法和历史测量结果。
- [许可证](libcoro-master/libcoro/LICENSE)
