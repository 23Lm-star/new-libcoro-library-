#!/usr/bin/env python3
"""libcoro 统一测试入口。

职责边界：
  * 用例定义  -> tests/matrix/cases.json
  * 测试实现  -> tests/legacy（旧）与 tests/cases（新，Catch2）
  * 本文件只做编排：选例、定位可执行文件、限时、清理、归一化、落盘。

不负责构建；先执行 `cmake --preset test` 与 `cmake --build --preset test-debug`。
"""

import argparse
import copy
import datetime
import itertools
import json
import os
import platform
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS_ROOT = os.path.dirname(HERE)
REPO_ROOT = os.path.dirname(TESTS_ROOT)
CASES_PATH = os.path.join(TESTS_ROOT, "matrix", "cases.json")
DEFAULT_RESULTS = os.path.join(TESTS_ROOT, "results")

sys.path.insert(0, HERE)
import adapters  # noqa: E402
import report as report_mod  # noqa: E402


def _expand_case(case):
    """把带 matrix 的模板展开为多个具体用例。

    模板中的 {key} 会按 matrix[key] 取值替换；展开后的 id 必须唯一。
    """
    matrix = case.get("matrix")
    if not matrix:
        return [case]

    keys = sorted(matrix.keys())
    expanded = []
    for combination in itertools.product(*(matrix[key] for key in keys)):
        context = dict(zip(keys, combination))
        item = copy.deepcopy(case)
        item.pop("matrix", None)
        item["id"] = case["id"].format(**context)
        item["args"] = [str(arg).format(**context) for arg in case.get("args", [])]
        expanded.append(item)
    return expanded


def load_cases():
    with open(CASES_PATH, "r", encoding="utf-8") as handle:
        data = json.load(handle)
    cases = []
    for case in data["cases"]:
        cases.extend(_expand_case(case))
    return cases


def _git(*args):
    try:
        return subprocess.check_output(["git"] + list(args), cwd=REPO_ROOT,
                                       universal_newlines=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def environment():
    return {
        "os": platform.platform(),
        "machine": platform.machine(),
        "processor": platform.processor(),
        "python": platform.python_version(),
        "gitHead": _git("rev-parse", "--short", "HEAD"),
        "gitDirty": bool(_git("status", "--porcelain")),
    }


def select_cases(cases, preset=None, categories=None, case_ids=None):
    selected = cases
    if preset:
        selected = [c for c in selected if preset in c.get("presets", [])]
    if categories:
        selected = [c for c in selected if c.get("category") in categories]
    if case_ids:
        wanted = set(case_ids)
        selected = [c for c in selected if c.get("id") in wanted]
    return selected


def exe_path(case, config, bin_dir):
    name = case["target"]
    if os.name == "nt":
        name += ".exe"
    return os.path.join(bin_dir, config, name)


def apply_seed(args, seed):
    if seed is None:
        return list(args)
    args = list(args)
    for index, value in enumerate(args):
        if value == "--seed" and index + 1 < len(args):
            args[index + 1] = str(seed)
            return args
    args.extend(["--seed", str(seed)])
    return args


def kill_tree(process):
    if process.poll() is not None:
        return
    if os.name == "nt":
        subprocess.call(["taskkill", "/F", "/T", "/PID", str(process.pid)],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    else:
        process.kill()
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        pass


def run_case(case, config, bin_dir, run_dir, seed, timeout_scale):
    """执行用例；压力用例可在环境抖动时重试，重试次数与原因写入结果。"""
    retries = max(0, int(case.get("retries", 0)))
    failures = []
    attempts = 0

    for attempt in range(1, retries + 2):
        attempts = attempt
        record = _run_case_once(case, config, bin_dir, run_dir, seed, timeout_scale, attempt)
        if record["verdict"] == "PASS":
            break
        failures.append({"attempt": attempt, "verdict": record["verdict"], "reason": record["reason"]})
        if attempt <= retries:
            time.sleep(3)

    record["attempts"] = attempts
    record["retried"] = attempts > 1
    if failures:
        record["priorFailures"] = failures
    return record


def _start_background(case, config, bin_dir):
    processes = []
    for item in case.get("background", []):
        command = [exe_path(item, config, bin_dir)] + item.get("args", [])
        try:
            processes.append(subprocess.Popen(command, cwd=REPO_ROOT,
                                              stdout=subprocess.DEVNULL,
                                              stderr=subprocess.DEVNULL))
        except OSError:
            pass
    if processes:
        time.sleep(0.5)  # 让争用进程进入自旋后再开始测量
    return processes


def _stop_background(processes):
    for process in processes:
        kill_tree(process)


def _run_case_once(case, config, bin_dir, run_dir, seed, timeout_scale, attempt):
    timeout = max(1, int(case.get("timeoutSec", 300) * timeout_scale))
    args = apply_seed(case.get("args", []), seed)
    stem = case["id"].replace("/", "_")
    if attempt > 1:
        stem += "-a{}".format(attempt)
    log_path = os.path.join(run_dir, stem + ".log")
    catch2_report = None
    bench_output = None

    if case.get("script"):
        # 脚本用例：用额外的解释器执行基准/分析脚本，{bin} 与 {out} 在运行时替换。
        bench_output = os.path.join(run_dir, stem + ".bench.jsonl")
        resolved = [arg.replace("{bin}", os.path.join(bin_dir, config))
                       .replace("{out}", bench_output)
                       .replace("{run}", run_dir) for arg in args]
        command = [sys.executable, os.path.join(REPO_ROOT, case["script"])] + resolved
    else:
        command = [exe_path(case, config, bin_dir)] + args
        if case.get("parser") == "catch2_json":
            catch2_report = os.path.join(run_dir, stem + ".catch2.json")
            command.extend(["--reporter", "json", "--out", catch2_report])

    started_at = datetime.datetime.now().isoformat(timespec="seconds")
    started = time.time()
    timed_out = False
    rc = None
    stdout_text = ""
    stderr_text = ""
    background = _start_background(case, config, bin_dir)

    with open(log_path, "w", encoding="utf-8") as log:
        log.write("COMMAND: " + " ".join(command) + "\n\n")
        if background:
            log.write("BACKGROUND: " + "; ".join(" ".join([p.args[0]] + list(p.args[1:])) for p in background) + "\n\n")
        log.flush()
        try:
            process = subprocess.Popen(command, cwd=REPO_ROOT, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, universal_newlines=True,
                                       encoding="utf-8", errors="replace")
            try:
                stdout_text, stderr_text = process.communicate(timeout=timeout)
                rc = process.returncode
            except subprocess.TimeoutExpired:
                timed_out = True
                kill_tree(process)
                stdout_text, stderr_text = process.communicate()
                rc = -1
        except OSError as error:
            stderr_text = str(error)
            rc = -1
        finally:
            _stop_background(background)

        log.write("STDOUT:\n" + stdout_text + "\n")
        log.write("STDERR:\n" + stderr_text + "\n")
        log.write("EXIT: {}\n".format(rc))

    duration_ms = int((time.time() - started) * 1000)

    if timed_out:
        verdict, reason, metrics, checks = "TIMEOUT", "exceeded {}s".format(timeout), {}, []
    else:
        verdict, reason, metrics, checks = adapters.normalize(
            case.get("parser", "exitcode"), rc, stdout_text, stderr_text,
            catch2_report or bench_output)

    return {
        "schema": "coro.test/1",
        "runId": os.path.basename(run_dir),
        "case": case["id"],
        "category": case.get("category", "other"),
        "config": config,
        "variant": " ".join(case.get("args", [])),
        "seed": seed,
        "command": " ".join(command),
        "startedAt": started_at,
        "durationMs": duration_ms,
        "env": environment(),
        "metrics": metrics,
        "checks": checks,
        "verdict": verdict,
        "reason": reason,
        "log": os.path.relpath(log_path, run_dir).replace("\\", "/"),
    }


def write_jsonl(path, records):
    with open(path, "w", encoding="utf-8") as handle:
        for record in records:
            handle.write(json.dumps(record, ensure_ascii=False) + "\n")


def command_list(args):
    cases = select_cases(load_cases(), args.preset, args.category, args.id)
    print("{:<36} {:<10} {:<24} {:>8}  {}".format("ID", "CATEGORY", "TARGET", "TIMEOUT", "PRESETS"))
    for case in cases:
        print("{:<36} {:<10} {:<24} {:>8}  {}".format(
            case["id"], case.get("category", ""),
            case.get("target") or case.get("script", ""),
            case.get("timeoutSec", 300), ",".join(case.get("presets", []))))
    print("\n{} case(s)".format(len(cases)))
    return 0


def command_run(args):
    cases = select_cases(load_cases(), args.preset, args.category, args.id)
    if not cases:
        print("no cases selected", file=sys.stderr)
        return 2

    config = args.config.capitalize()
    bin_dir = args.bin_dir or os.path.join(REPO_ROOT, "build-tests", "bin")
    run_id = args.run_id or datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = os.path.join(args.results_dir or DEFAULT_RESULTS, run_id)
    os.makedirs(run_dir, exist_ok=True)

    missing = []
    for case in cases:
        if case.get("script"):
            if not os.path.isfile(os.path.join(REPO_ROOT, case["script"])):
                missing.append(case["id"])
            continue
        if not os.path.isfile(exe_path(case, config, bin_dir)):
            missing.append(case["id"])
        for item in case.get("background", []):
            if not os.path.isfile(exe_path(item, config, bin_dir)):
                missing.append(case["id"] + " (background: {})".format(item["target"]))
    if missing:
        print("missing executables for config {}:\n  {}".format(config, "\n  ".join(missing)), file=sys.stderr)
        print("build first: cmake --preset test && cmake --build --preset test-{}".format(config.lower()),
              file=sys.stderr)
        return 3

    records = []
    failed = 0
    for index, case in enumerate(cases, start=1):
        print("[{}/{}] {}".format(index, len(cases), case["id"]), flush=True)
        record = run_case(case, config, bin_dir, run_dir, args.seed, args.timeout_scale)
        records.append(record)
        print("       -> {} {}ms".format(record["verdict"], record["durationMs"]), flush=True)
        if record["verdict"] != "PASS":
            failed += 1

    result_path = os.path.join(run_dir, "results.jsonl")
    write_jsonl(result_path, records)
    print("\nresults: {}".format(result_path))
    print("pass={} fail={} total={}".format(len(records) - failed, failed, len(records)))
    return 0 if failed == 0 else 1


def command_report(args):
    source = args.input
    if not os.path.isabs(source):
        source = os.path.join(DEFAULT_RESULTS, source)
    records = report_mod.load_records(source)
    if args.format == "json":
        print(json.dumps(records, ensure_ascii=False, indent=2))
    else:
        print(report_mod.render_markdown(records, args.input, run_dir=source))
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description="libcoro unified test runner")
    sub = parser.add_subparsers(dest="command")

    list_parser = sub.add_parser("list", help="list cases")
    list_parser.add_argument("--preset")
    list_parser.add_argument("--category", action="append")
    list_parser.add_argument("--id", action="append")
    list_parser.set_defaults(func=command_list)

    run_parser = sub.add_parser("run", help="run cases")
    run_parser.add_argument("--preset")
    run_parser.add_argument("--category", action="append")
    run_parser.add_argument("--id", action="append")
    run_parser.add_argument("--config", default="Debug")
    run_parser.add_argument("--bin-dir")
    run_parser.add_argument("--results-dir")
    run_parser.add_argument("--run-id")
    run_parser.add_argument("--seed", type=int)
    run_parser.add_argument("--timeout-scale", type=float, default=1.0)
    run_parser.set_defaults(func=command_run)

    report_parser = sub.add_parser("report", help="summarize a run directory")
    report_parser.add_argument("--in", dest="input", required=True)
    report_parser.add_argument("--format", choices=["md", "json"], default="md")
    report_parser.set_defaults(func=command_report)

    args = parser.parse_args(argv)
    if not getattr(args, "func", None):
        parser.print_help()
        return 2
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
