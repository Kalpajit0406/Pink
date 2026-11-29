"""Census + inspect for the title's imports (cluster E, round 3).

    python -I scripts/census.py census <exe-or-dll> [...]
    python -I scripts/census.py inspect <exe-or-dll> [...]

Fork evidence: apps/victory/src/census.rs (classify every import the title
needs: HLE-covered / host / title DLL / stub, without mapping title DLLs or
running the title) and apps/victory/src/inspect.rs (file size, blake3, PDB
path + symbol key, imports/exports).

Pink's loader binds D3D12.X imports; this script reports implemented vs
stubbed vs passed-through imports so coverage is tracked instead of guessed.
It reads only the PE headers (no mapping, no execution, no game files leave
the machine). Standard library only.

Classification is per DLL (function-level coverage needs the loader's export
tables and is a follow-up — see the report):
  HLE-covered  a DLL Pink shims in runtime/shims/ (d3d12, dxgi, dstorage,
               gameinput, audio, bcrypt, xinput)
  host         a Windows system DLL passed through to the host
  title DLL    anything else the title ships — Pink does not cover it
  stub         DLLs listed in --stubs (one DLL name per line)

inspect adds: file size, SHA-256 (blake3 is not in the standard library;
hashlib.blake2b is a different hash and is NOT reported as blake3), PDB path
+ symbol key (CodeView GUID + age), import/export counts and names.
"""

import argparse
import hashlib
import json
import os
import struct
import sys

# DLLs Pink shims, mapped to the shim source that covers them.
HLE_DLLS = {
    "d3d12.dll": "runtime/shims/d3d12_com.cpp, d3d12_xs_device.cpp",
    "d3d12_xs.dll": "runtime/shims/d3d12_xs.cpp",
    "dxgi.dll": "runtime/shims/dxgi_com.cpp",
    "dstorage.dll": "runtime/shims/dstorage.cpp",
    "dstorage_xs.dll": "runtime/shims/dstorage.cpp",
    "gameinput.dll": "runtime/shims/gameinput.cpp",
    "xapu.dll": "runtime/shims/xapu_queue.cpp",
    "xaudio2_9.dll": "runtime/shims/acphal.cpp",
    "xaudio2.dll": "runtime/shims/acphal.cpp",
    "bcrypt.dll": "runtime/shims/bcrypt_rng.cpp",
    "xinput1_3.dll": "runtime/shims/gameinput.cpp",
    "xinput1_4.dll": "runtime/shims/gameinput.cpp",
    "xmem.dll": "runtime/shims/xmem.cpp",
}

HOST_DLLS = {
    "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll",
    "ole32.dll", "oleaut32.dll", "advapi32.dll", "ws2_32.dll", "winmm.dll",
    "msvcrt.dll", "msvcp140.dll", "vcruntime140.dll", "ucrtbase.dll",
    "shell32.dll", "shlwapi.dll", "version.dll", "setupapi.dll", "cfgmgr32.dll",
    "powrprof.dll", "sechost.dll", "rpcrt4.dll", "combase.dll", "msctf.dll",
    "imm32.dll", "dwmapi.dll", "uxtheme.dll", "crypt32.dll", "bcryptprimitives.dll",
    "windows.storage.dll", "api-ms-win-core-synch-l1-2-0.dll",
}


class PEError(ValueError):
    pass


class PEFile:
    """Minimal PE32+ reader: imports, exports, CodeView debug directory."""

    def __init__(self, path):
        self.path = path
        with open(path, "rb") as stream:
            self.data = stream.read()
        if len(self.data) < 64 or self.data[:2] != b"MZ":
            raise PEError("%s: not a PE file (no MZ)" % path)
        (pe_offset,) = struct.unpack_from("<I", self.data, 0x3C)
        if self.data[pe_offset:pe_offset + 4] != b"PE\0\0":
            raise PEError("%s: bad PE signature" % path)
        (self.machine, self.nsections, _ts, _sym, _nsym, opt_size,
         _chars) = struct.unpack_from("<HHIIIHH", self.data, pe_offset + 4)
        opt = pe_offset + 24
        (self.magic,) = struct.unpack_from("<H", self.data, opt)
        if self.magic != 0x20B:
            raise PEError("%s: only PE32+ supported (magic 0x%x)" % (path, self.magic))
        dirs = opt + 112
        self.directories = []
        for i in range(16):
            rva, size = struct.unpack_from("<II", self.data, dirs + 8 * i)
            self.directories.append((rva, size))
        self.sections = []
        sec = opt + opt_size
        for i in range(self.nsections):
            name = self.data[sec + 40 * i: sec + 40 * i + 8].rstrip(b"\0")
            vsize, vaddr, raw_size, raw_ptr = struct.unpack_from(
                "<IIII", self.data, sec + 40 * i + 8)
            self.sections.append((name.decode("ascii", "replace"), vaddr,
                                  vsize, raw_ptr, raw_size))

    def rva_to_offset(self, rva):
        for _name, vaddr, vsize, raw_ptr, raw_size in self.sections:
            if vaddr <= rva < vaddr + max(vsize, raw_size):
                return raw_ptr + (rva - vaddr)
        raise PEError("%s: RVA 0x%x not in any section" % (self.path, rva))

    def cstring(self, offset):
        end = self.data.index(b"\0", offset)
        return self.data[offset:end].decode("utf-8", "replace")

    def imports(self):
        """[(dll, [(name-or-None, ordinal-or-None), ...]), ...]"""
        rva, _size = self.directories[1]
        if not rva:
            return []
        out = []
        off = self.rva_to_offset(rva)
        while True:
            (oft, _ts, _fc, name_rva, ft) = struct.unpack_from("<IIIII", self.data, off)
            if oft == 0 and name_rva == 0 and ft == 0:
                break
            dll = self.cstring(self.rva_to_offset(name_rva))
            thunk = self.rva_to_offset(oft or ft)
            funcs = []
            while True:
                (entry,) = struct.unpack_from("<Q", self.data, thunk)
                if entry == 0:
                    break
                if entry & 0x8000000000000000:
                    funcs.append((None, entry & 0xFFFF))
                else:
                    name_off = self.rva_to_offset(entry & 0x7FFFFFFFFFFFFFFF) + 2
                    funcs.append((self.cstring(name_off), None))
                thunk += 8
            out.append((dll, funcs))
            off += 20
        return out

    def exports(self):
        rva, _size = self.directories[0]
        if not rva:
            return []
        off = self.rva_to_offset(rva)
        (_chars, _ts, _ver, name_rva, _base, nfuncs, nnames,
         funcs_rva, names_rva, ords_rva) = struct.unpack_from("<IIHHIIIIIII", self.data, off)
        names = []
        for i in range(nnames):
            (name_ptr,) = struct.unpack_from("<I", self.data, self.rva_to_offset(names_rva) + 4 * i)
            names.append(self.cstring(self.rva_to_offset(name_ptr)))
        return names

    def pdb(self):
        """(pdb_path, guid_hex, age) or None, from the CodeView debug entry."""
        rva, size = self.directories[6]
        if not rva or size < 28:
            return None
        off = self.rva_to_offset(rva)
        (_chars, _ts, _maj, _min, dtype, cb, addr, ptr) = struct.unpack_from(
            "<IIHHIIII", self.data, off)
        if dtype != 2:  # IMAGE_DEBUG_TYPE_CODEVIEW
            return None
        cv = self.rva_to_offset(ptr) if addr == 0 else ptr
        if self.data[cv:cv + 4] != b"RSDS":
            return None
        guid = self.data[cv + 4:cv + 20]
        (age,) = struct.unpack_from("<I", self.data, cv + 20)
        path = self.cstring(cv + 24)
        return (path, guid.hex(), age)


def classify(dll, stubs):
    low = dll.lower()
    if low in stubs:
        return "stub"
    if low in HLE_DLLS:
        return "hle"
    if low in HOST_DLLS or low.startswith("api-ms-win-"):
        return "host"
    return "title"


def census(paths, stubs):
    report = {"files": []}
    for path in paths:
        try:
            pe = PEFile(path)
            imports = pe.imports()
        except (OSError, PEError, struct.error) as error:
            report["files"].append({"path": path, "error": str(error)})
            continue
        dlls = []
        totals = {"hle": 0, "host": 0, "title": 0, "stub": 0}
        for dll, funcs in imports:
            kind = classify(dll, stubs)
            totals[kind] += len(funcs)
            dlls.append({"dll": dll, "class": kind, "functions": len(funcs),
                         "shim": HLE_DLLS.get(dll.lower(), "")})
        report["files"].append({"path": path, "dlls": dlls, "totals": totals,
                                "imported_functions": sum(totals.values())})
    return report


def inspect(paths):
    report = {"files": []}
    for path in paths:
        entry = {"path": path, "size": os.path.getsize(path)}
        with open(path, "rb") as stream:
            entry["sha256"] = hashlib.sha256(stream.read()).hexdigest()
        try:
            pe = PEFile(path)
            entry["machine"] = hex(pe.machine)
            imports = pe.imports()
            entry["imports"] = {dll: len(funcs) for dll, funcs in imports}
            entry["imported_functions"] = sum(len(f) for _d, f in imports)
            entry["exports"] = len(pe.exports())
            pdb = pe.pdb()
            if pdb:
                entry["pdb_path"], entry["pdb_guid"], entry["pdb_age"] = pdb
        except (OSError, PEError, struct.error) as error:
            entry["error"] = str(error)
        report["files"].append(entry)
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description="Census + inspect PE imports.")
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("census", "inspect"):
        p = sub.add_parser(name)
        p.add_argument("paths", nargs="+")
        p.add_argument("--stubs", default="",
                       help="file with one stubbed DLL name per line")
        p.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    stubs = set()
    if args.stubs:
        with open(args.stubs, encoding="utf-8") as stream:
            stubs = {line.strip().lower() for line in stream if line.strip()}
    if args.command == "census":
        report = census(args.paths, stubs)
    else:
        report = inspect(args.paths)
    if args.json:
        print(json.dumps(report, indent=2))
        return 0
    for entry in report["files"]:
        print("== %s" % entry["path"])
        if "error" in entry:
            print("  error: %s" % entry["error"])
            continue
        if "totals" in entry:
            print("  imported functions: %d" % entry["imported_functions"])
            for dll in entry["dlls"]:
                shim = ("  [%s]" % dll["shim"]) if dll["shim"] else ""
                print("  %-28s %-5s %4d functions%s" % (
                    dll["dll"], dll["class"], dll["functions"], shim))
            print("  totals: " + ", ".join(
                "%s %d" % kv for kv in sorted(entry["totals"].items())))
        else:
            print("  size: %d bytes, sha256: %s" % (entry["size"], entry["sha256"]))
            if "pdb_path" in entry:
                print("  PDB: %s (guid %s, age %d)" % (
                    entry["pdb_path"], entry["pdb_guid"], entry["pdb_age"]))
            if "imports" in entry:
                print("  imports: %d functions in %d DLLs; exports: %d" % (
                    entry["imported_functions"], len(entry["imports"]), entry["exports"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
