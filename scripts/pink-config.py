"""Config precedence + dump (cluster E, round 3).

    python -I scripts/pink-config.py --dump [--settings <file>] [--launcher <file>]
    python -I scripts/pink-config.py --get LEONIDA_MAX_VRAM_MB

Precedence (the ACTUAL precedence — runtime/src/config_dump.h implements
the same order, and scripts/windows-boot/boot.ps1 merges in the same order;
the three must agree):
  1. explicit operator overrides (boot.ps1 -SetEnv / trailing KEY=VALUE)
  2. pink-settings.txt (saved settings; next to launcher_config.json)
  3. shell environment (operator shell vars + launcher_config.json profile,
     which the launcher exports into the shell)
  4. boot.ps1's built-in defaults (not read here — see the --dump note)
  5. the runtime's compiled-in defaults (lowest)

pink-settings.txt format: one KEY=VALUE per line, `#` comments, blank lines
ignored. Saved settings win over launcher defaults (the fork's pattern:
apps/victory/src/play.rs:440-530 merges launcher options + saved menu
settings, saved menu wins). The in-game menu is DEFERRED — this is the
settings-file pattern only; the file is edited by hand or by the launcher.

--dump prints the resolved config ("which settings was that run on?").
boot.ps1's built-in defaults are not parsed here: boot.ps1 prints its own
effective env ([boot] env lines) at launch, which is the same answer from
the launcher's side. This tool resolves layers 1-3, which are the layers
that change between runs.
"""

import argparse
import json
import os
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_SETTINGS = os.path.join(REPO_ROOT, "pink-settings.txt")
DEFAULT_LAUNCHER = os.path.join(REPO_ROOT, "launcher_config.json")

# Keys this tool resolves. The full env is printed by boot.ps1 at launch;
# these are the settings that change between runs and the ones the report
# names. Unknown keys in pink-settings.txt are still honoured (they pass
# through verbatim) — this list only bounds the --dump output.
KNOWN_KEYS = (
    "LEONIDA_MAX_VRAM_MB", "LEONIDA_MAX_HOST_RAM_MB", "LEONIDA_TITLE_MEMORY_MB",
    "LEONIDA_FSR", "LEONIDA_PRESENT_NO_TEAR", "LEONIDA_FRAME_PACING",
    "LEONIDA_COMPUTE_COMPILE_WORKERS", "LEONIDA_GRAPHICS_COMPILE_WORKERS",
    "LEONIDA_AMBIENT", "LEONIDA_AMBIENT_CHROMA_SCRUB",
    "LEONIDA_EARLY_DEPTH", "LEONIDA_TEXTURE_NO_WAIT", "LEONIDA_MOVIE_GATE",
    "LEONIDA_AB", "LEONIDA_KEYS", "LEONIDA_KEYS_FILE", "LEONIDA_KEYS_FROM",
    "LEONIDA_POKE", "LEONIDA_STACKS_AT_KILL", "LEONIDA_CRASH_DUMP_RANGES",
    "LEONIDA_FAULT_BOOK", "LEONIDA_KEEP_AWAKE", "LEONIDA_FRAME_INTERVAL_US",
    "LEONIDA_TITLE_FILL_QUEUE_MAX", "LEONIDA_HANG_EXIT_S",
)


def read_settings_file(path):
    """{key: (value, source-line)} for a pink-settings.txt file."""
    table = {}
    if not path or not os.path.isfile(path):
        return table
    with open(path, encoding="utf-8") as stream:
        for lineno, line in enumerate(stream, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            if "=" not in line:
                raise ValueError("%s:%d: not KEY=VALUE: %r" % (path, lineno, line))
            key, value = line.split("=", 1)
            table[key.strip()] = value.strip()
    return table


def read_launcher_profile(path):
    """(active profile name, {key: value}) from launcher_config.json."""
    with open(path, encoding="utf-8") as stream:
        data = json.load(stream)
    active = data.get("ActiveProfile", "")
    profile = data.get("Profiles", {}).get(active, {})
    return active, dict(profile.get("Env", {}))


def resolve(env, settings, launcher):
    """Resolved {key: (value, source)}.

    Precedence: settings file > shell env (incl. launcher profile) >
    launcher profile. Explicit boot.ps1 overrides (-SetEnv / KEY=VALUE)
    sit above all of these but are not visible to this script — they are
    applied by boot.ps1 after the layers here.
    """
    resolved = {}
    for key, value in launcher.items():
        resolved[key] = (value, "launcher_config.json")
    for key, value in env.items():
        if key.startswith("LEONIDA_"):
            resolved[key] = (value, "environment")
    for key, value in settings.items():
        resolved[key] = (value, "pink-settings.txt")
    return resolved


def main(argv=None):
    parser = argparse.ArgumentParser(description="Dump Pink's active config.")
    parser.add_argument("--settings", default=DEFAULT_SETTINGS)
    parser.add_argument("--launcher", default=DEFAULT_LAUNCHER)
    parser.add_argument("--dump", action="store_true")
    parser.add_argument("--get", default=None, help="print one resolved key")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    settings = read_settings_file(args.settings) if os.path.isfile(args.settings) else {}
    if os.path.isfile(args.launcher):
        profile_name, launcher = read_launcher_profile(args.launcher)
    else:
        profile_name, launcher = "", {}
    resolved = resolve(dict(os.environ), settings, launcher)
    if args.get:
        value, source = resolved.get(args.get, ("", "unset"))
        print("%s=%s (%s)" % (args.get, value, source))
        return 0 if value else 1
    if args.json:
        print(json.dumps({"profile": profile_name,
                          "resolved": {k: {"value": v, "source": s}
                                       for k, (v, s) in sorted(resolved.items())}},
                         indent=2))
        return 0
    print("active profile: %s" % (profile_name or "(none)"))
    print("precedence: boot.ps1 -SetEnv/KEY=VALUE > pink-settings.txt > env (incl. launcher profile) > launcher_config.json > boot.ps1 defaults")
    for key in sorted(resolved):
        value, source = resolved[key]
        print("%-38s = %-12s (%s)" % (key, value, source))
    return 0


if __name__ == "__main__":
    sys.exit(main())
