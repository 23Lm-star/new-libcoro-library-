"""结果汇总：读取 results.jsonl，输出 Markdown 或结构化数据。"""

import json
import os

_FIELDS = ("case", "category", "config", "verdict", "durationMs", "reason", "log")


def load_records(source):
    """source 可以是本次运行目录，或某个 jsonl 文件。"""
    path = source
    if os.path.isdir(source):
        path = os.path.join(source, "results.jsonl")
    records = []
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            line = line.strip()
            if line:
                records.append(json.loads(line))
    return records


def _count(records, field):
    counts = {}
    for record in records:
        key = record.get(field, "")
        counts[key] = counts.get(key, 0) + 1
    return counts


def _verdict_count(records, verdict):
    return sum(1 for record in records if record.get("verdict") == verdict)


def _soak_rows(records):
    rows = []
    for record in records:
        metrics = record.get("metrics") or {}
        samples = metrics.get("soak") or []
        if not samples:
            continue
        rss = [s.get("rssKb", 0) for s in samples if s.get("rssKb")]
        first = metrics.get("soakRssFirstHalfKb")
        last = metrics.get("soakRssLastHalfKb")
        if first is None and rss:
            first = rss[0]
            last = rss[-1]
        rows.append({
            "case": record.get("case", ""),
            "verdict": record.get("verdict", ""),
            "samples": len(samples),
            "first": first,
            "last": last,
            "delta": (last - first) if (first is not None and last is not None) else None,
        })
    return rows


def render_markdown(records, source="", run_dir=None):
    lines = []
    if source:
        lines.append("# libcoro test report\n")
        lines.append("- source: `{}`".format(source))
    total = len(records)
    failed = total - _verdict_count(records, "PASS")
    lines.append("- total: {}  pass: {}  fail/timeout: {}".format(total, total - failed, failed))
    lines.append("")

    by_category = _count(records, "category")
    if by_category:
        lines.append("## By category\n")
        lines.append("| category | cases |")
        lines.append("|---|---|")
        for category in sorted(by_category):
            lines.append("| {} | {} |".format(category, by_category[category]))
        lines.append("")

    lines.append("## Cases\n")
    lines.append("| case | category | config | verdict | ms | reason |")
    lines.append("|---|---|---|---|---|---|")
    for record in records:
        reason = (record.get("reason") or "").replace("|", "/")
        lines.append("| {} | {} | {} | {} | {} | {} |".format(
            record.get("case", ""), record.get("category", ""), record.get("config", ""),
            record.get("verdict", ""), record.get("durationMs", ""), reason))
    lines.append("")

    soak_rows = _soak_rows(records)
    if soak_rows:
        lines.append("## Soak samples\n")
        lines.append("| case | verdict | samples | RSS first KB | RSS last KB | delta KB |")
        lines.append("|---|---|---|---|---|---|")
        for row in soak_rows:
            lines.append("| {} | {} | {} | {} | {} | {} |".format(
                row["case"], row["verdict"], row["samples"],
                "-" if row["first"] is None else row["first"],
                "-" if row["last"] is None else row["last"],
                "-" if row["delta"] is None else row["delta"]))
        lines.append("")

    retried = [record for record in records if record.get("retried")]
    if retried:
        lines.append("## Retried cases\n")
        for record in retried:
            lines.append("- **{}**: attempts {}, first failures: {}".format(
                record.get("case", ""), record.get("attempts", "?"),
                "; ".join(f.get("reason", "") for f in record.get("priorFailures", []))))
        lines.append("")

    failures = [record for record in records if record.get("verdict") != "PASS"]
    if failures:
        lines.append("## Failures\n")
        for record in failures:
            lines.append("- **{}** ({}): {} — log `{}`".format(
                record.get("case", ""), record.get("verdict", ""),
                record.get("reason", "") or "no reason", record.get("log", "")))
        lines.append("")

    if run_dir and os.path.isfile(os.path.join(run_dir, "PERF_REPORT.md")):
        lines.append("## Performance report\n")
        lines.append("- `PERF_REPORT.md` (same directory)")
        lines.append("")

    return "\n".join(lines)
