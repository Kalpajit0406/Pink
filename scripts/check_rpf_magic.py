"""RPF-magic pre-start check (cluster E, round 3).

    python -I scripts/check_rpf_magic.py <game-dir> [<game-dir> ...]

Every .rpf archive must start with bytes 9FPR. A paused/resumed download
leaves zero-filled blocks, and the title's package mounts then stop at
+0x2237178/+0x2237320 (fork docs/crash-addresses.md) — or at +0x29defb1 for
the zero-filled blocks themselves. This is the same rule as
make_game.py::rpf_magic_mismatches (the intake verification); the two must
agree, and tests/test_cluster_e.py pins that agreement on fixtures.
Only the first four bytes of each .rpf are read. Exit 0 when every .rpf
starts with 9FPR, 1 otherwise. boot.ps1's pre-flight runs this before
launching the game.
"""

import os
import sys

RPF_MAGIC = b"9FPR"


def check_dir(game):
    """[messages] for .rpf files in `game` whose first four bytes are not 9FPR."""
    try:
        names = sorted(os.listdir(game))
    except OSError as error:
        return ["Cannot list %s (%s)." % (game, error.strerror)]
    problems = []
    for name in names:
        if not name.lower().endswith(".rpf"):
            continue
        path = os.path.join(game, name)
        if not os.path.isfile(path):
            continue
        try:
            with open(path, "rb") as stream:
                head = stream.read(4)
        except OSError as error:
            problems.append("%s: cannot read (%s)." % (name, error.strerror))
            continue
        if head != RPF_MAGIC:
            got = head.hex() if head else "(empty file)"
            problems.append(
                "%s does not start with the RPF magic 9FPR (starts with %s): "
                "a paused/resumed download leaves zero-filled blocks — copy the "
                "archive again from the same package as the executable." % (name, got))
    return problems


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if not argv or argv[0] in ("-h", "--help"):
        print("usage: check_rpf_magic.py <game-dir> [...]")
        print("Every .rpf must start with bytes 9FPR; exit 0 when all do, 1 otherwise.")
        return 0 if argv else 2
    problems = []
    for game in argv:
        problems.extend(check_dir(game))
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
