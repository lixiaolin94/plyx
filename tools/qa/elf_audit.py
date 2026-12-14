#!/usr/bin/env python3
"""Independent offline ELF / provenance audit for PLyx (org.plyx.runtime).

Pure-python ELF64 parser (no pyelftools) + NDK llvm-readelf for version info.

usage:
  elf_audit.py info   <elf> [--sysroot DIR ...]     # NEEDED, max GLIBC, missing NEEDED, undef, exports
  elf_audit.py textwin <elfA> <elfB> [N=32]          # shared N-byte .text windows (A vs B)
  elf_audit.py exports-cover <elf> <consumer> <prefix> # consumer's UND syms with prefix that elf defines
  elf_audit.py apkscan <apk>                         # audit every ELF in apk (+nested zips) vs Valve depot & clean-room policy
  elf_audit.py strings <elf> <regex>                 # count matching strings
"""
import hashlib
import io
import json
import os
import re
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent


def _load_env_local(repo_root: Path) -> None:
    env_file = repo_root / ".env.local"
    if not env_file.is_file():
        return
    for raw in env_file.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        v = v.strip().strip('"').strip("'")
        if k and k not in os.environ:
            os.environ[k] = os.path.expandvars(os.path.expanduser(v))


def _find_ndk_bin() -> Path:
    sdk = Path(os.environ.get("ANDROID_HOME", str(Path.home() / "Library/Android/sdk")))
    if not sdk.is_dir() and (Path.home() / "Android/Sdk").is_dir():
        sdk = Path.home() / "Android/Sdk"
    ndk = Path(os.environ.get("ANDROID_NDK_HOME", str(sdk / "ndk/29.0.14206865")))
    for host in ("darwin-x86_64", "darwin-arm64", "linux-x86_64"):
        cand = ndk / "toolchains/llvm/prebuilt" / host / "bin"
        if cand.is_dir():
            return cand
    return ndk / "toolchains/llvm/prebuilt/darwin-x86_64/bin"


_load_env_local(REPO_ROOT)
NDK = _find_ndk_bin()
HLVR_ROOT = Path(os.environ.get("HLVR_ROOT", str(REPO_ROOT.parent / "hlvr-arm64")))
VALVE_ROOT = HLVR_ROOT / "game"

FORBIDDEN_FOREIGN_NAMES = {
    "libhlvr_host.so",
    "libquest_exec.so",
    "libquest_platform.so",
    "libhlvr_preload.so",
}

FORBIDDEN_MARKERS = [
    b"[OpenVR-Shim]",
    b"quest_exec",
    b"QUEST_AUDIO_SHM",
    b"SteamMock",
    b"hlvr_host",
]


class Elf:
    def __init__(self, data: bytes):
        self.d = data
        assert data[:4] == b"\x7fELF" and data[4] == 2, "ELF64 only"
        (self.e_type, _, _, _, _, shoff, _, _, _, _, shentsize, shnum, shstrndx) = struct.unpack_from(
            "<HHIQQQIHHHHHH", data, 16)
        self.sh = []
        for i in range(shnum):
            name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from(
                "<IIQQQQIIQQ", data, shoff + i * shentsize)
            self.sh.append(dict(name_off=name, type=typ, flags=flags, addr=addr, off=off, size=size,
                                link=link, info=info, entsize=entsize))
        if shnum and shstrndx < shnum:
            st = self.sh[shstrndx]
            for s in self.sh:
                s["name"] = self._cstr(st["off"] + s["name_off"])
        else:
            for s in self.sh:
                s["name"] = ""

    def _cstr(self, off):
        e = self.d.index(b"\0", off)
        return self.d[off:e].decode(errors="replace")

    def sec(self, name):
        for s in self.sh:
            if s["name"] == name:
                return s
        return None

    def sec_bytes(self, name):
        s = self.sec(name)
        if not s or s["type"] == 8:  # NOBITS
            return b""
        return self.d[s["off"]:s["off"] + s["size"]]

    def symbols(self, table=".dynsym"):
        s = self.sec(table)
        if not s:
            return []
        strs = self.sh[s["link"]]
        out = []
        for i in range(s["size"] // 24):
            name, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", self.d, s["off"] + i * 24)
            nm = self._cstr(strs["off"] + name) if name else ""
            out.append(dict(name=nm, bind=info >> 4, type=info & 15, shndx=shndx, value=value, size=size))
        return out

    def needed(self):
        s = self.sec(".dynamic")
        if not s:
            return [], None, None
        strs = self.sh[s["link"]]
        need, rpath, runpath = [], None, None
        for i in range(s["size"] // 16):
            tag, val = struct.unpack_from("<qQ", self.d, s["off"] + i * 16)
            if tag == 0:
                break
            if tag == 1:
                need.append(self._cstr(strs["off"] + val))
            elif tag == 15:
                rpath = self._cstr(strs["off"] + val)
            elif tag == 29:
                runpath = self._cstr(strs["off"] + val)
        return need, rpath, runpath


def load(p):
    return Elf(Path(p).read_bytes())


def sha(b):
    return hashlib.sha256(b).hexdigest()


def glibc_versions(path):
    try:
        out = subprocess.run([str(NDK / "llvm-readelf"), "-V", str(path)], capture_output=True, text=True).stdout
    except FileNotFoundError:
        return {}
    vers = {}
    for m in re.finditer(r"Name: (GLIBC(?:XX|_PRIVATE)?_[0-9.A-Z_]*)", out):
        vers[m.group(1)] = vers.get(m.group(1), 0) + 1
    return vers


def vkey(v):
    return tuple(int(x) for x in re.findall(r"\d+", v))


def cmd_info(path, sysroots):
    e = load(path)
    need, rpath, runpath = e.needed()
    vers = glibc_versions(path)
    glibc = [v for v in vers if v.startswith("GLIBC_") and not v.startswith("GLIBC_PRIVATE")]
    missing = []
    if sysroots:
        for n in need:
            if not any((Path(r) / n).exists() for r in sysroots):
                missing.append(n)
    syms = e.symbols()
    und = sorted({s["name"] for s in syms if s["shndx"] == 0 and s["name"]})
    exp = sorted({s["name"] for s in syms if s["shndx"] != 0 and s["name"] and s["bind"] in (1, 2)})
    res = dict(path=str(path), size=len(e.d), sha256=sha(e.d), needed=need, rpath=rpath, runpath=runpath,
               max_glibc=max(glibc, key=vkey) if glibc else None,
               glibcxx=sorted(v for v in vers if v.startswith("GLIBCXX")),
               glibc_private=[v for v in vers if "PRIVATE" in v],
               missing_needed=missing if sysroots else "no --sysroot given",
               n_undef=len(und), n_exports=len(exp),
               assert_imports=[s for s in und if "assert" in s],
               exports=exp if len(exp) <= 80 else exp[:80] + ["..."],
               has_symtab=e.sec(".symtab") is not None, text_size=len(e.sec_bytes(".text")))
    print(json.dumps(res, indent=1))
    return res


def text_windows(a: bytes, n):
    return {a[i:i + n] for i in range(0, max(0, len(a) - n + 1))}


def cmd_textwin(pa, pb, n=32):
    a = load(pa).sec_bytes(".text")
    b = load(pb).sec_bytes(".text")
    wb = text_windows(b, n)
    hits = []
    i = 0
    while i <= len(a) - n:
        w = a[i:i + n]
        if w in wb and w.count(0) < n // 2 and len(set(w)) > 4:
            hits.append(i)
            i += n
        else:
            i += 4
    raw = sum(1 for i in range(0, len(a) - n + 1, 4) if a[i:i + n] in wb)
    res = dict(a=str(pa), b=str(pb), window=n, a_text=len(a), b_text=len(b),
               shared_nontrivial=len(hits), shared_raw_aligned=raw, first_offsets=[hex(h) for h in hits[:10]])
    print(json.dumps(res, indent=1))
    return res


def cmd_cover(elf, consumer, prefix):
    defined = {s["name"] for s in load(elf).symbols() if s["shndx"] != 0}
    wanted = sorted({s["name"] for s in load(consumer).symbols() if s["shndx"] == 0 and s["name"].startswith(prefix)})
    miss = [w for w in wanted if w not in defined]
    res = dict(consumer=str(consumer), prefix=prefix, wanted=len(wanted), provided=len(wanted) - len(miss), missing=miss)
    print(json.dumps(res, indent=1))
    return res


def iter_zip_elves(zf: zipfile.ZipFile, prefix=""):
    for info in zf.infolist():
        name = info.filename
        if name.endswith("/"):
            continue
        data = zf.read(info)
        if data[:4] == b"\x7fELF":
            yield prefix + name, data
        elif data[:2] == b"PK" and (name.endswith(".zip") or name.endswith(".apk") or name.endswith(".jar")):
            try:
                yield from iter_zip_elves(zipfile.ZipFile(io.BytesIO(data)), prefix + name + "!/")
            except zipfile.BadZipFile:
                pass


def valve_index():
    """Index ALL unmodified Valve depot ELF files by 4-byte \\x7fELF magic."""
    idx = {}
    if VALVE_ROOT.exists():
        for p in VALVE_ROOT.rglob("*"):
            if not p.is_file() or p.is_symlink():
                continue
            try:
                with open(p, "rb") as f:
                    if f.read(4) != b"\x7fELF":
                        continue
                idx.setdefault(sha(p.read_bytes()), str(p.relative_to(VALVE_ROOT)))
            except OSError:
                pass
    return idx


def cmd_apkscan(apk):
    v = valve_index()
    rows = []
    foreign_hits = []
    marker_hits = []
    with zipfile.ZipFile(apk) as z:
        for name, data in iter_zip_elves(z):
            h = sha(data)
            vn = v.get(h)
            base = Path(name.split("!/")[-1]).name
            is_forbidden = base in FORBIDDEN_FOREIGN_NAMES
            marks = [m.decode() for m in FORBIDDEN_MARKERS if m in data]
            cls = "FORBIDDEN-FOREIGN" if is_forbidden else ("valve-identical" if vn else "clean-room-or-ubuntu")
            row = dict(entry=name, size=len(data), sha256=h[:16], cls=cls, valve_name=vn, markers=marks)
            rows.append(row)
            if is_forbidden:
                foreign_hits.append(row)
            if marks:
                marker_hits.append(row)
    valve_hits = [r for r in rows if r["cls"] == "valve-identical"]
    passed = (len(foreign_hits) == 0 and len(marker_hits) == 0 and len(valve_hits) == 0 and len(rows) > 0)
    res = dict(
        apk=str(apk),
        n_elf=len(rows),
        valve_index_elf_count=len(v),
        valve_identical_count=len(valve_hits),
        valve_identical_hits=valve_hits,
        clean_room_or_ubuntu_count=sum(1 for r in rows if r["cls"] == "clean-room-or-ubuntu"),
        forbidden_foreign_hits=foreign_hits,
        marker_hits=marker_hits,
        clean_room_assert_pass=passed,
        rows=rows,
    )
    print(json.dumps(res, indent=1))
    if not passed:
        sys.stderr.write(
            f"ASSERTION FAILED: foreign_hits={len(foreign_hits)} marker_hits={len(marker_hits)} "
            f"valve_hits={len(valve_hits)} in {apk}\n"
        )
    return res


def cmd_strings(elf, rx):
    data = Path(elf).read_bytes()
    r = re.compile(rx.encode())
    ss = re.findall(rb"[\x20-\x7e]{4,}", data)
    hits = [s for s in ss if r.search(s)]
    print(json.dumps(dict(elf=elf, regex=rx, count=len(hits), sample=[h.decode()[:120] for h in hits[:15]]), indent=1))


def main(a):
    if not a:
        print(__doc__)
        return 2
    c = a[0]
    if c == "info":
        roots = [a[i + 1] for i, x in enumerate(a) if x == "--sysroot"]
        cmd_info(a[1], roots)
    elif c == "textwin":
        cmd_textwin(a[1], a[2], int(a[3]) if len(a) > 3 else 32)
    elif c == "exports-cover":
        cmd_cover(a[1], a[2], a[3])
    elif c == "apkscan":
        res = cmd_apkscan(a[1])
        return 0 if res.get("clean_room_assert_pass") else 1
    elif c == "strings":
        cmd_strings(a[1], a[2])
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
