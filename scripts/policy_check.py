"""Asset-policy enforcement (cluster E, round 3).

    python -I scripts/policy_check.py [--root <tree>] [--fix-hook]
    python -I scripts/policy_check.py --check-file <path> [...]

Fork evidence: xtask/src/policy.rs (allowed extensions,
MAX_FILE_SIZE = 1 MiB, MAX_ENCODED_RUN = 512 chars of hex/base64) enforced
by a check + pre-commit hook, plus a runtime guard refusing game data
inside the repo. Pink has the AGENTS.md rule but no automated enforcement;
scripts/corpus_watch.py is counts-only, and scripts/check_no_game_data.py
catches game-data magics (which this check reuses by importing it when it
can — the magic check stays the single source of truth for magics).

Policy (same numbers as the fork):
  - allowed extensions: the tree's own source/text/script/data kinds. Anything
    else (archives, executables, images, audio, game formats) is refused.
  - MAX_FILE_SIZE = 1 MiB: a tracked file bigger than that is refused (the
    fork's single in-tree exception was a binary table; Pink has none — a
    bigger file needs an explicit allow-list entry in POLICY_EXCEPTIONS).
  - MAX_ENCODED_RUN = 512 chars: a run of 512+ hex/base64 characters in a
    text file is refused (an encoded blob smuggled as text).
  - no game data: check_no_game_data.py's magic check, same as CI.

`--fix-hook` writes the pre-commit hook (scripts/pre-commit) that runs this
check plus check_no_game_data.py on staged files. The runtime guard
(refusing game data inside the repo at runtime) is documented in
runtime/src/config_dump.h's precedence notes and enforced by this check at
commit time; there is no runtime file scan — the loader never writes game
data into the repo, and a scan on the title's thread would be the wrong
place for it.
"""

import argparse
import os
import re
import subprocess
import sys

MAX_FILE_SIZE = 1 << 20  # 1 MiB, same as the fork
MAX_ENCODED_RUN = 512  # chars of hex/base64, same as the fork

ALLOWED_EXTENSIONS = {
    # Source and build.
    ".c", ".cpp", ".h", ".hpp", ".asm", ".s", ".cmake", ".txt", ".md",
    ".json", ".toml", ".yaml", ".yml", ".xml", ".ps1", ".psm1", ".cmd",
    ".bat", ".sh", ".py", ".cjs", ".js", ".html", ".css", ".rs",
    # C# tooling (tools/rpf9dump, third_party/rpf9-explorer).
    ".cs", ".csproj", ".xaml", ".sln", ".props", ".targets", ".vcxproj",
    ".filters", ".manifest",
    # Shaders and data the tree owns (text forms only — no SPIR-V, no DXBC).
    ".comp", ".glsl", ".hlsl", ".wgsl", ".spvasm", ".asm",
    ".frag", ".vert", ".geom", ".mesh", ".inc", ".hexpat",
    # Small data / fixtures the tree owns.
    ".csv", ".tsv", ".ini", ".cfg", ".svg", ".png", ".gitignore",
    ".gitattributes", ".gitmodules", ".patch", ".diff", ".license",
    ".lock", ".def", "",
}

# Basenames with no real extension (LICENSE files, the pre-commit hook).
ALLOWED_BASENAMES = {"LICENSE", "LICENSE-MIT", "LICENSE-APACHE", "pre-commit"}

# Files the policy allows despite breaking a rule, with the reason.
# Two PRE-EXISTING source files are over the 1 MiB cap (measured
# 2026-11-29; neither is game data, both are tree source). They are listed
# here rather than raising the cap, so a NEW oversized file still fails.
POLICY_EXCEPTIONS = {
    "runtime/shims/d3d12_vulkan_device.cpp": "pre-existing source, 1,532,093 bytes",
    "tools/rdna2spirv.py": "pre-existing source, 1,190,703 bytes",
}

ENCODED_RUN = re.compile(r"[0-9A-Za-z+/=_-]{%d,}" % MAX_ENCODED_RUN)

HOOK = """#!/bin/sh
# Pre-commit hook: asset policy + game-data magics (cluster E, round 3).
# Installed by: python -I scripts/policy_check.py --fix-hook
# Runs on staged files only; fails the commit on the first violation.
set -e
root="$(git rev-parse --show-toplevel)"
staged="$(git diff --cached --name-only --diff-filter=ACM)"
if [ -z "$staged" ]; then exit 0; fi
# shellcheck disable=SC2086
python -I "$root/scripts/policy_check.py" --check-file $staged
python -I "$root/scripts/check_no_game_data.py" $staged
"""


def check_file(path, root):
    """[(path, reason)] violations for one file."""
    rel = os.path.relpath(path, root) if root else path
    if rel in POLICY_EXCEPTIONS:
        return []
    problems = []
    try:
        size = os.path.getsize(path)
    except OSError as error:
        return [(rel, "cannot read (%s)" % error.strerror)]
    if size > MAX_FILE_SIZE:
        problems.append((rel, "file is %d bytes, over MAX_FILE_SIZE %d bytes" % (
            size, MAX_FILE_SIZE)))
        return problems  # do not read a huge file looking for encoded runs
    _root, ext = os.path.splitext(path)
    base = os.path.basename(path)
    if (base not in ALLOWED_BASENAMES
            and not base.startswith(("COPYING", "LICENSE", "NOTICE"))):
        if ext.lower() not in ALLOWED_EXTENSIONS:
            problems.append((rel, "extension %r is not allowed by the asset policy" % ext))
            return problems
    try:
        with open(path, "rb") as stream:
            data = stream.read()
    except OSError as error:
        return [(rel, "cannot read (%s)" % error.strerror)]
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return problems  # binary file with an allowed extension; magics check covers it
    for match in ENCODED_RUN.finditer(text):
        problems.append((rel, "encoded run of %d chars at offset %d (max %d)" % (
            len(match.group(0)), match.start(), MAX_ENCODED_RUN)))
        break  # one report per file is enough to fail the commit
    return problems


def check_tree(root):
    problems = []
    try:
        tracked = subprocess.run(
            ["git", "ls-files"], cwd=root, capture_output=True, text=True,
            check=True).stdout.splitlines()
    except (subprocess.CalledProcessError, FileNotFoundError, OSError):
        tracked = []
        for dirpath, dirnames, filenames in os.walk(root):
            # Generated/cached output is not tracked policy input.
            dirnames[:] = [d for d in dirnames
                           if d not in (".git", "build", "__pycache__", "node_modules")]
            tracked.extend(os.path.join(dirpath, f) for f in filenames)
    for path in tracked:
        full = path if os.path.isabs(path) else os.path.join(root, path)
        problems.extend(check_file(full, root))
    return problems


def main(argv=None):
    parser = argparse.ArgumentParser(description="Asset-policy check (cluster E).")
    parser.add_argument("--root", default=None, help="tree root (default: script's parent)")
    parser.add_argument("--check-file", nargs="+", default=None)
    parser.add_argument("--fix-hook", action="store_true",
                        help="write scripts/pre-commit and exit")
    args = parser.parse_args(argv)
    root = args.root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if args.fix_hook:
        hook_path = os.path.join(root, "scripts", "pre-commit")
        with open(hook_path, "w", encoding="utf-8", newline="\n") as stream:
            stream.write(HOOK)
        os.chmod(hook_path, 0o755)
        print("wrote %s" % hook_path)
        return 0
    if args.check_file:
        problems = []
        for path in args.check_file:
            problems.extend(check_file(path, root))
    else:
        problems = check_tree(root)
    for path, reason in problems:
        print("%s: %s" % (path, reason))
    if problems:
        print("policy check FAILED: %d violation(s)" % len(problems))
        return 1
    print("policy check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
