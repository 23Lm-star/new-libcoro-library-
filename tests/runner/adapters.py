"""把各测试自身的输出格式归一化为 coro.test/1 结果记录。

新增测试优先直接输出 Catch2 JSON；旧测试保持原有 marker，由本文件适配，
因此迁移期间无需改动测试源码。
"""

import json


def _parse_json_after(text, marker):
    """提取 marker 之后的第一个 JSON 对象。"""
    for line in text.splitlines():
        line = line.strip()
        if line.startswith(marker):
            payload = line[len(marker):].strip()
            try:
                return json.loads(payload)
            except ValueError:
                return None
    return None


def _collect(text, marker):
    values = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith(marker):
            payload = line[len(marker):].strip()
            try:
                values.append(json.loads(payload))
            except ValueError:
                pass
    return values


def _nonzero_rc(rc):
    return rc != 0


def parse_exitcode(rc, stdout, stderr):
    if _nonzero_rc(rc):
        return "FAIL", "exit code {}".format(rc), {}, []
    return "PASS", "", {}, []


def parse_business(rc, stdout, stderr):
    combined = stdout + "\n" + stderr
    if _nonzero_rc(rc):
        return "FAIL", "exit code {}".format(rc), {}, []
    if "passed" not in combined.lower() and "pass" not in combined.lower():
        return "FAIL", "missing pass marker", {}, []
    return "PASS", "", {}, []


def parse_phaseb(rc, stdout, stderr):
    return _parse_matrix(rc, stdout, stderr, "PHASEB_JSON", "PHASEB_ACCEPTANCE_FAIL", "PHASEB_MATRIX")


def parse_iostress(rc, stdout, stderr):
    return _parse_matrix(rc, stdout, stderr, "IOSTRESS_JSON", "IOSTRESS_ACCEPTANCE_FAIL", "IOSTRESS_MATRIX")


def _parse_matrix(rc, stdout, stderr, json_marker, fail_marker, matrix_marker):
    checks = []
    metrics = {}

    samples = _collect(stdout, json_marker)
    if samples:
        metrics["samples"] = samples
        metrics["sampleCount"] = len(samples)

    soak_samples = _collect(stdout, "CORO_SOAK_JSON")
    if soak_samples:
        metrics["soak"] = soak_samples
        rss = [s.get("rssKb", 0) for s in soak_samples if s.get("rssKb")]
        if len(rss) >= 4:
            half = len(rss) // 2
            first = sorted(rss[:half])
            last = sorted(rss[len(rss) - half:])
            metrics["soakRssFirstHalfKb"] = first[len(first) // 2]
            metrics["soakRssLastHalfKb"] = last[len(last) // 2]

    acceptance = [line.strip() for line in stdout.splitlines() if line.strip().startswith(fail_marker)]
    checks.append({"name": "no acceptance failures", "pass": not acceptance})

    matrix_lines = [line.strip() for line in stdout.splitlines() if line.strip().startswith(matrix_marker)]
    matrix_pass = bool(matrix_lines) and matrix_lines[-1].endswith("PASS")
    checks.append({"name": "matrix pass", "pass": matrix_pass})

    checks.append({"name": "exit code 0", "pass": rc == 0})

    if acceptance:
        return "FAIL", acceptance[0], metrics, checks
    if _nonzero_rc(rc):
        return "FAIL", "exit code {}".format(rc), metrics, checks
    if not matrix_lines:
        return "FAIL", "missing matrix marker", metrics, checks
    if not matrix_pass:
        return "FAIL", "matrix reported FAIL", metrics, checks
    return "PASS", "", metrics, checks


def parse_c2(rc, stdout, stderr):
    payload = _parse_json_after(stdout, "C2_JSON")
    checks = [{"name": "C2_JSON present", "pass": payload is not None},
              {"name": "exit code 0", "pass": rc == 0}]
    if payload is None:
        return "FAIL", "missing C2_JSON", {}, checks
    if rc != 0:
        return "FAIL", "exit code {}".format(rc), {"sample": payload}, checks
    return "PASS", "", {"sample": payload}, checks


def _contains_failed(node):
    if isinstance(node, dict):
        if node.get("result") == "failed":
            return True
        return any(_contains_failed(value) for value in node.values())
    if isinstance(node, list):
        return any(_contains_failed(value) for value in node)
    return False


def parse_catch2_json(rc, stdout, stderr, report_path=None):
    """Catch2 --reporter json。report_path 由 runner 指定。"""
    checks = []
    metrics = {}
    data = None
    if report_path:
        try:
            with open(report_path, "r", encoding="utf-8") as handle:
                data = json.load(handle)
        except (IOError, OSError, ValueError):
            data = None

    if data is None:
        # fallback: 从 stdout 中直接解析
        stripped = stdout.strip()
        if stripped.startswith("{"):
            try:
                data = json.loads(stripped)
            except ValueError:
                data = None

    if data is None:
        return "FAIL", "unreadable Catch2 JSON report", {}, [{"name": "report readable", "pass": False}]

    # Catch2 v3 JSON reporter：根节点为 test-run，统计位于 totals。
    test_run = data.get("test-run", {})
    totals = test_run.get("totals", {})
    case_totals = totals.get("test-cases", {})
    assertion_totals = totals.get("assertions", {})

    failed_cases = int(case_totals.get("failed", 0))
    failed_assertions = int(assertion_totals.get("failed", 0))
    success = failed_cases == 0 and failed_assertions == 0

    metrics["catch2"] = {"testCases": case_totals, "assertions": assertion_totals}

    checks.append({"name": "catch2 success", "pass": success})
    checks.append({"name": "exit code 0", "pass": rc == 0})

    failures = []
    for case in test_run.get("test-cases", []):
        if _contains_failed(case.get("runs", [])):
            info = case.get("test-info", {})
            failures.append(info.get("name", "?"))

    if not success or rc != 0:
        reason = "failed cases: " + ", ".join(failures) if failures else "catch2 reported failure"
        return "FAIL", reason, metrics, checks
    return "PASS", "", metrics, checks


def parse_bench_jsonl(rc, stdout, stderr, report_path=None):
    """性能矩阵脚本：读取 run_matrix.py 写出的 JSONL，校验每条记录完整。"""
    records = []
    if report_path:
        try:
            with open(report_path, "r", encoding="utf-8") as handle:
                for line in handle:
                    line = line.strip()
                    if line:
                        records.append(json.loads(line))
        except (IOError, OSError, ValueError):
            records = []

    checks = [
        {"name": "records present", "pass": bool(records)},
        {"name": "exit code 0", "pass": rc == 0},
    ]
    if not records:
        return "FAIL", "missing bench results", {}, checks

    bad = [r for r in records if r.get("error") or not r.get("client")]
    checks.append({"name": "no record errors", "pass": not bad})

    by_model = {}
    for record in records:
        if record.get("error") or not record.get("client"):
            continue
        model = record.get("model", "?")
        entry = by_model.setdefault(model, {"qps": [], "p99": []})
        entry["qps"].append(float(record["client"].get("qps", 0)))
        entry["p99"].append(float((record["client"].get("rttUs") or {}).get("p99", 0)))

    summary = {}
    for model, values in by_model.items():
        qps = sorted(values["qps"])
        p99 = sorted(values["p99"])
        summary[model] = {
            "trials": len(qps),
            "qpsMedian": qps[len(qps) // 2],
            "p99Median": p99[len(p99) // 2],
        }
    metrics = {"bench": {"records": len(records), "models": summary}}

    if bad:
        return "FAIL", "{} invalid record(s): {}".format(len(bad), bad[0].get("error", "missing client")), metrics, checks
    if rc != 0:
        return "FAIL", "exit code {}".format(rc), metrics, checks
    return "PASS", "", metrics, checks


PARSERS = {
    "exitcode": parse_exitcode,
    "business": parse_business,
    "phaseb": parse_phaseb,
    "iostress": parse_iostress,
    "c2": parse_c2,
    "catch2_json": parse_catch2_json,
    "bench_jsonl": parse_bench_jsonl,
}


def normalize(parser_name, rc, stdout, stderr, report_path=None):
    parser = PARSERS.get(parser_name, parse_exitcode)
    if parser_name in ("catch2_json", "bench_jsonl"):
        return parser(rc, stdout, stderr, report_path)
    return parser(rc, stdout, stderr)
