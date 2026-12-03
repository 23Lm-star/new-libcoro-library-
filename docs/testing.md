# 测试体系说明

本文件是测试分类、预设、结果契约与新增测试步骤的长期说明。

## 1. 边界

| 类别 | 位置 | 说明 |
|---|---|---|
| 产品库 | `libcoro-master/libcoro/{include,src}` | 不含任何测试代码；`coro_testing` 只是同一批源码的编译变体 |
| 测试工程 | `tests/` | 独立 CMake 工程、独立构建目录 `build-tests/`、独立结果目录 `tests/results/` |
| 依赖方向 | `tests/` → 产品 | 产品不得引用 `tests/`，也不得在构建中定义测试目标 |

## 2. 目录

```
tests/
  CMakeLists.txt          # 独立工程入口
  third_party/catch2/     # Catch2 3.7.1 amalgamated（离线内置）
  framework/              # 预留：新测试公共设施
  cases/                  # 新测试（Catch2），每个 *.cpp 自动成为一个可执行目标
  legacy/                 # 迁移自 libcoro/test 的旧测试，行为不变
  bench/                  # 性能基准（原 libcoro/bench）
  matrix/cases.json       # 用例清单：唯一权威来源
  runner/
    coro_test.py          # 统一入口：list / run / report
    adapters.py           # 旧 marker / Catch2 JSON -> coro.test/1
    report.py             # Markdown 汇总
  results/                # 运行产物（gitignore）
```

## 3. 构建

```bash
cmake --preset test
cmake --build --preset test-debug      # 产物 build-tests/bin/Debug/
cmake --build --preset test-release    # 产物 build-tests/bin/Release/
```

基准：`cmake --preset test -DCORO_BUILD_BENCH=ON` 后构建，或直接用 `tests/bench/configure.bat` + `build.bat`。

产品单独构建不会生成任何测试可执行文件：

```bash
cmake -S libcoro-master/libcoro -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug
```

## 4. 运行

```bash
python tests/runner/coro_test.py list
python tests/runner/coro_test.py list --preset smoke
python tests/runner/coro_test.py run --preset smoke --config Debug
python tests/runner/coro_test.py run --preset core --config Release
python tests/runner/coro_test.py run --preset io --config Release
python tests/runner/coro_test.py run --id io.echo64.128 --config Release
python tests/runner/coro_test.py run --preset smoke --seed 1234
python tests/runner/coro_test.py report --in 20261026-120000
```

| 预设 | 内容 | 用途 |
|---|---|---|
| `smoke` | contract、state_transition、scheduler_enhancements、Catch2 示范 | 每次改动 |
| `core` | 全部快速功能/契约/调度/业务冒烟 | 合并前 |
| `sched` | 调度专项 + LongRun 小矩阵 | 调度路径改动 |
| `io` | IOStress 32/128 并发 × 6 类负载 + C2 128 对照（13 例） | IO 路径改动 |
| `stress` | IOStress 512/1024 并发 × 6 类负载 + C2 512 对照（13 例） | 高拥塞/高负载 |
| `business` | WorkflowDemo、WorkflowLoadDemo、SocketStress | 业务回归 |
| `perf` | 性能矩阵（b0/b1/b2/coro 1/4/8 hub，conns 1 与 128）+ 多基线分析 | 性能对比 |
| `cpu` | 无争用/有争用的 echo64 与 LongRun 对照（外部 `cpu_burner` 4 线程） | 高 CPU 负载 |
| `soak` | 调度长跑（4 种分布，各 2 亿次派发）+ IO 10 分钟窗口 | 长期运行 |
| `soak-smoke` | 缩短版长稳（5 秒调度 / 20 秒 IO），验证采样与趋势链路 | 日常检查 |
| `full` | 全部用例（含完整长跑矩阵与 perf） | 版本收尾 |

`perf` 与 `cpu` 应使用 Release：`run --preset perf --config Release`。

超时与退出码：单用例超时按 `timeoutSec` 处理，Windows 下用 `taskkill /T` 清理进程树；runner 退出码 0 表示全部 PASS，1 表示存在失败/超时，3 表示可执行文件缺失。

## 5. 结果契约

每次运行写入 `tests/results/<runId>/results.jsonl`，每行一个用例：

```json
{
  "schema": "coro.test/1",
  "runId": "20261026-120000",
  "case": "io.echo64.128",
  "category": "io",
  "config": "Release",
  "variant": "--size 128 --load echo64",
  "seed": null,
  "command": "...",
  "startedAt": "...",
  "durationMs": 20395,
  "env": {"os": "...", "processor": "...", "gitHead": "...", "gitDirty": false},
  "metrics": {},
  "checks": [{"name": "matrix pass", "pass": true}],
  "verdict": "PASS",
  "reason": "",
  "attempts": 1,
  "retried": false,
  "log": "io.echo64.128.log"
}
```

`verdict` 取值：`PASS`、`FAIL`、`TIMEOUT`。原始输出保存在同目录 `<case>.log`，Catch2 用例另存 `<case>.catch2.json`。

IO 用例（`category` 为 `io`，含 `stress`）默认 `retries: 1`：首次失败后间隔 3 秒重试一次，仍失败才判定失败。重试会写入 `attempts`、`retried` 与 `priorFailures`，日志文件带 `-a2` 后缀。重试只用于吸收回环端口 TIME_WAIT、机器负载等环境抖动，不改变任何验收判据。

适配器：

| parser | 来源 | 判据 |
|---|---|---|
| `exitcode` | 通用 | 退出码 0 |
| `business` | 业务演示 | 退出码 0 + 文本含 pass |
| `phaseb` | LongRun | `PHASEB_MATRIX PASS` 且无 `PHASEB_ACCEPTANCE_FAIL` |
| `iostress` | IOStress | `IOSTRESS_MATRIX PASS` 且无 `IOSTRESS_ACCEPTANCE_FAIL` |
| `c2` | 原生线程对照 | 存在 `C2_JSON` |
| `catch2_json` | 新 Catch2 测试 | Catch2 v3 JSON `totals` 无失败 |
| `bench_jsonl` | 性能矩阵脚本 | JSONL 非空且无 `error` 记录 |

`report` 输出固定章节：总计与分类、逐用例表、长稳采样表（首/末 RSS 与增量）、重试记录、失败清单、性能报告引用（同目录存在 `PERF_REPORT.md` 时）。

## 6. 新增测试（两步）

1. 在 `tests/cases/` 新增 `*.cpp`，使用 Catch2：

```cpp
#include <catch_amalgamated.hpp>
#include <coro/coro.hpp>

TEST_CASE("我的用例", "[io][smoke]") {
    REQUIRE(true);
}
```

2. 在 `tests/matrix/cases.json` 增加记录：

```json
{
  "id": "io.echo1k.512",
  "category": "io",
  "target": "MyNewTest",
  "args": ["--size", "512"],
  "timeoutSec": 600,
  "labels": ["io", "stress"],
  "presets": ["stress", "full"],
  "parser": "catch2_json"
}
```

**矩阵展开**：需要覆盖多个并发/时长档位时，用 `matrix` 声明维度，`id` 与 `args` 中写占位符：

```json
{
  "id": "io.echo1k.{size}",
  "target": "test_io_stress",
  "matrix": { "size": [32, 128, 512, 1024] },
  "args": ["--size", "{size}", "--load", "echo1k", "--duration", "2500"],
  "timeoutSec": 1200,
  "presets": ["stress"],
  "parser": "iostress"
}
```

展开后得到 `io.echo1k.32`、`io.echo1k.128` 等独立记录，报告与 `--id` 均按展开后的 ID 工作。

**脚本用例**：`script` 取代 `target`，参数支持运行时占位符：

- `{bin}` → `build-tests/bin/<Config>`
- `{out}` → 本次运行目录下 `<case>.bench.jsonl`
- `{run}` → 本次运行目录

```json
{
  "id": "perf.matrix",
  "script": "tests/bench/runner/run_matrix.py",
  "args": ["--models", "single-conn-sequential,iocp-1,thread-per-conn,coro-1hub",
           "--conns", "1,128", "--out", "{out}"],
  "parser": "bench_jsonl"
}
```

**后台争用**：用例可声明 `background` 进程，runner 先启动它们，主程序结束后统一清理：

```json
"background": [{"target": "cpu_burner", "args": ["--threads", "4", "--duration", "30"]}]
```

用于测量外部 CPU 竞争对吞吐、尾延迟与服务比的影响。

重新执行 `cmake --preset test` 让 `tests/cases` 的 glob 发现新文件，然后 `run --id io.echo1k.512`。runner 不需要改动。

### IOStress 服务间隔判据

低档最大服务间隔的历史阈值是 5000 轮（按 32/128 并发校准）。该指标按调度轮数计，会被两个与被测故障无关的因素放大：

- 单轮候选数随并发线性增长（1024 档 echo64 实测 9253 轮，约为 512 档的 1.85 倍）；
- 到达密集负载（stream/mixed/storm）的唤醒入队推进轮计数（512 档实测 8784/8894 轮）。

因此 `maxServiceIntervalLimit` 按「并发档 × 负载类型」放宽；服务比 4:2:1、三档间隔 1:2:4、`zeroService=0`、残量与存活判据不变。若这些强判据失败，仍判定为真实问题。

### 1024 并发档的环境敏感性

- 回环端口的 TIME_WAIT 会随连续大并发用例累积，1024 档实测吞吐在 900~5800 msg/s 之间波动（同一参数复测可达 3 倍差异），`zeroService` 也可能因连接建立时序瞬时非零。
- 因此 1024 档的吞吐下限按最低服务档（权重 1）实测值的约 50% 设置，只用于拦截崩溃式退化；`zeroService` 等强判据保持严格。
- `zeroService` 统计的是「测量窗口内从未被派发的任务」。开窗前会等待全部已注册任务在建连阶段至少被派发一次（上限 2 秒），避免把建连阶段的调度延迟误计为饥饿。
- 512 及以下要求 `zeroService=0`；1024 档其他负载允许 2%（`size/50`），stream/mixed 允许 5%（`size/20`）。原因是 socket 发送缓冲回压会让少量客户端在整个窗口内阻塞在 I/O，属于正常背压而非可运行任务未被调度（stream 独立运行 6 个、连续运行 30-36 个）。整档或大批任务零服务仍会失败，服务比、三档间隔、残量与存活判据在 1024 档同样严格。
- 连续跑 `stress` 预设前应确保没有其他大并发测试占用端口；失败记录先看 `zeroService` 与 `connAccepted`，再看吞吐。
- Debug 配置不覆盖 512/1024 档（时间预算不可行），高并发仅验证 Release。

## 7. 性能对比

- `tests/bench/servers/SingleConnEcho.cpp`（模型 `single-conn-sequential`）：单线程、一次一个连接、串行请求-响应，作为绝对下界 b0。
- `iocp-1` = 单线程 IOCP 回调（b1），`thread-per-conn` = 线程每连接（b2），`coro-1hub`/`coro-4hub`/`coro-8hub` 为协程模型。
- `run_matrix.py` 对 b0 强制 `conns=1`；每个模型独立进程，固定协议、报文大小、窗口与绑核。
- `analyze.py --baseline a,b,c` 同时输出相对多个基线的 QPS 比与 bootstrap 95% CI。
- 性能结论必须同时报告源码版本、环境与绝对/相对数值；不要把绝对 QPS 直接与历史机器数据比较。

## 8. 长期运行（soak）

测试自身负责采样与判定，runner 只负责总超时与残留进程清理。

- 每秒输出一行 `CORO_SOAK_JSON`：`phase`、`scenario`、`size`、`elapsedMs`、`work`（派发/消息数）、`rssKb`、`ready`、`pending`、`blocked`、`waiting`。
- 结束判据：
  - RSS 趋势：后半段中位数相对前半段增长不超过 `max(16 MiB, 首段 10%)`；
  - 服务比、最大服务间隔、零服务、残量、存活协程按各测试既有判据；
  - 退出时 `ready/pending/blocked/waiting` 全为 0。
- 样本少于 4 个时不做趋势判定（短用例），由 `soak` 预设的时长保证样本量。
- IOStress 的 RTT 数组使用固定容量水库（每档 20 万条，满后按 1/16 替换旧样本），保证长稳期间测试自身内存恒定，RSS 趋势只反映被测运行时。
- runner 将采样解析到 `metrics.soak`，`report` 输出首/末 RSS 与增量。趋势失败时测试直接返回非零并给出 `reason`。

## 9. 隔离规则

1. `libcoro-master/libcoro/` 下不得出现 `test/`、`bench/`、`test_*.cpp`、`*Test*.cpp`。
2. 产品代码不得 `#include` 任何测试头文件。
3. 新增测试只能放在 `tests/`，并在对应子目录的 `CMakeLists.txt` 注册（`cases/` 为自动发现）。
4. 测试可依赖产品，产品不可依赖测试。
5. 测试产物不得写入产品源码目录。

## 10. 旧测试迁移状态

| 用例 | 状态 | 位置 |
|---|---|---|
| 契约违规（ContractHandling） | 已迁移 Catch2 | `tests/cases/ContractHandlingTests.cpp` |
| 状态转移边界（StateTransition） | 已迁移 Catch2（7 个 TEST_CASE） | `tests/cases/StateTransitionTests.cpp` |
| 调度增强、ReferenceModel、Test07 | 保持旧格式（适配器兼容） | `tests/legacy/` |
| LongRun、IOStress | 保持独立程序（性能/长稳需要独立进程） | `tests/legacy/` |
| 基准 | 保持独立程序 | `tests/bench/` |

迁移方式：把 `void testX()` 改为 `TEST_CASE`，`CHECK(cond, msg)` 改为 `INFO(msg); CHECK(cond)`；逻辑表达式加括号以适配 Catch2 的表达式分解。迁移后由 `parser: catch2_json` 接入统一结果。

## 11. 尚未实施

- 其余旧测试迁移到 Catch2（当前由适配器兼容，不强制）。
- 非 Windows 平台与 CI 流水线。
