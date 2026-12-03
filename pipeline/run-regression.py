"""Run existing Debug regressions (运行既有调试回归), preserving C++ assertions."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--suite", choices=["basic", "scheduler", "extensions"], required=True)
    args = parser.parse_args()  # args（套件参数）
    repo = Path(__file__).resolve().parents[1]  # repo（候选根目录）
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, text=True).strip()  # commit（完整提交）
    names = {"basic": "Basic", "scheduler": "SchedulerEnhancements", "extensions": "Extensions"}  # names（程序映射）
    exe = repo / "build" / f"bin-Debug-{commit}" / (names[args.suite] + ".exe")  # exe（本提交产物）
    if not exe.is_file():
        print(f"Missing current-candidate Debug executable: {exe}")
        return 1
    try:
        result = subprocess.run([str(exe)], cwd=exe.parent, capture_output=True, timeout=60)  # result（程序结果）
    except (OSError, subprocess.TimeoutExpired) as error:  # error（启动或超时异常）
        print(f"Regression could not complete: {error}")
        return 1
    output = (result.stdout + result.stderr).decode("utf-8", errors="replace")  # output（程序输出）
    log = repo / "build" / "evidence" / f"regression-{args.suite}-{commit}.log"  # log（原始日志）
    log.write_text(output, encoding="utf-8")
    checks = [("process-exit", result.returncode == 0)]  # checks（实际验证项）
    if args.suite == "basic":
        checks += [
            ("completion", "All coroutines completed" in output),
            ("yield-order", 0 <= output.find("[Coroutine foo] First output") < output.find("[Coroutine foo] Second output")),
            ("delayed-resume", "[Coroutine foo] Delayed output one" in output and "[Coroutine foo] Delayed output two" in output),
            ("bar-completeness", re.findall(r"\[Coroutine bar\] Delayed output (\d)/2", output) == ["1", "2"]),
            ("baz-completeness", re.findall(r"\[Coroutine baz\] Fast output (\d+)/20", output) == [str(i) for i in range(1, 21)]),
        ]
    elif args.suite == "scheduler":
        checks += [("scheduler-assertions-completed", "Scheduler enhancements passed" in output)]
    else:
        checks += [
            ("extension-completion", "[Extension] All extension tests passed" in output),
            ("extension-coverage", output.count("[Extension] Testing ") == 17),
        ]
    failures = [name for name, passed in checks if not passed]  # failures（失败项）
    for name, passed in checks:  # name（名称）, passed（是否通过）
        print(f"{'PASS' if passed else 'FAIL'}: {name}")
    print(f"ASSERTS: {len(checks)}")
    print(f"{len(checks) - len(failures)}/{len(checks)} passed")
    print(f"{len(checks) - len(failures)} passed")
    print(f"asserts={len(checks)}")
    print(json.dumps({"asserts": len(checks), "passed": len(checks) - len(failures), "failed": len(failures), "failures": failures}))
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
