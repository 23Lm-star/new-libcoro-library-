#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
run_matrix.py - 启动服务端/压测客户端，采集吞吐与延迟到 JSONL。

每次运行：server 先起并打印 READY，客户端分进程运行，窗口结束后各自输出
一行 JSON；两者写入同一条记录，便于交叉校验。服务端与客户端绑不同物理核。

用法示例：
  python run_matrix.py --models coro-1hub,iocp-1,thread-per-conn \
      --conns 128 --trials 5 --warmup 2 --duration 10 \
      --server-cores 2 --client-cores 0,4,6,8 --client-threads 4
"""

import argparse
import json
import os
import platform
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BENCH_ROOT = os.path.dirname(HERE)
LIB_ROOT = os.path.dirname(BENCH_ROOT)
REPO_ROOT = os.path.dirname(LIB_ROOT)
PRESET_BIN = os.path.join(REPO_ROOT, "build-tests", "bin", "Release")
DEFAULT_BIN = PRESET_BIN if os.path.isdir(PRESET_BIN) else os.path.join(LIB_ROOT, "build-bench", "Release")

MODELS = {
    "coro-1hub": {
        "exe": "bench_coro_echo.exe",
        "server_args": ["--threads", "1"],
        "hub_cores": [],
        "hubs": 1,
    },
    "coro-4hub": {
        "exe": "bench_coro_echo.exe",
        "server_args": ["--threads", "4"],
        "hub_cores": ["0", "2", "4", "6"],
        "hubs": 4,
    },
    "coro-8hub": {
        "exe": "bench_coro_echo.exe",
        "server_args": ["--threads", "8"],
        "hub_cores": ["0", "2", "4", "6", "8", "10", "12", "14"],
        "hubs": 8,
    },
    "iocp-1": {
        "exe": "bench_iocp_echo.exe",
        "server_args": ["--threads", "1"],
        "hub_cores": [],
        "hubs": 1,
    },
    "iocp-4w": {
        "exe": "bench_iocp_echo.exe",
        "server_args": ["--threads", "4"],
        "hub_cores": ["0", "2", "4", "6"],
        "hubs": 1,
    },
    "thread-per-conn": {
        "exe": "bench_tpc_echo.exe",
        "server_args": [],
        "hub_cores": [],
        "hubs": 0,
    },
    # b0：单线程、一次一个连接、串行请求-响应（绝对下界参照）。
    "single-conn-sequential": {
        "exe": "bench_single_conn_echo.exe",
        "server_args": [],
        "hub_cores": [],
        "hubs": 0,
        "force_conns": 1,
    },
}


def run_cmd(cmd, cwd=None):
    try:
        out = subprocess.check_output(cmd, cwd=cwd, stderr=subprocess.STDOUT,
                                      universal_newlines=True, timeout=30)
        return out.strip()
    except Exception as exc:  # noqa: BLE001
        return "ERR:" + str(exc)


def collect_env(bin_dir):
    return {
        "os": platform.platform(),
        "cpu": platform.processor(),
        "logicalCpus": os.cpu_count(),
        "gitHead": run_cmd(["git", "rev-parse", "HEAD"], cwd=LIB_ROOT),
        "gitStatus": run_cmd(["git", "status", "--porcelain"], cwd=LIB_ROOT)[:2000],
        "binDir": bin_dir,
        "python": sys.version.split()[0],
    }


def parse_json_line(lines, prefix):
    for line in lines:
        line = line.strip()
        if line.startswith(prefix):
            try:
                return json.loads(line[len(prefix):].strip())
            except ValueError:
                return None
    return None


def start_server(exe, args):
    proc = subprocess.Popen(
        [exe] + args,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=1,
        universal_newlines=True,
    )
    lines = []

    def reader():
        for line in proc.stdout:
            lines.append(line.rstrip())

    thread = threading.Thread(target=reader)
    thread.daemon = True
    thread.start()

    deadline = time.time() + 15.0
    ready = None
    while time.time() < deadline:
        for line in list(lines):
            if line.startswith("READY"):
                ready = line.split()
                break
        if ready:
            break
        if proc.poll() is not None:
            break
        time.sleep(0.02)
    return proc, lines, ready


def run_one(bin_dir, model, conns, msg_size, warmup, duration, trial,
            server_cores, client_cores, client_threads, port_base, high_priority,
            client_mode="blocking"):
    spec = MODELS[model]
    exe = os.path.join(bin_dir, spec["exe"])
    if not os.path.isfile(exe):
        raise RuntimeError("missing executable: " + exe)

    server_duration = warmup + duration + 3.0
    server_args = [
        "--port", str(port_base),
        "--msg-size", str(msg_size),
        "--duration", "%.1f" % server_duration,
    ] + spec["server_args"]

    hub_cores = spec["hub_cores"]
    if spec["hubs"] > 1 and hub_cores:
        server_args += ["--cores", ",".join(hub_cores)]
    elif server_cores:
        server_args += ["--cores", server_cores]
    if high_priority:
        server_args.append("--high-priority")

    proc, lines, ready = start_server(exe, server_args)
    record = {
        "ts": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "model": model,
        "conns": conns,
        "msgSize": msg_size,
        "warmupS": warmup,
        "windowS": duration,
        "trial": trial,
        "serverCores": ",".join(hub_cores) if (spec["hubs"] > 1 and hub_cores) else server_cores,
        "clientCores": client_cores,
        "clientThreads": client_threads,
        "clientMode": client_mode,
    }
    if not ready:
        record["error"] = "server not ready"
        record["serverOutput"] = lines[-10:]
        try:
            proc.kill()
        except OSError:
            pass
        return record

    ports = ready[1:]
    if not ports:
        ports = [str(port_base)]
    if spec["hubs"] > 1 and len(ports) < spec["hubs"]:
        record["error"] = "expected %d ports, got %s" % (spec["hubs"], ports)
        proc.kill()
        return record
    record["ports"] = [int(p) for p in ports]

    client_exe = "bench_loadgen_blocking.exe" if client_mode == "blocking" else "bench_loadgen.exe"
    client_args = [
        os.path.join(bin_dir, client_exe),
        "--ports", ",".join(ports),
        "--conns", str(conns),
        "--msg-size", str(msg_size),
        "--warmup", "%.1f" % warmup,
        "--duration", "%.1f" % duration,
    ]
    if client_mode != "blocking":
        client_args += ["--threads", str(max(1, min(client_threads, conns)))]
    if client_cores:
        client_args += ["--cores", client_cores]
    if high_priority:
        client_args.append("--high-priority")

    client_timeout = warmup + duration + 30
    try:
        client_out = subprocess.check_output(client_args, stderr=subprocess.STDOUT,
                                             universal_newlines=True,
                                             timeout=client_timeout)
        record["client"] = parse_json_line(client_out.splitlines(), "LOADGEN_JSON")
        if record["client"] is None:
            record["error"] = "client json missing"
            record["clientOutput"] = client_out[-1000:]
    except subprocess.CalledProcessError as exc:
        record["error"] = "client failed rc=%d" % exc.returncode
        record["clientOutput"] = (exc.output or "")[-1000:]
    except subprocess.TimeoutExpired:
        record["error"] = "client timeout"

    try:
        proc.wait(timeout=6)
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
    record["server"] = parse_json_line(lines, "SERVER_JSON")
    if record["server"] is None:
        record["serverOutput"] = lines[-10:]

    cli = record.get("client") or {}
    srv = record.get("server") or {}
    if cli and srv:
        # 服务端睡眠窗口包含建连前与收尾空闲；按客户端活跃近似窗口折算速率
        active_s = max(0.1, warmup + duration + 0.5)
        srv_rate = float(srv.get("requests", 0)) / active_s
        record["crossCheck"] = {
            "serverActiveRate": round(srv_rate, 1),
            "rateRatio": round(float(cli.get("qps", 0)) / max(1.0, srv_rate), 3),
        }
    return record


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=DEFAULT_BIN)
    ap.add_argument("--models", default="coro-1hub,iocp-1,thread-per-conn")
    ap.add_argument("--conns", default="128")
    ap.add_argument("--msg-size", type=int, default=1024)
    ap.add_argument("--warmup", type=float, default=2.0)
    ap.add_argument("--duration", type=float, default=10.0)
    ap.add_argument("--trials", type=int, default=5)
    ap.add_argument("--server-cores", default="2")
    # 阻塞客户端线程数 = 连接数，过度绑定到少数核会人为压低客户端上限；
    # 默认不绑定（留空），由 OS 调度阻塞线程。IOCP 客户端建议显式绑定。
    ap.add_argument("--client-cores", default="")
    ap.add_argument("--client-threads", type=int, default=4)
    ap.add_argument("--client-mode", choices=["blocking", "iocp"], default="blocking")
    ap.add_argument("--out", default=os.path.join(BENCH_ROOT, "results", "run.jsonl"))
    ap.add_argument("--pause", type=float, default=2.0)
    ap.add_argument("--port-base", type=int, default=22000)
    ap.add_argument("--high-priority", action="store_true")
    args = ap.parse_args()

    models = [m.strip() for m in args.models.split(",") if m.strip()]
    for model in models:
        if model not in MODELS:
            raise SystemExit("unknown model: " + model)
    conns_list = [int(x) for x in args.conns.split(",") if x.strip()]

    out_dir = os.path.dirname(os.path.abspath(args.out))
    if not os.path.isdir(out_dir):
        os.makedirs(out_dir)

    env = collect_env(args.bin)
    print("environment:", json.dumps(env, ensure_ascii=False)[:400])

    run_index = 0
    with open(args.out, "a", encoding="utf-8") as out:
        for trial in range(args.trials):
            order = list(models)
            if trial % 2 == 1:
                order = list(reversed(order))
            for conns in conns_list:
                for model in order:
                    model_conns = MODELS[model].get("force_conns", conns)
                    port_base = args.port_base + (run_index * 10) % 20000
                    run_index += 1
                    t0 = time.time()
                    rec = run_one(args.bin, model, model_conns, args.msg_size,
                                  args.warmup, args.duration, trial,
                                  args.server_cores, args.client_cores,
                                  args.client_threads, port_base,
                                  args.high_priority, args.client_mode)
                    rec["elapsedS"] = round(time.time() - t0, 2)
                    rec["env"] = env
                    out.write(json.dumps(rec, ensure_ascii=False) + "\n")
                    out.flush()
                    cli = rec.get("client") or {}
                    print("[t%d] %-16s c=%-4d qps=%-10s p99=%-8s err=%s" % (
                        trial, model, model_conns,
                        cli.get("qps", "-"),
                        (cli.get("rttUs") or {}).get("p99", "-"),
                        cli.get("errors", rec.get("error", "-"))))
                    time.sleep(args.pause)
    print("wrote", args.out)


if __name__ == "__main__":
    main()
