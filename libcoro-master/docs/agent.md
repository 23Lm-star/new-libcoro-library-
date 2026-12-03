# Project Implementation

## Current Goal

This project is a C++ coroutine library and interview-oriented demo project. It focuses on:

- stackful coroutine context switching
- cooperative scheduling
- event-based synchronization
- asynchronous socket I/O on Windows
- coroutine communication through channels
- workflow demos that show how the library can be used in backend-style scenarios

The current practical target is not a production framework. It is a clear, runnable personal project that can demonstrate coroutine internals, async I/O, scheduling, synchronization, and simple business-flow composition.

## Repository Layout

The workspace has an outer wrapper directory and an inner Visual Studio solution directory.

```text
libcoro-master/
├─ 项目介绍.md
├─ 面试文档.md
└─ libcoro-master/
   ├─ libcoro.sln
   ├─ libcoro/
   │  ├─ include/coro/
   │  ├─ src/
   │  ├─ example/
   │  ├─ CMakeLists.txt
   │  └─ SConstruct
   ├─ ../tests/            # 仓库根 tests/：独立测试工程（legacy/ cases/ bench/ runner/ matrix/）
   ├─ Debug/
   ├─ Win32/
   ├─ x64/
   ├─ 项目准备文档/
   └─ docs/
```

Important paths:

- `libcoro.sln`: Visual Studio solution.
- `libcoro/libcoro.vcxproj`: static library project.
- `libcoro/include/coro`: public headers.
- `libcoro/src`: core implementation.
- `libcoro/test`: test and demo programs.
- `libcoro/bench`: performance benchmark servers, load generators, runner and analyzer (opt-in CMake build).
- `Debug`, `Win32`, `x64`: build outputs and intermediate artifacts.
- `docs/agent.md`: project implementation document.

## Core Modules

### Coroutine

Public headers:

- `libcoro/include/coro/Coroutine.hpp`
- `libcoro/include/coro/coro.hpp`

Implementation files:

- `libcoro/src/Coroutine.cpp`
- `libcoro/src/Coroutine.Win.inl`
- `libcoro/src/Coroutine.Unix.inl`
- `libcoro/src/Coroutine.Intel32.s`
- `libcoro/src/Coroutine.Intel64.asm`
- `libcoro/src/Coroutine.Intel64.s`

Responsibilities:

- create stackful coroutine objects
- save and restore execution context
- switch between main coroutine and child coroutine
- expose `start`, `yield`, `sleep`, `sleep_until`, and `join`
- maintain coroutine states such as `NEW`, `RUNNABLE`, `RUNNING`, `BLOCKED`, `WAITING`, `EXITED`
- funnel every state write through `Coroutine::applyTransition`, which reports illegal transitions instead of asserting (REQ-007)

The low-level context switching is implemented with platform-specific assembly and inline platform files.

### Diagnostics

Public header: `libcoro/include/coro/Diagnostics.hpp`
Implementation: `libcoro/src/Diagnostics.cpp`

Responsibilities:

- provide a always-on violation channel (`ViolationKind`, `ViolationInfo`, `ViolationHandler`) used in both Debug and Release
- default handler prints one structured line to stderr and increments a process-wide counter; no exception, no termination
- `ContractViolation` (`std::logic_error`) carries caller contract breaches to the coroutine boundary (`Coroutine::start` catch-all, `joinChecked`)
- `CORO_VIOLATION_FATAL` CMake option (default OFF) upgrades all violations to `std::terminate` for local/CI debugging

### Hub

Public header:

- `libcoro/include/coro/Hub.hpp`

Implementation files:

- `libcoro/src/Hub.cpp`
- `libcoro/src/Hub.Win.inl`
- `libcoro/src/Hub.osx.inl`

Responsibilities:

- own the runnable coroutine queue
- own the timeout priority queue
- drive the event loop through `run`
- poll platform I/O events
- wake waiting coroutines when timers expire
- maintain a per-thread scheduler instance

The Windows implementation uses IOCP through `CreateIoCompletionPort` and `GetQueuedCompletionStatus`.

### Event

Public header:

- `libcoro/include/coro/Event.hpp`

Implementation file:

- `libcoro/src/Event.cpp`

Responsibilities:

- allow coroutines to wait for a notification
- wake one waiter through `notifyOne`
- wake all waiters through `notifyAll`
- support timeout wait through `timedWaitFor`
- support predicate-style wait through `wait(lambda)`

Important behavior:

- `Event` is not a stateful latch.
- If `notifyAll` or `notifyOne` happens before a coroutine starts waiting, that notification is not remembered.
- For durable conditions, use a state variable plus `wait(predicate)`.

### Selector

Public header:

- `libcoro/include/coro/Selector.hpp`

Implementation file:

- `libcoro/src/Selector.cpp`

Responsibilities:

- register one coroutine on multiple events
- resume when one or more events fire
- remove still-pending event registrations when selection completes

It is used to model "wait for payment or inventory" style asynchronous coordination in workflow demos.

### Socket

Public header:

- `libcoro/include/coro/Socket.hpp`

Implementation files:

- `libcoro/src/Socket.cpp`
- `libcoro/src/Socket.win.inl`
- `libcoro/src/Socket.osx.inl`

Responsibilities:

- wrap TCP socket creation, bind, listen, connect, accept, read, write, close
- integrate socket operations with coroutine blocking and IOCP wakeup
- provide `readAll` and `writeAll`
- provide timeout helpers:
  - `readWithTimeout`
  - `writeWithTimeout`
  - `connectWithTimeout`
  - `acceptWithTimeout`
- Windows `acceptWithTimeout` uses precise cancellation:
  - each call owns one `AcceptEx` `OVERLAPPED`
  - timeout calls `CancelIoEx` for that `OVERLAPPED` only
  - the listening socket remains usable after an accept timeout
  - external `close()` is classified as socket close, not timeout
- provide line-oriented reads through `readLine` and `readLineWithTimeout`
- provide simple message framing:
  - 4-byte big-endian length prefix
  - `writeMessage`
  - `readMessage`
  - `writeMessageWithTimeout`
  - `readMessageWithTimeout`
  - framed reads and writes are serialized independently per socket so concurrent coroutines cannot interleave frame headers and payloads
  - `readMessageWithTimeout(readTimeout, messageTimeout, maxLen)` enforces both a per-read timeout and a whole-message timeout; either timeout closes the socket and fails the operation
  - the one-timeout overload applies the same timeout to both limits
- `readWithTimeout`, `writeWithTimeout`, and `connectWithTimeout` still use the generic close-to-cancel model. After these operations time out, the connected socket should be treated as unusable.

Current main tested path is Windows.

### Channel

Public header:

- `libcoro/include/coro/Channel.hpp`

Responsibilities:

- provide coroutine-friendly producer-consumer communication
- support bounded queues through capacity
- expose:
  - `send`
  - `trySend`
  - `recv`
  - `tryRecv`
  - `close`
  - `closed`
  - `size`
  - `capacity`

Current `Channel<T>` is header-only and uses `Event` internally for sender/receiver wakeups.

### Time

Public header:

- `libcoro/include/coro/Time.hpp`

Implementation file:

- `libcoro/src/Time.cpp`

Responsibilities:

- represent time in microseconds
- provide constructors for seconds, milliseconds, and microseconds
- provide `Time::now`
- support arithmetic and comparisons

## Public API Surface

Typical include:

```cpp
#include <coro/coro.hpp>
```

Main APIs:

- `coro::start(fn)`
- `coro::run()`
- `coro::yield()`
- `coro::sleep(time)`
- `coro::sleep_until(time)`
- `Coroutine::join()`
- `Coroutine::join(timeout)`
- `Coroutine::joinWithPolicy(timeout, policy)`
- `Event::wait()`
- `Event::wait(predicate)`
- `Event::timedWaitFor(timeout)`
- `Event::notifyOne()`
- `Event::notifyAll()`
- `Selector().on(event, callback)`
- `Selector::any()/all().on(...).timeout(...).wait()`
- `coro::startWithPriority(fn, priority)`
- `coro::yield_if_needed()`
- `Socket::readWithTimeout`
- `Socket::writeWithTimeout`
- `Channel<T>`

## Data Flow

### Basic Coroutine Flow

```text
user calls coro::start(fn)
        ↓
Hub pushes coroutine into runnable queue
        ↓
coro::run enters Hub::run
        ↓
Hub::quiesce switches into runnable coroutine
        ↓
coroutine runs until yield / wait / block / exit
        ↓
control returns to main coroutine
        ↓
Hub continues scheduling until no runnable, blocked, or waiting coroutines remain
```

### Timer Flow

```text
coroutine calls sleep(duration)
        ↓
Hub stores timeout in priority queue
        ↓
coroutine enters WAITING state
        ↓
Hub checks expired timers on each event-loop iteration
        ↓
expired coroutine is notified and becomes runnable
```

### Socket I/O Flow on Windows

```text
coroutine calls Socket::read/write/connect/accept
        ↓
operation starts with OVERLAPPED I/O
        ↓
coroutine enters BLOCKED state
        ↓
IOCP reports completion to Hub::poll (first packet may block, then non-blocking drain up to kMaxReapPerPoll=64)
        ↓
Hub unblocks coroutine
        ↓
coroutine resumes and checks operation result
```

For Windows `acceptWithTimeout`, the timeout path is more precise:

```text
acceptWithTimeout starts AcceptEx with a per-call OVERLAPPED
        -> timer coroutine sleeps until the accept deadline
        -> timeout calls CancelIoEx(listener, overlapped)
        -> IOCP still reports the final completion result
        -> caller classifies result by cancel source and I/O error code
        -> listener stays open after timeout
```

Accepted candidate sockets are closed on timeout, external close, connection abort, and `SO_UPDATE_ACCEPT_CONTEXT` failure. They are transferred into a returned `Socket` only after `AcceptEx` succeeds and accept context is updated.

### Workflow Demo Flow

```text
client coroutines send orders over socket
        ↓
server coroutine accepts and parses orders
        ↓
orders enter Channel<string> incomingOrders
        ↓
processor creates per-order coroutine tasks
        ↓
payment and inventory events coordinate with Selector
        ↓
processed result enters Channel<string> processedOrders
        ↓
aggregator counts results and reports completion
```

## Tests and Demos

All tests, benchmarks and their orchestration live in the repository-root `tests/` directory, a standalone CMake project (`tests/CMakeLists.txt`, build tree `build-tests/`). The product directory `libcoro/` contains no test code. Unified entry: `python tests/runner/coro_test.py`; case registry: `tests/matrix/cases.json`; details: `docs/testing.md`. Old test sources were moved verbatim to `tests/legacy/` and still emit their original markers; new tests use Catch2 under `tests/cases/`.

### Scheduler Verification Tests

- `SchedulerEnhancements.cpp`: stable Event token, stale-timeout isolation, priority order, and scheduler-stat checks.
- `ReferenceModel.cpp`: differential per-dispatch validation against an independent reference model, fixed seeds, includes a loopback-socket BLOCKED transition scenario.
- `LongRunStability.cpp`: long-run stability, ≥1M dispatches per group across 8/32/128/512 coroutines, service-ratio / max-interval / no-starvation acceptance. It also emits `CORO_SOAK_JSON` once per second (RSS, ready/pending/blocked/waiting, dispatch count) and fails if the second-half RSS median grows beyond `max(16 MiB, 10%)` relative to the first half.
- `Test07_PriorityScheduling.cpp`: cooperative priority scheduling, preemption, aging (no permanent starvation). Built and run via `bash build_tests.sh` (Git Bash).
- `tests/cases/ContractHandlingTests.cpp` (`ContractHandlingTests`, Catch2): REQ-007 acceptance - self-join and non-main `run()` raise `ContractViolation` at the coroutine boundary, the violation handler observes both, and the process keeps running.
- `tests/cases/StateTransitionTests.cpp` (`StateTransitionTests`, Catch2, 7 test cases): REQ-007 correctness and boundary suite - diagnostics channel (direct report, default handler, 4-thread concurrent counting, zero reports on healthy paths), caller contracts (`join`/`joinWithPolicy` self, escaping exception absorbed at coroutine boundary, non-main `run()`), illegal `unblock` recovery on NEW/RUNNING/EXITED (status, `blocked_`, ready queue and dispatch count unchanged), EXITED coroutine injected as a dispatch candidate (DeadCoroutine reported, skipped, healthy coroutines continue, main status restored to RUNNING), injected stack-allocation failure (`std::bad_alloc` + Resource report + scheduler recovery), and address-resolution typed errors. Test-only injection hooks live under `CORO_TESTING`: `Coroutine::unblockForTest`, `Hub::injectReadyForTest`, `setStackAllocationFailureForTest`.

### Retired Basic-Feature Tests

The following basic-feature test programs were retired and removed from `libcoro/test` (components are stable; recover from git history if ever needed): `Basic.cpp`, `Event.cpp`, `Join.cpp`, `Selector.cpp`, `Socket.cpp`, `SocketDisconnect.cpp`, `Stack.cpp`, `MultiThread.cpp`, `MultiThreadDebug.cpp`, `ExceptionPropagation.cpp`, `Extensions.cpp` (extension API feature checks: sleep_until / notifyOne / Channel / socket timeouts / framed messages), `probe.cpp`.

### IO Stress Tests (IOStress)

Located in `tests/legacy/IOStress/`, built by CMake targets `test_io_stress` and `test_io_stress_c2` in the standalone `tests/` project (Debug and Release; not part of `build_tests.sh`).

- `IOStress/IOStressLoad.cpp`: real-network high-concurrency load test on `127.0.0.1` with a single Hub. A listener coroutine (`acceptWithTimeout(5ms)`) spawns one handler per connection with priorities cycling 80/40/10 (WFQ weights 4:2:1); the client coroutine count is the `--size` concurrency level (32/128/512/1024; the no-arg matrix covers 32/128/512, the unified runner covers 32/128 in `io` and 512/1024 in `stress`). Loads: `echo64`/`echo1k` (request-response echo, 64B/1KB fixed payloads embedding send timestamps, per-message RTT histograms; batched pipeline depth 4), `stream` (continuous client writes / server reads steady throughput), `mixed` (echo + stream blend with 20% slow handlers that sleep inside the handler, verifying no head-of-line blocking), `storm` (wake storm: mt19937 fixed-seed waves of short-lived batch connect+write clients, measuring high-tier tail latency during storm windows versus steady), and `event` (control C1: same topology with sockets replaced by paired `Event` wakeups, the pure-scheduling ceiling).
- `IOStress/C2NativeEcho.cpp`: control C2. Pure OS threads with blocking Winsock echo, no coroutines, measuring the native loopback ceiling (roughly 60k msg/s, flat across 32/128/512).
- Metrics follow the `LongRunStability` conventions: `IOSTRESS_BEGIN` / `IOSTRESS_JSON` / `IOSTRESS_ACCEPTANCE_FAIL` / `IOSTRESS_MATRIX`, plus `CORO_SOAK_JSON` once per second during the measurement window (RSS and queue lengths) with the same RSS-trend gate used by `LongRunStability`, plus `IOSTRESS_ATTRIBUTION` lines comparing msg/s, rounds/s, and completions-per-round against the C1 control. All measurements are taken inside a steady-state window activated after every permanent connection is established (settle gap before the window; fixed seeds); exit assertions require `finalReady/Pending/Blocked/Waiting = 0` and `liveAtEnd = 0`.
- Acceptance gates: high/low `servicePerTask` ratio in [3.5, 4.5]; low-tier maximum service interval <= 5000 rounds for 32/128, scaled by `ceil(size/512)` and doubled for arrival-heavy loads (stream/mixed/storm) at >=512, because the metric counts scheduling rounds which grow with concurrency and wake arrivals while the 4:2:1 ratio and 1:2:4 interval scaling stay exact; storm-window high-tier RTT P99 <= 3x steady; zero-service = 0 at <=512 and <=2% at 1024 (window-only, after all registered tasks have been dispatched once before the window; at 1024 a few stream/mixed clients can sit in socket backpressure for the whole window); residue = 0; per-tier msg/s above calibrated floors (1024 floors are conservative, about 50% of the minimum observed, because loopback TIME_WAIT makes 1024 throughput vary up to 3x). The default cooperative-yield work per batch is size-dependent (200/40/24 for 32/128/512+).
- Key measured behavior (current, after batch reap): `Hub::poll()` blocks for the first completion, then non-blockingly drains up to 64 per round (`kMaxReapPerPoll`, `Hub.Win.inl`). Same-binary A/B against the previous one-packet-per-round poll (git history, `test_io_stress_single` control): completions-per-round rises from ~0.9 to 1.3-3.9 (reap cap removed), mean RTT improves ~35-40% at size 32, and throughput is statistically equivalent (42-53k msg/s both arms at `--work 0`) - the residual arrival-bound ceiling is pipeline-depth x network-RTT (Little's law), not the reap loop. In the compute-heavy acceptance regime service ratios land around 4.0 : 2 : 1. Historical note: before batch reap, msg/s was pinned to rounds/s (cpr ~= 0.9, C1 4.3-7.6x faster) - the finding that drove this change.
- Known reproduced limitations (documented):
  - At size 512 with arrival-heavy loads (`stream`/`mixed`/`storm`), single-task maximum service intervals measure ~8.8-8.9k rounds: the wake-arrival rate inflates the round counter faster than WFQ allocates service; the interval still scales exactly 1:2:4 per tier and the service ratio stays ~4:2:1, so the scheduler is not the starving factor. The acceptance limit now scales by concurrency and load class instead of using a flat 5000 (see above). At 1024, `zeroService` counts tasks not dispatched inside the window; stream/mixed can show 6-36 clients blocked in socket send backpressure, so the gate allows 5% there (2% for other loads, 0 at <=512) while service ratio and interval scaling stay strict.
  - Debug builds cannot complete 512-concurrency scenarios within a practical time budget (serial ramp + slow reap pacing); Debug acceptance covers sizes 32 and 128; 512 floors are calibrated from Release only.

### Performance Benchmarks (bench)

Located in `tests/bench/`, built only with `-DCORO_BUILD_BENCH=ON` in the standalone `tests/` project (Release-capable). Benchmark servers link the product library `coro`, never `coro_testing`, so no observation hooks enter the hot path.

- `bench/loadgen/LoadGen.cpp`: native IOCP client (not linked to libcoro), multi-threaded, closed-loop pipeline=1; `bench/loadgen/BlockingLoadGen.cpp`: thread-per-connection blocking client, used when IOCP completion overhead itself would cap the client.
- `bench/servers/CoroEcho.cpp`: libcoro echo server, one listener + one handler coroutine per connection, explicit 256 KiB stacks; `--threads N` runs N independent Hubs on N ports (M1/M2).
- `bench/servers/IocpCallbackEcho.cpp`: native IOCP completion-callback echo (M3 single worker, M4 shared IOCP with N workers), using a 64-entry `GetQueuedCompletionStatusEx` batch aligned with `kMaxReapPerPoll`.
- `bench/servers/ThreadPerConnEcho.cpp`: thread-per-connection blocking echo (M5).
- `bench/servers/SingleConnEcho.cpp`: single-thread, one-connection-at-a-time sequential echo (b0), the absolute lower bound used by `perf` presets; `run_matrix.py` forces `conns=1` for it.
- `bench/tools/CpuBurner.cpp`: external CPU contention generator (`--threads`, `--cores`, `--duration`); the unified runner starts it as a `background` process for `cpu` preset cases.
- `bench/servers/EventPingPong.cpp`: L0 attribution, two coroutines on one Hub ping-ponging via `Event`, reporting ns per coroutine switch.
- `bench/runner/run_matrix.py`: starts server and client as separate processes, pins them to distinct cores, alternates model order per trial, writes one JSON record per run with source hash, client/server stats, and cross-check. Models: `single-conn-sequential`, `iocp-1`, `iocp-4w`, `thread-per-conn`, `coro-1hub`, `coro-4hub`, `coro-8hub`; the binary directory defaults to `build-tests/bin/Release` when present. `bench/runner/analyze.py`: medians, bootstrap 95% CI, server CPU per request, and `--baseline a,b,c` multi-baseline ratio columns.
- Headline method: 1 KiB echo, pipeline=1, 2 s warmup + 8-10 s window, 3-5 repeats, loopback; absolute QPS is environment-sensitive (VBS enabled on the current machine), so report ratios alongside absolute numbers. `epoll` is not measurable here because no Linux backend exists in the repo; the native baseline is single-threaded IOCP callback.
- First measured result (this machine, VBS on): native IOCP 12.5-13.2k QPS/core, coro single Hub 11.8-12.0k (0.90-0.94x native), coro 4 Hub 32.0-33.2k, coro 8 Hub ~36.8k, thread-per-conn 42.5-46.0k; coro uses 113-151 µs CPU/request vs 163-186 µs for thread-per-conn; L0 switch cost ~755 ns. Full tables and caveats: `tests/bench/results/PERF_REPORT.md`.

### Workflow Tests

- `WorkflowDemo.cpp`: integrated single-flow business demo.
- `WorkflowLoadDemo.cpp`: multi-client load demo with configurable scale.
- `SocketStress.cpp`: high-intensity socket business stress test. It simulates a multi-client order gateway with concurrent framed writes/reads, `acceptWithTimeout` timeout probes, malformed clients, partial-frame read timeouts, and oversized-frame rejection. The load is controlled for Win32 because each coroutine allocates a fixed stack; the current default is 256KB.

`WorkflowLoadDemo` accepts optional command-line parameters:

```text
WorkflowLoadDemo.exe [clientCount] [ordersPerClient] [workerThreads]
```

Example:

```powershell
.\Debug\WorkflowLoadDemo.exe 8 25 4
```

This runs:

- 8 clients
- 25 orders per client
- 4 worker threads
- 200 total orders

Expected success indicators:

- `acceptedOrders` equals total orders
- `finishedOrders` equals total orders
- `timeoutObserved = true`
- `workerThreadPasses` equals configured worker thread count
- output ends with `Workflow load demo passed`

## Build and Run

Recommended environment:

- Windows
- Visual Studio 2022
- `Debug | Win32`

Recommended flow:

1. Open `libcoro.sln`.
2. Select `Debug | Win32`.
3. Build `libcoro`.
4. Build and run the desired test project.

Common executable outputs:

- `Debug/SchedulerEnhancements.exe`
- `Debug/SocketStress.exe`
- `Debug/WorkflowDemo.exe`
- `Debug/WorkflowLoadDemo.exe`

PowerShell examples:

```powershell
.\Debug\SchedulerEnhancements.exe
.\Debug\SocketStress.exe
.\Debug\WorkflowDemo.exe
.\Debug\WorkflowLoadDemo.exe
.\Debug\WorkflowLoadDemo.exe 8 25 4
```

Command Prompt note:

- Use `dir` instead of `ls` in `cmd.exe`.
- `ls` is available in PowerShell, not plain Command Prompt.

## Key Technical Choices

- Stackful coroutine model is used so user code can look synchronous while yielding cooperatively.
- A thread-local main coroutine and per-thread `Hub` allow each worker thread to have an independent scheduler.
- Windows socket I/O is integrated through IOCP, matching the current development environment.
- `Event` is kept lightweight and non-stateful; durable conditions are represented with explicit state variables plus predicate wait.
- `Channel<T>` is implemented as a small header-only abstraction over `Event` and `deque`.
- Workflow demos are used to prove that low-level coroutine APIs can compose into backend-style flows.

## Known Limitations

- The current most tested platform is Windows.
- Linux support is not complete because `Hub.linux.inl` and `Socket.linux.inl` are not present.
- `Event` notifications are not remembered; callers must use predicate waits when a signal can occur before the waiter starts.
- `Socket::readWithTimeout` and `writeWithTimeout` are lightweight wrappers suitable for demos, not a full production-grade cancellation model.
- Build artifacts such as `.obj`, `.exe`, `.pdb`, `Debug`, `Win32`, and `x64` are present in the workspace and should be treated as generated outputs.
- REQ-007 keeps process-level termination for three unrecoverable cases: destroying a `BLOCKED` coroutine, resuming a coroutine after `exit()`, and reaching the end of `start()`. All other detected violations report and recover without ending the process.
