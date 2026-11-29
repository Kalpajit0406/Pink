"""Compare two Pink runs, medians with a 3% noise threshold (cluster E, round 3).

    python -I scripts/compare-runs.py <runA.log> <runB.log> [--json]
    python -I scripts/compare-runs.py --csv pink-runs.csv <runA> <runB>

Fork evidence: the rig launcher's -Compare (docs/rig-launcher.md): medians
with a 3% noise threshold and commit-consumed numbers. A difference smaller
than 3% is noise, not a result — setting changes are measured, not guessed.

Each run is a Pink run log (<OutDir>/<Name>.log); the comparison reuses
summarize-frame-log.py's medians (frame p50/p95/p99, texture VRAM, presents,
staging fills) and reports, per metric, the two medians, the percentage
change, and the verdict (better / worse / noise). --csv mode reads the two
run names out of pink-runs.csv (written by boot.ps1) and compares their log
paths from the same file.
"""

import argparse
import csv
import json
import os
import sys

import importlib.util

_spec = importlib.util.spec_from_file_location(
    "summarize_frame_log",
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "summarize-frame-log.py"))
_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_mod)
summarize = _mod.summarize  # stdlib-only sibling (hyphenated name: loaded by path)

NOISE_THRESHOLD = 0.03  # 3%: below this a difference is noise, not a result


def compare_metric(name, a, b, lower_is_better=True):
    """(name, a, b, change_pct, verdict). None values mean the metric is absent."""
    if a is None or b is None:
        return {"metric": name, "a": a, "b": b, "change_pct": None,
                "verdict": "missing"}
    if a == 0:
        change = None
        verdict = "missing" if b == 0 else ("better" if (b < 0) == lower_is_better else "worse")
        return {"metric": name, "a": a, "b": b, "change_pct": change, "verdict": verdict}
    change = (b - a) / a
    if abs(change) < NOISE_THRESHOLD:
        verdict = "noise"
    elif (change < 0) == lower_is_better:
        verdict = "better"
    else:
        verdict = "worse"
    return {"metric": name, "a": a, "b": b, "change_pct": round(change * 100, 1),
            "verdict": verdict}


def compare_logs(path_a, path_b):
    with open(path_a, encoding="utf-8", errors="replace") as stream:
        ra = summarize(stream)
    with open(path_b, encoding="utf-8", errors="replace") as stream:
        rb = summarize(stream)
    fa = ra.get("frame_us", {})
    fb = rb.get("frame_us", {})
    va = ra.get("vram_mb", {})
    vb = rb.get("vram_mb", {})
    rows = [
        compare_metric("frame p50 us (median)", fa.get("p50_median"), fb.get("p50_median")),
        compare_metric("frame p95 us (median)", fa.get("p95_median"), fb.get("p95_median")),
        compare_metric("frame p99 us (median)", fa.get("p99_median"), fb.get("p99_median")),
        compare_metric("texture VRAM MB (median)", va.get("texture_median"), vb.get("texture_median")),
        compare_metric("texture VRAM MB (max)", va.get("texture_max"), vb.get("texture_max")),
        compare_metric("presents ok", ra.get("present_ok"), rb.get("present_ok"),
                       lower_is_better=False),
        compare_metric("presents failed", ra.get("present_failed"), rb.get("present_failed")),
        compare_metric("staging refused", ra["filler"]["refused"], rb["filler"]["refused"]),
    ]
    return {"run_a": os.path.basename(path_a), "run_b": os.path.basename(path_b),
            "rows": rows}


def main(argv=None):
    parser = argparse.ArgumentParser(description="Compare two Pink runs (3% noise threshold).")
    parser.add_argument("run_a", help="first run log, or run name with --csv")
    parser.add_argument("run_b", help="second run log, or run name with --csv")
    parser.add_argument("--csv", default=None, help="pink-runs.csv to resolve run names")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    path_a, path_b = args.run_a, args.run_b
    if args.csv:
        with open(args.csv, newline="", encoding="utf-8") as stream:
            rows = {row["name"]: row for row in csv.DictReader(stream)}
        for name, which in ((args.run_a, "a"), (args.run_b, "b")):
            if name not in rows:
                print("no run named %r in %s" % (name, args.csv))
                return 2
        path_a, path_b = rows[args.run_a]["log"], rows[args.run_b]["log"]
    result = compare_logs(path_a, path_b)
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print("== %s vs %s (3%% noise threshold) ==" % (result["run_a"], result["run_b"]))
        for row in result["rows"]:
            change = ("%.1f%%" % row["change_pct"]) if row["change_pct"] is not None else "n/a"
            print("  %-28s %10s -> %10s  %8s  %s" % (
                row["metric"], row["a"], row["b"], change, row["verdict"]))
    worse = [r for r in result["rows"] if r["verdict"] == "worse"]
    return 1 if worse else 0


if __name__ == "__main__":
    sys.exit(main())
