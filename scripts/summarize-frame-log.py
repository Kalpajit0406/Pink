"""Summarize Pink diagnostic run logs: medians, not means.

    python -I scripts/summarize-frame-log.py <Name>.log [--ab] [--json]

Parses the line shapes Pink's runtime actually writes (not the fork's —
the fork's summarizer parses VIctory frame lines; Pink's lines are different):

- frame-pacing summaries: ``p50_us=.. p95_us=.. p99_us=..`` plus
  ``latency_p50_us=..`` (runtime/src/frame_pacer.h, tools/boot_trace.py)
- A/B phase lines: ``[rt] ab: phase N bits B on [...]: F frames, mean M ms,
  median D, p90 P, ... draws/frame`` (runtime/src/ab_harness.h)
- SOTM snapshots: ``texture_vram 5512``, ``rendertarget_vram 1874``,
  ``commit_total_mb 38133``, ``phys_avail_mb 1418`` (run132 shape)
- staging worker lines: ``title texture fill worker: F filled, S skipped,
  R refused by the queue cap in T s, Q queued``
- PresentX counts: lines ending in `` ok`` / `` failed``

Reports MEDIANS (the same run's fps average read 7.76 where its median read
2.44 in the fork — means mislead on spiky frame times), plus texture-queue
room, budgets and uploads. Standard library only; no game files.
"""

import argparse
import json
import re
import sys
from statistics import median

PACING = re.compile(
    r"p50_us=(\d+) p95_us=(\d+) p99_us=(\d+)"
    r"(?:.*?latency_p50_us=(\d+) latency_p95_us=(\d+) latency_p99_us=(\d+))?")
AB = re.compile(
    r"\[rt\] ab: phase (\d+) bits (\d+) on \[(.*?)\]: (\d+) frames, "
    r"mean ([\d.]+) ms, median ([\d.]+), p90 ([\d.]+), ([\d.]+) draws/frame")
SOTM = re.compile(
    r"texture_vram (\d+).*?rendertarget_vram (\d+)"
    r"(?:.*?commit_total_mb (\d+))?(?:.*?phys_avail_mb (\d+))?")
FILLER = re.compile(
    r"title texture fill worker: (\d+) filled, (\d+) skipped, (\d+) refused "
    r"by the queue cap in ([\d.]+) s, (\d+) queued")
PRESENT_OK = re.compile(r"XboxPresentation::PresentX.* ok\s*$")
PRESENT_FAIL = re.compile(r"XboxPresentation::PresentX.* failed\s*$")


def summarize(lines):
    """Medians + counts over an iterable of log lines."""
    pacing, latency = [], []
    phases = []
    texture_vram, rendertarget_vram, commit_total, phys_avail = [], [], [], []
    filled = skipped = refused = queued_max = 0
    present_ok = present_failed = 0
    for line in lines:
        m = PACING.search(line)
        if m:
            pacing.append(tuple(map(int, m.groups()[:3])))
            if m.group(4):
                latency.append(tuple(map(int, m.groups()[3:6])))
            continue
        m = AB.search(line)
        if m:
            phases.append({
                "phase": int(m.group(1)), "bits": int(m.group(2)),
                "on": m.group(3).split() if m.group(3).strip() else [],
                "frames": int(m.group(4)), "mean_ms": float(m.group(5)),
                "median_ms": float(m.group(6)), "p90_ms": float(m.group(7)),
                "draws_per_frame": float(m.group(8)),
            })
            continue
        m = SOTM.search(line)
        if m:
            texture_vram.append(int(m.group(1)))
            rendertarget_vram.append(int(m.group(2)))
            if m.group(3):
                commit_total.append(int(m.group(3)))
            if m.group(4):
                phys_avail.append(int(m.group(4)))
            continue
        m = FILLER.search(line)
        if m:
            filled += int(m.group(1))
            skipped += int(m.group(2))
            refused += int(m.group(3))
            queued_max = max(queued_max, int(m.group(5)))
            continue
        if PRESENT_OK.search(line):
            present_ok += 1
        elif PRESENT_FAIL.search(line):
            present_failed += 1
    result = {
        "pacing_samples": len(pacing),
        "present_ok": present_ok,
        "present_failed": present_failed,
        "filler": {"filled": filled, "skipped": skipped, "refused": refused,
                   "queued_max": queued_max},
    }
    if pacing:
        result["frame_us"] = {
            "p50_median": median([p[0] for p in pacing]),
            "p95_median": median([p[1] for p in pacing]),
            "p99_median": median([p[2] for p in pacing]),
        }
    if latency:
        result["latency_us"] = {
            "p50_median": median([p[0] for p in latency]),
            "p95_median": median([p[1] for p in latency]),
            "p99_median": median([p[2] for p in latency]),
        }
    if texture_vram:
        result["vram_mb"] = {
            "texture_median": median(texture_vram),
            "texture_max": max(texture_vram),
            "rendertarget_median": median(rendertarget_vram),
        }
    if commit_total:
        result["commit_mb"] = {"total_median": median(commit_total)}
    if phys_avail:
        result["phys_avail_mb"] = {"median": median(phys_avail), "min": min(phys_avail)}
    if phases:
        result["ab_phases"] = phases
    return result


def render(result):
    lines = ["== frame-log summary =="]
    lines.append("pacing samples: %d" % result["pacing_samples"])
    if "frame_us" in result:
        f = result["frame_us"]
        lines.append("frame interval us (median of p50/p95/p99): %s / %s / %s" % (
            f["p50_median"], f["p95_median"], f["p99_median"]))
    if "latency_us" in result:
        f = result["latency_us"]
        lines.append("origin-to-present us (median of p50/p95/p99): %s / %s / %s" % (
            f["p50_median"], f["p95_median"], f["p99_median"]))
    if "vram_mb" in result:
        v = result["vram_mb"]
        lines.append("texture VRAM MB: median %s, max %s; rendertarget median %s MB" % (
            v["texture_median"], v["texture_max"], v["rendertarget_median"]))
    if "commit_mb" in result:
        lines.append("commit total MB (median): %s" % result["commit_mb"]["total_median"])
    if "phys_avail_mb" in result:
        lines.append("phys avail MB: median %s, min %s" % (
            result["phys_avail_mb"]["median"], result["phys_avail_mb"]["min"]))
    f = result["filler"]
    lines.append("staging fills: %d filled, %d skipped, %d refused by the queue cap; "
                 "max queued %d" % (f["filled"], f["skipped"], f["refused"], f["queued_max"]))
    lines.append("presents: %d ok, %d failed" % (result["present_ok"], result["present_failed"]))
    if "ab_phases" in result:
        lines.append("A/B phases:")
        for p in result["ab_phases"]:
            lines.append("  phase %(phase)d bits %(bits)d on [%(on)s]: %(frames)d frames, "
                         "median %(median_ms).1f ms, p90 %(p90_ms).1f, %(draws_per_frame).0f draws/frame"
                         % {"on": " ".join(p["on"]), **p})
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", help="Pink run log (<OutDir>/<Name>.log)")
    parser.add_argument("--json", action="store_true", help="emit JSON instead of text")
    args = parser.parse_args(argv)
    with open(args.log, encoding="utf-8", errors="replace") as stream:
        result = summarize(stream)
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print(render(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())
