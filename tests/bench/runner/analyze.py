#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
analyze.py - 汇总 JSONL：中位数、bootstrap 95% CI、相对基线比值。

  python analyze.py --in results/run.jsonl --baseline single-conn-sequential,iocp-1,thread-per-conn

输出 Markdown 表格到 stdout，并把同样的内容写到 --out（默认同名 .md）。
"""

import argparse
import json
import os
import random
import statistics
import sys

RESAMPLE = 4000


def median(xs):
    return statistics.median(xs) if xs else None


def bootstrap_ci(xs, stat=median, n=RESAMPLE, seed=12345):
    if len(xs) < 2:
        return (None, None)
    rng = random.Random(seed)
    vals = []
    for _ in range(n):
        sample = [xs[rng.randrange(len(xs))] for _ in range(len(xs))]
        v = stat(sample)
        if v is not None:
            vals.append(v)
    vals.sort()
    return vals[int(0.025 * len(vals))], vals[int(0.975 * len(vals)) - 1]


def ratio_ci(a, b, n=RESAMPLE, seed=999):
    """ratio = median(a)/median(b) 的 bootstrap CI。"""
    if len(a) < 2 or len(b) < 2:
        return (None, None)
    rng = random.Random(seed)
    vals = []
    for _ in range(n):
        sa = [a[rng.randrange(len(a))] for _ in range(len(a))]
        sb = [b[rng.randrange(len(b))] for _ in range(len(b))]
        mb = median(sb)
        if mb:
            vals.append(median(sa) / mb)
    vals.sort()
    if not vals:
        return (None, None)
    return vals[int(0.025 * len(vals))], vals[int(0.975 * len(vals)) - 1]


def fmt(v, nd=1):
    return "-" if v is None else ("%." + str(nd) + "f") % v


def load(path):
    groups = {}
    raw = []
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            rec = json.loads(line)
            raw.append(rec)
            if rec.get("error") or not rec.get("client"):
                continue
            cli = rec["client"]
            key = (rec["model"], rec["conns"], rec["msgSize"], rec.get("clientThreads"))
            groups.setdefault(key, []).append(rec)
    return groups, raw


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--in", dest="infile", required=True)
    ap.add_argument("--baseline",
                    default="single-conn-sequential,iocp-1,thread-per-conn",
                    help="comma-separated baseline models; each adds a ratio column")
    ap.add_argument("--out", default=None)
    args = ap.parse_args()

    groups, raw = load(args.infile)
    if not groups:
        print("no valid records in", args.infile)
        return 1

    rows = []
    for key in sorted(groups):
        model, conns, msg, cthreads = key
        recs = groups[key]
        qps = [float(r["client"]["qps"]) for r in recs]
        p50 = [(r["client"].get("rttUs") or {}).get("p50", 0) for r in recs]
        p99 = [(r["client"].get("rttUs") or {}).get("p99", 0) for r in recs]
        scpu = [float((r.get("server") or {}).get("serverCpuMs", 0)) for r in recs]
        ccpu = [float(r["client"].get("clientCpuMs", 0)) for r in recs]
        win = float(recs[0].get("windowS", 10.0))
        warm = float(recs[0].get("warmupS", 0.0))
        errors = sum(int(r["client"].get("errors", 0)) for r in recs)
        lo, hi = bootstrap_ci(qps)
        med = median(qps)
        # 服务端 CPU 覆盖预热+测量两段请求，而 qps 只统计测量窗口：
        # 先按 (warmup+window) 的请求量折算，再乘回 window 得到每请求成本。
        server_us = (median(scpu) * 1000.0 / (med * (win + warm))) if med else None
        rows.append({
            "model": model, "conns": conns, "msgSize": msg, "trials": len(recs),
            "qps": med, "qpsLo": lo, "qpsHi": hi,
            "p50": median(p50), "p99": median(p99),
            "serverUsPerReq": server_us,
            "clientCpu": median(ccpu),
            "errors": errors,
            "key": key,
            "qpsList": qps,
        })

    # 相对基线（同 conns/msgSize），支持多个基线：b0/b1/b2 同时对比。
    baselines = [b.strip() for b in args.baseline.split(",") if b.strip()]
    by_key = {(r["model"], r["conns"], r["msgSize"]): r for r in rows}
    for r in rows:
        r["ratios"] = {}
        for name in baselines:
            base = by_key.get((name, r["conns"], r["msgSize"]))
            if base and base["qps"] and base is not r:
                lo, hi = ratio_ci(r["qpsList"], base["qpsList"])
                r["ratios"][name] = (r["qps"] / base["qps"], lo, hi)

    header = ["model", "conns", "msg", "trials", "QPS median", "95% CI", "p50 us", "p99 us",
              "srv us/req"]
    for name in baselines:
        header.append("vs %s" % name)
    header.append("errors")

    lines = []
    lines.append("| " + " | ".join(header) + " |")
    lines.append("|" + "---|" * len(header))
    for r in rows:
        cells = [r["model"], str(r["conns"]), str(r["msgSize"]), str(r["trials"]),
                 fmt(r["qps"]), "%s-%s" % (fmt(r["qpsLo"]), fmt(r["qpsHi"])),
                 fmt(r["p50"], 0), fmt(r["p99"], 0), fmt(r["serverUsPerReq"], 2)]
        for name in baselines:
            item = r["ratios"].get(name)
            if item is None:
                cells.append("-")
            else:
                ratio, lo, hi = item
                cells.append("%.3fx (%.3f-%.3f)" % (ratio, lo, hi) if lo is not None
                             else "%.3fx" % ratio)
        cells.append(str(r["errors"]))
        lines.append("| " + " | ".join(cells) + " |")

    text = "\n".join(lines)
    print(text)

    out = args.out or os.path.splitext(args.infile)[0] + ".md"
    with open(out, "w", encoding="utf-8") as f:
        f.write(text + "\n")
    print("\nwrote", out)

    bad = [r for r in raw if r.get("error")]
    if bad:
        print("\n%d failed/invalid records (excluded)" % len(bad), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
