"""Self-check CLI that names the missing file (cluster E, round 3).

    python -I scripts/pink-check.py [--streamline-dir DIR] [--fsr-dir DIR]
                                     [--cache-dir DIR] [--json]

Fork lesson (findings.md): the check said "DLSS NOT supported ... feature
missing" against a folder that had sl.dlss_g.dll but no sl.dlss.dll or
nvngx_dlss.dll; the check should have named the missing file. This check
verifies each round-2/round-3 prerequisite file exists and NAMES the missing
one, with where it comes from.

Prerequisites (grounded in the tree, not guessed):
  Streamline 2.14.16 (runtime/src/dlss_route.h): sl.interposer.dll,
    sl.common.dll, sl.dlss.dll, plus the NGX runtime DLLs (nvngx_dlss.dll).
    Searched next to gta6rt.exe, then LEONIDA_STREAMLINE_DIR.
    NGX identity: LEONIDA_DLSS_PROJECT_ID (Pink's own UUID — the fork's
    §0 answer: application_id 0 + own UUID + engine CUSTOM; never copy the
    fork's UUID, never vendor the DLLs).
  FSR3 frame generation (Vulkan backend): amd_fidelityfx_loader_vk.dll,
    amd_fidelityfx_framegeneration_vk.dll in the FSR dir.
  DXC: dxc.exe on PATH or %VULKAN_SDK%/Bin/dxc.exe (shader compilation).
  Pipeline journal: gr-* files in the pipeline cache dir
    (LEONIDA_PIPELINE_CACHE_DIR or <runs>/../pipeline-cache).

Exit 0 when everything needed for the requested checks is present, 1 when
anything is missing. A missing DLSS file does not fail the FSR-only checks:
each group reports on its own, so the operator sees which path is ready.
"""

import argparse
import json
import os
import shutil
import sys

STREAMLINE_DLLS = ("sl.interposer.dll", "sl.common.dll", "sl.dlss.dll",
                   "nvngx_dlss.dll")
# DLSS frame generation needs these too, but only on RTX 40/50 hardware
# (runtime/src/dlss_route.h: DLSS-G is blocked on this RTX 3050 machine);
# they are reported separately, never as a failure for this machine.
DLSS_FG_DLLS = ("sl.dlss_g.dll", "sl.reflex.dll")
FSR_DLLS = ("amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_framegeneration_vk.dll")


def find_in_dirs(name, dirs):
    for directory in dirs:
        if not directory:
            continue
        path = os.path.join(directory, name)
        if os.path.isfile(path):
            return path
    return None


def check_group(label, wanted, dirs, required=True):
    """(label, [(name, found-path-or-None)], ok)."""
    found = [(name, find_in_dirs(name, dirs)) for name in wanted]
    ok = all(path is not None for _name, path in found) if required else True
    return {"group": label, "required": required, "files": [
        {"name": name, "found": path is not None, "path": path}
        for name, path in found], "ok": ok}


def main(argv=None):
    parser = argparse.ArgumentParser(description="Name the missing prerequisite file.")
    parser.add_argument("--streamline-dir", default=os.environ.get("LEONIDA_STREAMLINE_DIR", ""))
    parser.add_argument("--fsr-dir", default=os.environ.get("LEONIDA_FSR_DIR", ""))
    parser.add_argument("--cache-dir", default=os.environ.get("LEONIDA_PIPELINE_CACHE_DIR", ""))
    parser.add_argument("--exe-dir", default="", help="directory holding gta6rt.exe")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)

    sl_dirs = [d for d in (args.exe_dir, args.streamline_dir) if d]
    groups = [check_group("streamline (DLSS SR)", STREAMLINE_DLLS, sl_dirs)]
    fg = check_group("streamline (DLSS FG, RTX 40/50 only)", DLSS_FG_DLLS, sl_dirs,
                     required=False)
    groups.append(fg)
    fsr_dirs = [d for d in (args.fsr_dir,) if d]
    if fsr_dirs:
        groups.append(check_group("FSR3 frame generation (Vulkan)", FSR_DLLS, fsr_dirs))
    else:
        groups.append({"group": "FSR3 frame generation (Vulkan)", "files": [
            {"name": name, "found": False, "path": None,
             "note": "no FSR dir given (--fsr-dir or LEONIDA_FSR_DIR)"} for name in FSR_DLLS],
            "ok": False})

    dxc = shutil.which("dxc")
    if not dxc and os.environ.get("VULKAN_SDK"):
        candidate = os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe")
        dxc = candidate if os.path.isfile(candidate) else None
    groups.append({"group": "DXC (shader compilation)", "required": True, "files": [
        {"name": "dxc.exe", "found": dxc is not None, "path": dxc,
         "note": "not on PATH and no %VULKAN_SDK%/Bin/dxc.exe"}], "ok": dxc is not None})

    journal_ok, journal_note = False, ""
    cache_dirs = [d for d in (args.cache_dir,) if d]
    for directory in cache_dirs:
        if os.path.isdir(directory):
            entries = [f for f in os.listdir(directory) if f.startswith("gr-")]
            if entries:
                journal_ok = True
                journal_note = "%d gr-* journal file(s) in %s" % (len(entries), directory)
                break
            journal_note = "no gr-* journal files in %s" % directory
    if not cache_dirs:
        journal_note = "no pipeline cache dir given (--cache-dir or LEONIDA_PIPELINE_CACHE_DIR)"
    groups.append({"group": "pipeline journal (gr-)", "required": True, "files": [
        {"name": "gr-*", "found": journal_ok, "path": None, "note": journal_note}],
        "ok": journal_ok})

    project_id = os.environ.get("LEONIDA_DLSS_PROJECT_ID", "")
    groups.append({"group": "NGX identity", "required": False, "files": [
        {"name": "LEONIDA_DLSS_PROJECT_ID (Pink's own UUID; app ID 0 + engine CUSTOM)",
         "found": bool(project_id), "path": None,
         "note": "unset: the route stays FSR4" if not project_id else "set"}],
        "ok": True})  # identity missing is a fallback to FSR4, not a failure

    overall = all(g["ok"] for g in groups if g["group"] != "NGX identity")
    if args.json:
        print(json.dumps({"groups": groups, "ok": overall}, indent=2))
        return 0 if overall else 1
    for group in groups:
        if group["ok"] and all(f["found"] for f in group["files"]):
            status = "OK"
        elif not group.get("required", True):
            status = "INFO (not required on this machine)"
        else:
            status = "MISSING"
        print("== %s: %s" % (group["group"], status))
        for f in group["files"]:
            if f["found"]:
                print("  ok       %s%s" % (f["name"], (" (%s)" % f["path"]) if f.get("path") else ""))
            else:
                print("  MISSING  %s%s" % (f["name"],
                      (" — %s" % f["note"]) if f.get("note") else
                      (" — expected in: %s" % ", ".join(sl_dirs) if sl_dirs else "")))
    if not overall:
        print("pink-check FAILED: fetch the missing file(s) from the vendor "
              "(never vendor DLLs in the repo); see runtime/src/dlss_route.h")
        return 1
    print("pink-check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
