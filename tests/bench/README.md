# libcoro 性能基准

回答三个问题：

1. 单机 QPS 是多少（单 Hub / 多 Hub / 每核）；
2. 相比原生 IOCP 完成回调慢几倍（Windows 上 epoll 原生回调的等价基线）；
3. 相比普通多线程模型（线程每连接）快/慢多少，资源开销差多少。

## 口径

- 负载：定长 echo，默认 1 KiB，closed-loop pipeline=1。
- 拓扑：127.0.0.1 回环，服务端与压测客户端**分进程**，绑不同物理核。
- 窗口：预热 2 s（丢弃）+ 测量 10 s；默认 5 次重复，取中位数与 bootstrap 95% CI。
- 主指标：`qps = 测量窗口内客户端完成的请求数 / 窗口秒数`。
- 辅助指标：RTT p50/p90/p99、服务端进程 CPU 时间 / 请求、客户端 CPU、请求计数交叉校验。

`epoll` 说明：本仓库没有 `Hub.linux.inl` / `Socket.linux.inl`，Windows 上不存在 epoll。
因此“原生回调”分母使用 **原生 IOCP 单线程完成回调**（`iocp-1`），它与 libcoro
使用相同的回显协议与完成收割批量（64），差值主要来自协程运行时。

## 模型

| ID | 可执行文件 | 说明 |
|---|---|---|
| `coro-1hub` | bench_coro_echo | libcoro 单 Hub，每连接一个 handler 协程，256 KiB 栈 |
| `coro-4hub` | bench_coro_echo | libcoro 4 个 Hub 线程，各自监听独立端口 |
| `iocp-1` | bench_iocp_echo | 原生 IOCP 单线程回调状态机 |
| `iocp-4w` | bench_iocp_echo | 同一 IOCP 上 4 个 worker 线程 |
| `thread-per-conn` | bench_tpc_echo | 线程每连接 + 阻塞 recv/send |

压测客户端：

- `bench_loadgen_blocking`：线程每连接阻塞 socket（默认）。
- `bench_loadgen`：原生 IOCP，支持多线程；在部分机器上 IOCP 完成开销本身
  会成为客户端瓶颈，需先用它校准客户端上限。

L0 归因：`bench_event_pingpong` 在同 Hub 两协程间用 Event 往返，无系统调用，
输出每次协程切换的纳秒成本，用于把协程运行时开销从内核 IO 成本中分离。

## 构建

```bat
bench\configure.bat
bench\build.bat
```

或：

```bat
cmake -S . -B build-bench -G "Visual Studio 17 2022" -A x64 -DCORO_BUILD_BENCH=ON
cmake --build build-bench --config Release
```

基准目标链接产品库 `coro`，不链接 `coro_testing`，避免观测代码进入热路径。

## 运行

```bash
python bench/runner/run_matrix.py \
  --models coro-1hub,iocp-1,thread-per-conn,coro-4hub \
  --conns 32,128,512 --trials 5 --warmup 2 --duration 10 \
  --server-cores 2 --client-mode blocking \
  --out bench/results/mvp.jsonl

python bench/runner/analyze.py --in bench/results/mvp.jsonl --baseline iocp-1
```

绑核约定（本机 Intel Core Ultra 5 125H，18 逻辑核）：

- 逻辑 0/1、2/3、4/5、6/7 为 4 个 P 核及其超线程兄弟；
- 8–15 为 8 个 E 核；
- 16–17 为 2 个低功耗核。

默认服务端单 Hub 绑 core 2，4 Hub 绑 0/2/4/6（每物理 P 核一个），
8 Hub 绑 0/2/4/6/8/10/12/14。阻塞客户端每连接一个线程，默认不绑核
（绑到少数核会人为压低客户端上限）；IOCP 客户端建议用 `--client-cores`
显式绑定到与服务端不重叠的核。

首轮实测结论见 `bench/results/PERF_REPORT.md`。

## 输出字段

客户端：

```json
{"kind":"client","conns":128,"msgSize":1024,"pipeline":1,"warmupS":2.0,
 "windowS":10.0,"requests":824000,"qps":82400.0,
 "rttUs":{"p50":210,"p90":900,"p99":3100,"max":15000},
 "clientCpuMs":6200.0,"errors":0}
```

服务端：

```json
{"kind":"server","model":"coro","hubs":1,"requests":...,"qps":...,
 "serverCpuMs":...,"stackBytes":262144}
```

`analyze.py` 计算 `srv us/req = serverCpuMs * 1000 / (qps * windowS)`，
以及同并发下各模型相对基线的 QPS 比值与 bootstrap 95% CI。

## 有效性检查

- 客户端 `qps` 不应受客户端自身 CPU 饱和限制：先跑 `iocp-1` 或空服务端校准客户端上限，
  要求上限 ≥ 被测峰值 1.5 倍；否则增加客户端进程/线程或换 `blocking` 模式。
- 服务端 `requests` 与客户端 `requests` 按各自活跃窗口折算后应接近（`crossCheck.rateRatio`）。
- `errors = 0`，测量窗口内 QPS 无单调下降（热降频）。
- 最终结论用 30 s 窗口复核一次，与 10 s 结果差 < 5%。

## 环境注意事项

- 开启 VBS/Hyper-V 的 Windows 机器上，每次 socket syscall 与完成包出队的成本
  明显高于裸机，绝对 QPS 会偏低；模型间**相对比值**仍可用，但必须记录环境。
- 电源计划、当前频率、Defender 实时监控、是否插电均需写入报告。
- 结果必须绑定源码哈希（`run_matrix.py` 已记录 `gitHead` 与 `gitStatus`）。
