"""Cluster E (round 3) unit tests: pure logic only, standard library only.

Run: python -I tests/test_cluster_e.py  (from the repository root)

Covers: frame-log median math (summarize-frame-log.py), compare-runs 3%
noise threshold, config precedence (pink-config.py), asset policy
(policy_check.py), RPF-magic agreement between scripts/check_rpf_magic.py
and make_game.py::rpf_magic_mismatches, the census PE reader on a synthetic
minimal PE32+, the fault-book record layout, and pink-check naming the
missing file. No game files: every fixture is built by hand in a temp dir.
"""

import importlib.util
import io
import os
import struct
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
sys.path.insert(0, ROOT)


def load_hyphenated(name, filename):
    spec = importlib.util.spec_from_file_location(
        name, os.path.join(ROOT, "scripts", filename))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


summarize_mod = load_hyphenated("summarize_frame_log", "summarize-frame-log.py")
compare_mod = load_hyphenated("compare_runs", "compare-runs.py")
config_mod = load_hyphenated("pink_config", "pink-config.py")
policy_mod = load_hyphenated("policy_check", "policy_check.py")
rpf_mod = load_hyphenated("check_rpf_magic", "check_rpf_magic.py")
faultbook_mod = load_hyphenated("faultbook", "faultbook.py")
census_mod = load_hyphenated("census", "census.py")
pink_check_mod = load_hyphenated("pink_check", "pink-check.py")

import make_game  # noqa: E402  (intake verification; the RPF check must agree)


def build_minimal_pe(path):
    """A minimal PE32+ with one import (KERNEL32.dll!ExitProcess)."""
    # Layout: DOS header (64 B) + stub to 0x80 + PE header + optional header
    # + 1 section; .text RVA 0x1000, raw at 0x400; import dir RVA 0x1000.
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x80)
    pe = bytearray()
    pe += b"PE\0\0"
    pe += struct.pack("<HHIIIHH", 0x8664, 1, 0, 0, 0, 0xF0, 0x22)
    opt = bytearray(0xF0)
    struct.pack_into("<H", opt, 0, 0x20B)
    struct.pack_into("<I", opt, 16, 0x1000)  # SizeOfCode (unused here)
    struct.pack_into("<Q", opt, 24, 0x140000000)  # ImageBase
    struct.pack_into("<I", opt, 56, 0x1000)  # SectionAlignment
    struct.pack_into("<I", opt, 60, 0x200)  # FileAlignment
    struct.pack_into("<I", opt, 92, 16)  # NumberOfRvaAndSizes
    dirs = 112
    struct.pack_into("<II", opt, dirs + 8 * 1, 0x1000, 40)  # import dir
    pe += opt
    sec = bytearray(40)
    sec[0:6] = b".text\0"
    struct.pack_into("<IIII", sec, 8, 0x200, 0x1000, 0x200, 0x400)
    pe += sec
    header = bytes(dos) + bytes(pe)
    assert len(header) < 0x400
    # Pad to raw offset 0x400, then the import structures.
    body = bytearray(0x400)
    # Import descriptor at RVA 0x1000 (file 0x400): 20 bytes + null descriptor.
    # Layout after the descriptors: ILT/IAT (0x28), DLL name (0x38),
    # hint/name (0x48) — none of them may overlap the null descriptor.
    struct.pack_into("<IIIII", body, 0x00, 0x1028, 0, 0, 0x1038, 0x1028)
    # DLL name at RVA 0x1038 (file 0x438).
    body[0x38:0x38 + 13] = b"KERNEL32.dll\0"
    # Hint/name at RVA 0x1048 (file 0x448): hint 0 + "ExitProcess".
    body[0x48:0x48 + 2] = b"\0\0"
    body[0x4A:0x4A + 12] = b"ExitProcess\0"
    # ILT/IAT at RVA 0x1028 (file 0x428): one entry -> hint/name RVA, then 0.
    struct.pack_into("<Q", body, 0x28, 0x1048)
    with open(path, "wb") as stream:
        stream.write(header)
        stream.seek(0x400)
        stream.write(bytes(body))


class SummarizeTests(unittest.TestCase):
    def test_medians_not_means(self):
        lines = [
            "[rt] pacing p50_us=10000 p95_us=20000 p99_us=50000 latency_p50_us=8000 latency_p95_us=9000 latency_p99_us=10000",
            "[rt] pacing p50_us=12000 p95_us=22000 p99_us=52000 latency_p50_us=8200 latency_p95_us=9200 latency_p99_us=10200",
            "[rt] pacing p50_us=30000 p95_us=90000 p99_us=200000 latency_p50_us=8000 latency_p95_us=9000 latency_p99_us=10000",
        ]
        result = summarize_mod.summarize(lines)
        # Median of p50 (10000, 12000, 30000) is 12000, not the mean 17333.
        self.assertEqual(result["frame_us"]["p50_median"], 12000)
        self.assertEqual(result["frame_us"]["p99_median"], 52000)
        self.assertEqual(result["latency_us"]["p50_median"], 8000)

    def test_sotm_and_filler(self):
        lines = [
            "process_ram: private_mb 18012; vram: texture_vram 5512, rendertarget_vram 1874, commit_total_mb 38133, phys_avail_mb 1418",
            "[rt] d3d12: title texture fill worker: 100 filled, 5 skipped, 7 refused by the queue cap in 10.0 s, 900 queued",
            "[rt] d3d12: title texture fill worker: 50 filled, 0 skipped, 3 refused by the queue cap in 10.0 s, 1024 queued",
        ]
        result = summarize_mod.summarize(lines)
        self.assertEqual(result["vram_mb"]["texture_median"], 5512)
        self.assertEqual(result["commit_mb"]["total_median"], 38133)
        self.assertEqual(result["phys_avail_mb"]["min"], 1418)
        self.assertEqual(result["filler"]["refused"], 10)
        self.assertEqual(result["filler"]["queued_max"], 1024)

    def test_ab_phases(self):
        lines = ["[rt] ab: phase 1 bits 1 on [LEONIDA_X]: 100 frames, mean 33.3 ms, median 33.0, p90 50.0, 500 draws/frame"]
        result = summarize_mod.summarize(lines)
        self.assertEqual(len(result["ab_phases"]), 1)
        self.assertEqual(result["ab_phases"][0]["median_ms"], 33.0)
        self.assertEqual(result["ab_phases"][0]["on"], ["LEONIDA_X"])


class CompareTests(unittest.TestCase):
    def test_noise_threshold(self):
        # A 2% change is noise; a 10% change is a verdict.
        row = compare_mod.compare_metric("frame p50 us", 10000, 10200)
        self.assertEqual(row["verdict"], "noise")
        row = compare_mod.compare_metric("frame p50 us", 10000, 9000)
        self.assertEqual(row["verdict"], "better")
        self.assertEqual(row["change_pct"], -10.0)
        row = compare_mod.compare_metric("frame p50 us", 10000, 11000)
        self.assertEqual(row["verdict"], "worse")
        # Higher-is-better flips the verdict.
        row = compare_mod.compare_metric("presents ok", 100, 110, lower_is_better=False)
        self.assertEqual(row["verdict"], "better")
        row = compare_mod.compare_metric("missing", None, 5)
        self.assertEqual(row["verdict"], "missing")


class ConfigTests(unittest.TestCase):
    def test_precedence_settings_over_env_over_launcher(self):
        env = {"LEONIDA_MAX_VRAM_MB": "8192", "LEONIDA_AMBIENT": "0.8"}
        settings = {"LEONIDA_MAX_VRAM_MB": "6144", "LEONIDA_FSR": "1"}
        launcher = {"LEONIDA_MAX_VRAM_MB": "4096", "LEONIDA_FSR": "0",
                    "LEONIDA_AMBIENT": "0"}
        resolved = config_mod.resolve(env, settings, launcher)
        self.assertEqual(resolved["LEONIDA_MAX_VRAM_MB"], ("6144", "pink-settings.txt"))
        self.assertEqual(resolved["LEONIDA_AMBIENT"], ("0.8", "environment"))
        self.assertEqual(resolved["LEONIDA_FSR"], ("1", "pink-settings.txt"))

    def test_settings_file_parse(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as f:
            f.write("# comment\n\nLEONIDA_FSR=1\nLEONIDA_AMBIENT = 0.8 \n")
            path = f.name
        try:
            table = config_mod.read_settings_file(path)
            self.assertEqual(table, {"LEONIDA_FSR": "1", "LEONIDA_AMBIENT": "0.8"})
        finally:
            os.unlink(path)
        with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as f:
            f.write("not a pair\n")
            path = f.name
        try:
            with self.assertRaises(ValueError):
                config_mod.read_settings_file(path)
        finally:
            os.unlink(path)


class PolicyTests(unittest.TestCase):
    def test_allowed_and_refused_extensions(self):
        with tempfile.TemporaryDirectory() as root:
            good = os.path.join(root, "ok.py")
            open(good, "w").write("x = 1\n")
            self.assertEqual(policy_mod.check_file(good, root), [])
            bad = os.path.join(root, "game.dll")
            open(bad, "wb").write(b"MZ" + b"\0" * 10)
            problems = policy_mod.check_file(bad, root)
            self.assertEqual(len(problems), 1)
            self.assertIn("not allowed", problems[0][1])

    def test_size_limit(self):
        with tempfile.TemporaryDirectory() as root:
            big = os.path.join(root, "big.txt")
            with open(big, "wb") as stream:
                stream.write(b"x" * (policy_mod.MAX_FILE_SIZE + 1))
            problems = policy_mod.check_file(big, root)
            self.assertTrue(any("over MAX_FILE_SIZE" in p[1] for p in problems))

    def test_encoded_run(self):
        with tempfile.TemporaryDirectory() as root:
            encoded = os.path.join(root, "blob.txt")
            open(encoded, "w").write("note\n" + "A" * 600 + "\n")
            problems = policy_mod.check_file(encoded, root)
            self.assertTrue(any("encoded run" in p[1] for p in problems))
            short = os.path.join(root, "short.txt")
            open(short, "w").write("A" * 100 + "\n")
            self.assertEqual(policy_mod.check_file(short, root), [])


class RpfTests(unittest.TestCase):
    def test_agreement_on_fixtures(self):
        with tempfile.TemporaryDirectory() as game:
            good = os.path.join(game, "appdata0.rpf")
            open(good, "wb").write(b"9FPR" + b"\0" * 100)
            bad = os.path.join(game, "levels.rpf")
            open(bad, "wb").write(b"\0" * 104)
            empty = os.path.join(game, "empty.rpf")
            open(empty, "wb").write(b"")
            ignored = os.path.join(game, "notes.txt")
            open(ignored, "wb").write(b"\0" * 10)
            script_problems = rpf_mod.check_dir(game)
            intake_problems = make_game.rpf_magic_mismatches(game)
            # Same files flagged by both (message wording may differ).
            self.assertEqual(len(script_problems), 2)
            self.assertEqual(len(intake_problems), 2)
            for name in ("levels.rpf", "empty.rpf"):
                self.assertTrue(any(name in p for p in script_problems))
                self.assertTrue(any(name in p for p in intake_problems))
            self.assertFalse(any("appdata0.rpf" in p for p in script_problems))


class CensusTests(unittest.TestCase):
    def test_synthetic_pe(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "fake.dll")
            build_minimal_pe(path)
            pe = census_mod.PEFile(path)
            imports = pe.imports()
            self.assertEqual(len(imports), 1)
            self.assertEqual(imports[0][0], "KERNEL32.dll")
            self.assertEqual(imports[0][1], [("ExitProcess", None)])
            self.assertEqual(census_mod.classify("KERNEL32.dll", set()), "host")
            self.assertEqual(census_mod.classify("d3d12.dll", set()), "hle")
            self.assertEqual(census_mod.classify("some-title.dll", set()), "title")
            self.assertEqual(census_mod.classify("d3d12.dll", {"d3d12.dll"}), "stub")


class FaultbookTests(unittest.TestCase):
    def test_record_layout_and_analysis(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "book.0.bin")
            records = [
                (1000, 0, 0, 0, 1, 0),       # frame 0
                (2000, 0x5000, 0, 500, 1, 1),  # fault on block 0x5000
                (3000, 0x5000, 0, 700, 1, 1),  # same block again
                (4000, 1, 0, 0, 1, 0),       # frame 1
            ]
            with open(path, "wb") as stream:
                for r in records:
                    stream.write(faultbook_mod.RECORD.pack(*r))
            parsed = faultbook_mod.records(path)
            self.assertEqual(len(parsed), 4)
            self.assertEqual(faultbook_mod.RECORD.size, 40)
            self.assertEqual(parsed[1][5], 1)


class PinkCheckTests(unittest.TestCase):
    def test_names_the_missing_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            # Only sl.dlss_g.dll present — the fork's exact failure shape.
            open(os.path.join(tmp, "sl.dlss_g.dll"), "wb").write(b"")
            groups = [pink_check_mod.check_group(
                "streamline (DLSS SR)", pink_check_mod.STREAMLINE_DLLS, [tmp])]
            self.assertFalse(groups[0]["ok"])
            missing = [f["name"] for f in groups[0]["files"] if not f["found"]]
            self.assertEqual(missing, ["sl.interposer.dll", "sl.common.dll",
                                       "sl.dlss.dll", "nvngx_dlss.dll"])
            # All present -> ok.
            for name in pink_check_mod.STREAMLINE_DLLS:
                open(os.path.join(tmp, name), "wb").write(b"")
            groups = [pink_check_mod.check_group(
                "streamline (DLSS SR)", pink_check_mod.STREAMLINE_DLLS, [tmp])]
            self.assertTrue(groups[0]["ok"])


if __name__ == "__main__":
    unittest.main()
