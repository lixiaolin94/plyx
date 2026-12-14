#!/usr/bin/env python3
"""
package_guest_runtime.py — Clean-room Ubuntu 24.04 (noble, arm64) glibc + Vulkan
runtime packager & programmatic AArch64 seccomp libc patcher for PLyx
(org.plyx.runtime).

100% open-source pipeline (ZERO Valve binaries bundled):
  - Downloads official Ubuntu 24.04 arm64 .deb packages into third_party/s4-ubuntu-arm64/
  - Programmatically patches seccomp-trapped syscall sites in stock libc.so.6 using
    ELF64 section/symbol/FDE parsing + AArch64 instruction decoding (ZERO hardcoded offsets!)
  - Writes build/android/libc_patch_manifest.json and supports --verify unit & audit tests
  - Packages:
      1. <out_dir>/libld_linux.so       (stock GNU glibc ld-linux-aarch64.so.1)
      2. <out_dir>/guest_runtime.zip    (stock glibc + full HL:A ELF closure + runtime/{steam,turnip,platform,openvr} + run_plyx.sh + valve_symlinks.json)
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path
from typing import Any

UBUNTU_BASE = "http://ports.ubuntu.com/ubuntu-ports"
PACKAGES_URL = f"{UBUNTU_BASE}/dists/noble/main/binary-arm64/Packages.gz"
UNIVERSE_URL = f"{UBUNTU_BASE}/dists/noble/universe/binary-arm64/Packages.gz"

# Full official Ubuntu 24.04 noble arm64 dependency closure for hello_xr_guest + Turnip + HL:A
REQUIRED_PKGS = [
    # Core C/C++ runtime & Vulkan loader
    "libc6",
    "libgcc-s1",
    "libstdc++6",
    "libvulkan1",
    "zlib1g",
    "libzstd1",
    # Turnip / DRM / XCB / Wayland / X11
    "libdrm2",
    "libexpat1",
    "libxcb1",
    "libxcb-dri3-0",
    "libxcb-present0",
    "libxcb-xfixes0",
    "libxcb-sync1",
    "libxcb-randr0",
    "libxcb-shm0",
    "libxcb-keysyms1",
    "libxshmfence1",
    "libx11-6",
    "libx11-xcb1",
    "libxext6",
    "libxau6",
    "libxdmcp6",
    "libbsd0",
    "libmd0",
    "libwayland-client0",
    "libffi8",
    # Full Valve HL:A 77-ELF runtime closure
    "libbrotli1",
    "libbz2-1.0",
    "libcap2",
    "libssl3t64",
    "libdisplay-info1",
    "libfribidi0",
    "libglib2.0-0t64",
    "libblkid1",
    "libmount1",
    "libpcre2-8-0",
    "libpng16-16t64",
    "libselinux1",
    "libudev1",
    "libuuid1",
    "spirv-tools",
]

# Linux AArch64 syscall numbers trapped by Android app seccomp while glibc masks SIGSYS
TARGET_SYSCALLS: dict[int, str] = {
    99: "__NR_set_robust_list",
    293: "__NR_rseq",
    435: "__NR_clone3",
    439: "__NR_faccessat2",
}

AARCH64_SVC0 = 0xD4000001
AARCH64_MOV_X0_ENOSYS = 0x928004A0  # movn x0, #37 => -38 (-ENOSYS)

SHF_EXECINSTR = 0x4
SHT_SYMTAB = 2
SHT_DYNSYM = 11
SHT_NOTE = 7
EM_AARCH64 = 183


# =============================================================================
# Programmatic ELF64 + AArch64 Seccomp Syscall Patcher (Q11 Clean-Room)
# =============================================================================

def _read_cstr(buf: bytes, offset: int) -> str:
    end = buf.find(b"\x00", offset)
    if end < 0:
        end = len(buf)
    return buf[offset:end].decode("utf-8", errors="replace")


def _parse_elf64_sections(data: bytes) -> dict[str, dict[str, Any]]:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError("Not an ELF file")
    ei_class, ei_data = data[4], data[5]
    if ei_class != 2 or ei_data != 1:
        raise ValueError(f"Unsupported ELF class/endian: class={ei_class} data={ei_data}")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    if e_machine != EM_AARCH64:
        raise ValueError(f"Expected EM_AARCH64 ({EM_AARCH64}), got {e_machine}")
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    if e_shoff == 0 or e_shnum == 0:
        raise ValueError("ELF has no section header table")

    raw_secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        fields = struct.unpack_from("<IIQQQQIIQQ", data, off)
        raw_secs.append({
            "index": i,
            "sh_name": fields[0],
            "sh_type": fields[1],
            "sh_flags": fields[2],
            "sh_addr": fields[3],
            "sh_offset": fields[4],
            "sh_size": fields[5],
            "sh_link": fields[6],
            "sh_info": fields[7],
            "sh_addralign": fields[8],
            "sh_entsize": fields[9],
        })

    shstr_off = raw_secs[e_shstrndx]["sh_offset"]
    by_name: dict[str, dict[str, Any]] = {}
    for s in raw_secs:
        name = _read_cstr(data, shstr_off + s["sh_name"])
        s["name"] = name
        by_name[name] = s
    return by_name


def _parse_elf_symbols(data: bytes, sections: dict[str, dict[str, Any]]) -> list[tuple[int, int, str, str]]:
    """Return sorted list of (vaddr_start, vaddr_end, name, table_source) from .symtab and .dynsym."""
    by_idx = {s["index"]: s for s in sections.values()}
    syms: list[tuple[int, int, str, str]] = []
    for tbl_name in (".symtab", ".dynsym"):
        sec = sections.get(tbl_name)
        if not sec or sec["sh_entsize"] < 24:
            continue
        str_sec = by_idx.get(sec["sh_link"])
        if not str_sec:
            continue
        str_off = str_sec["sh_offset"]
        entsize = sec["sh_entsize"]
        start = sec["sh_offset"]
        end = start + sec["sh_size"]
        for off in range(start, end, entsize):
            st_name, st_info, _st_other, _st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, off)
            st_type = st_info & 0x0F
            if st_value != 0 and st_size > 0 and st_type in (0, 2):  # NOTYPE or FUNC
                name = _read_cstr(data, str_off + st_name)
                if name:
                    syms.append((st_value, st_value + st_size, name, tbl_name))
    syms.sort(key=lambda x: (x[0], -x[1]))
    return syms


def _parse_eh_frame_hdr_fdes(data: bytes, sections: dict[str, dict[str, Any]]) -> list[tuple[int, int]]:
    """Parse .eh_frame_hdr binary search table to extract sorted function start addresses."""
    sec = sections.get(".eh_frame_hdr")
    if not sec or sec["sh_size"] < 12:
        return []
    base_off = sec["sh_offset"]
    base_va = sec["sh_addr"]
    version, eh_frame_ptr_enc, fde_count_enc, table_enc = struct.unpack_from("<BBBB", data, base_off)
    # Standard Linux AArch64 encoding: version=1, ptr=0x1b (pcrel|sdata4), count=0x03 (udata4), table=0x3b (datarel|sdata4)
    if version != 1 or eh_frame_ptr_enc != 0x1B or fde_count_enc != 0x03 or table_enc != 0x3B:
        return []
    fde_count = struct.unpack_from("<I", data, base_off + 8)[0]
    starts: list[int] = []
    table_off = base_off + 12
    max_entries = min(fde_count, (sec["sh_size"] - 12) // 8)
    for i in range(max_entries):
        init_loc_rel, _fde_rel = struct.unpack_from("<ii", data, table_off + i * 8)
        starts.append(base_va + init_loc_rel)
    starts.sort()
    ranges: list[tuple[int, int]] = []
    text = sections.get(".text")
    text_end = (text["sh_addr"] + text["sh_size"]) if text else (starts[-1] + 0x1000 if starts else 0)
    for i, s_va in enumerate(starts):
        e_va = starts[i + 1] if i + 1 < len(starts) else text_end
        if e_va > s_va:
            ranges.append((s_va, e_va))
    return ranges


def _extract_gnu_build_id(data: bytes, sections: dict[str, dict[str, Any]]) -> str:
    sec = sections.get(".note.gnu.build-id")
    if not sec or sec["sh_size"] < 16:
        return ""
    off = sec["sh_offset"]
    namesz, descsz, ntype = struct.unpack_from("<III", data, off)
    if ntype != 3:  # NT_GNU_BUILD_ID
        return ""
    desc_off = off + 12 + ((namesz + 3) & ~3)
    return data[desc_off : desc_off + descsz].hex()


def _is_aarch64_control_flow(insn: int) -> bool:
    """Return True if AArch64 instruction is a branch, call, or return (basic-block boundary)."""
    # Unconditional branch immediate: B (0x14000000), BL (0x94000000)
    if (insn & 0x7C000000) == 0x14000000:
        return True
    # Conditional branch immediate: B.cond (0x54000000)
    if (insn & 0xFF000010) == 0x54000000:
        return True
    # Compare & branch: CBZ / CBNZ (0x34000000 / 0x35000000 / 0xB4 / 0xB5)
    if (insn & 0x7E000000) == 0x34000000:
        return True
    # Test & branch: TBZ / TBNZ (0x36000000 / 0x37000000 / 0xB6 / 0xB7)
    if (insn & 0x7E000000) == 0x36000000:
        return True
    # Unconditional branch register: BR / BLR / RET (0xD6000000 mask 0xFE000000)
    if (insn & 0xFE000000) == 0xD6000000:
        return True
    return False


def _decode_movz_x8_imm(insn: int) -> int | None:
    """Decode `movz x8, #imm16` (0xD2800008) or `movz w8, #imm16` (0x52800008), hw=0."""
    if (insn & 0xFFE0001F) in (0xD2800008, 0x52800008):
        return (insn >> 5) & 0xFFFF
    return None


def _insn_writes_x8(insn: int) -> bool:
    """Conservative check: returns True if common AArch64 ALU/load instruction targets Rd=x8/w8."""
    rd = insn & 0x1F
    if rd != 8:
        return False
    # Exclude stores (STP/STR have Rt in bits 0..4 but do NOT write Rt) and compares/branches
    op0 = (insn >> 25) & 0xF
    # Data processing immediate (100x) or register (x101) writes Rd (except ADDS/SUBS with xzr)
    if (op0 & 0xE) == 0x8 or (op0 & 0x7) == 0x5:
        return True
    # Loads (bit 22=1 in load/store groups)
    if (op0 & 0x5) == 0x4 and ((insn >> 22) & 0x3) in (1, 2, 3):
        return True
    return False


def _resolve_symbol_and_bounds(
    va: int,
    syms: list[tuple[int, int, str, str]],
    fdes: list[tuple[int, int]],
    sec_va: int,
    sec_end_va: int,
) -> dict[str, Any]:
    """Find containing symbol (exact .symtab/.dynsym match or FDE + nearest symbol)."""
    exact = None
    nearest = None
    for s_va, e_va, name, src in syms:
        if s_va <= va < e_va:
            exact = (s_va, e_va, name, src)
            break
        if s_va <= va:
            nearest = (s_va, e_va, name, src)

    fde_range = None
    for f_va, f_end in fdes:
        if f_va <= va < f_end:
            fde_range = (f_va, f_end)
            break

    if exact:
        return {
            "symbol_name": exact[2],
            "symbol_source": exact[3],
            "symbol_vaddr": exact[0],
            "symbol_size": exact[1] - exact[0],
            "symbol_offset": va - exact[0],
            "func_start_va": exact[0],
            "func_end_va": exact[1],
            "fde_range": [fde_range[0], fde_range[1]] if fde_range else None,
        }
    if fde_range:
        label = f"internal_fde@0x{fde_range[0]:x}"
        if nearest:
            label = f"{label} (after {nearest[2]}+0x{va - nearest[0]:x})"
        return {
            "symbol_name": label,
            "symbol_source": ".eh_frame_hdr",
            "symbol_vaddr": fde_range[0],
            "symbol_size": fde_range[1] - fde_range[0],
            "symbol_offset": va - fde_range[0],
            "func_start_va": fde_range[0],
            "func_end_va": fde_range[1],
            "fde_range": [fde_range[0], fde_range[1]],
        }
    return {
        "symbol_name": f"near:{nearest[2]}+0x{va - nearest[0]:x}" if nearest else "unknown",
        "symbol_source": "section_only",
        "symbol_vaddr": sec_va,
        "symbol_size": sec_end_va - sec_va,
        "symbol_offset": va - sec_va,
        "func_start_va": sec_va,
        "func_end_va": sec_end_va,
        "fde_range": None,
    }


def patch_libc_seccomp_elf(
    raw_bytes: bytes,
    min_expected_sites: int = 4,
    source_name: str = "libc.so.6",
) -> tuple[bytes, dict[str, Any]]:
    """
    Programmatically locate and patch seccomp-trapped AArch64 syscall sites inside
    executable ELF sections (.text) using ELF64 symbol/FDE bounds + AArch64 decoding.
    Returns (patched_bytes, manifest_dict).
    """
    sections = _parse_elf64_sections(raw_bytes)
    syms = _parse_elf_symbols(raw_bytes, sections)
    fdes = _parse_eh_frame_hdr_fdes(raw_bytes, sections)
    build_id = _extract_gnu_build_id(raw_bytes, sections)

    banner_match = re.search(rb"GNU C Library [^\x00\n]{1,120}", raw_bytes)
    glibc_banner = banner_match.group(0).decode("utf-8", errors="replace") if banner_match else ""

    buf = bytearray(raw_bytes)
    sites: list[dict[str, Any]] = []
    scanned_sections: list[str] = []

    for sec_name, sec in sorted(sections.items(), key=lambda kv: kv[1]["sh_offset"]):
        if not (sec["sh_flags"] & SHF_EXECINSTR):
            continue
        if sec["sh_size"] < 8:
            continue
        scanned_sections.append(sec_name)
        s_off = sec["sh_offset"]
        s_va = sec["sh_addr"]
        s_size = sec["sh_size"]
        s_end_va = s_va + s_size

        for rel in range(0, s_size - 3, 4):
            off = s_off + rel
            insn = struct.unpack_from("<I", buf, off)[0]
            if insn != AARCH64_SVC0:
                continue

            svc_va = s_va + rel
            bounds = _resolve_symbol_and_bounds(svc_va, syms, fdes, s_va, s_end_va)
            func_start_off = s_off + max(0, bounds["func_start_va"] - s_va)

            # Walk backward inside the same basic block & function bounds to find movz x8/w8, #nr
            matched_nr: int | None = None
            matched_mov_off: int | None = None
            matched_mov_insn: int = 0
            for back in range(1, 12):
                cand_off = off - back * 4
                if cand_off < func_start_off:
                    break
                prev = struct.unpack_from("<I", buf, cand_off)[0]
                if _is_aarch64_control_flow(prev):
                    break
                imm = _decode_movz_x8_imm(prev)
                if imm is not None:
                    if imm in TARGET_SYSCALLS:
                        matched_nr = imm
                        matched_mov_off = cand_off
                        matched_mov_insn = prev
                    break
                if _insn_writes_x8(prev):
                    # x8 overwritten by non-immediate instruction -> stop searching
                    break

            if matched_nr is None or matched_mov_off is None:
                continue

            # Patch svc #0 -> mov x0, #-38 (-ENOSYS)
            struct.pack_into("<I", buf, off, AARCH64_MOV_X0_ENOSYS)
            sites.append({
                "file_offset": f"0x{off:x}",
                "vaddr": f"0x{svc_va:x}",
                "section": sec_name,
                "symbol_name": bounds["symbol_name"],
                "symbol_source": bounds["symbol_source"],
                "symbol_offset": f"0x{bounds['symbol_offset']:x}",
                "func_bounds": [f"0x{bounds['func_start_va']:x}", f"0x{bounds['func_end_va']:x}"],
                "syscall_nr": matched_nr,
                "syscall_name": TARGET_SYSCALLS[matched_nr],
                "mov_offset": f"0x{matched_mov_off:x}",
                "mov_distance_insns": (off - matched_mov_off) // 4,
                "mov_insn": f"0x{matched_mov_insn:08x}",
                "original_insn": f"0x{AARCH64_SVC0:08x}",
                "patched_insn": f"0x{AARCH64_MOV_X0_ENOSYS:08x}",
            })

    if len(sites) < min_expected_sites:
        raise RuntimeError(
            f"Expected >= {min_expected_sites} verified seccomp svc #0 sites in {source_name}, "
            f"found {len(sites)}: {sites}"
        )

    patched_bytes = bytes(buf)
    manifest: dict[str, Any] = {
        "schema_version": 1,
        "method": "programmatic_elf64_symbol_fde_aarch64_decoder",
        "hardcoded_offsets": False,
        "source_file": source_name,
        "glibc_banner": glibc_banner,
        "gnu_build_id": build_id,
        "input_size_bytes": len(raw_bytes),
        "input_sha256": hashlib.sha256(raw_bytes).hexdigest(),
        "output_sha256": hashlib.sha256(patched_bytes).hexdigest(),
        "scanned_exec_sections": scanned_sections,
        "target_syscalls": {str(k): v for k, v in sorted(TARGET_SYSCALLS.items())},
        "patched_site_count": len(sites),
        "patched_sites": sites,
    }
    return patched_bytes, manifest


def _build_synthetic_test_elf() -> bytes:
    """
    Construct a minimal valid AArch64 ELF64 binary with:
      - .text containing:
          func_clone3:  mov x8, #435; svc #0; ret          -> MUST PATCH
          func_rseq:    mov w8, #293; nop; svc #0; ret     -> MUST PATCH
          func_read:    mov x8, #63; svc #0; ret           -> MUST NOT PATCH (untrapped nr)
          func_branch:  mov x8, #435; b +4; svc #0; ret    -> MUST NOT PATCH (branch barrier)
          func_clobber: mov x8, #99; add x8, x8, #1; svc #0; ret -> MUST NOT PATCH (x8 clobbered)
      - .rodata containing decoy bytes [mov x8, #435; svc #0] -> MUST NOT PATCH (non-exec)
      - .dynsym + .dynstr + .shstrtab
    """
    MOV_X8_435 = 0xD2800008 | (435 << 5)
    MOV_W8_293 = 0x52800008 | (293 << 5)
    MOV_X8_63  = 0xD2800008 | (63 << 5)
    MOV_X8_99  = 0xD2800008 | (99 << 5)
    NOP        = 0xD503201F
    RET        = 0xD65F03C0
    B_PLUS_4   = 0x14000001
    ADD_X8_1   = 0x91000508  # add x8, x8, #1

    text_insns = [
        # 0x00: func_clone3 (size 12) -> svc at +4
        MOV_X8_435, AARCH64_SVC0, RET,
        # 0x0c: func_rseq (size 16) -> svc at +8
        MOV_W8_293, NOP, AARCH64_SVC0, RET,
        # 0x1c: func_read (size 12) -> untouched
        MOV_X8_63, AARCH64_SVC0, RET,
        # 0x28: func_branch (size 16) -> untouched
        MOV_X8_435, B_PLUS_4, AARCH64_SVC0, RET,
        # 0x38: func_clobber (size 16) -> untouched
        MOV_X8_99, ADD_X8_1, AARCH64_SVC0, RET,
    ]
    text_bytes = struct.pack(f"<{len(text_insns)}I", *text_insns)
    rodata_bytes = struct.pack("<2I", MOV_X8_435, AARCH64_SVC0)

    shstrtab = b"\x00.text\x00.rodata\x00.dynsym\x00.dynstr\x00.shstrtab\x00"
    dynstr = b"\x00func_clone3\x00func_rseq\x00func_read\x00func_branch\x00func_clobber\x00"

    text_va = 0x1000
    rodata_va = 0x2000

    # Offsets in file
    off_text = 0x100
    off_rodata = off_text + len(text_bytes)
    off_dynstr = off_rodata + len(rodata_bytes)
    off_dynsym = (off_dynstr + len(dynstr) + 7) & ~7

    def sym_ent(name_s: bytes, val: int, size: int) -> bytes:
        idx = dynstr.index(name_s)
        return struct.pack("<IBBHQQ", idx, (1 << 4) | 2, 0, 1, val, size)

    dynsym_bytes = (
        b"\x00" * 24
        + sym_ent(b"func_clone3", text_va + 0x00, 12)
        + sym_ent(b"func_rseq", text_va + 0x0C, 16)
        + sym_ent(b"func_read", text_va + 0x1C, 12)
        + sym_ent(b"func_branch", text_va + 0x28, 16)
        + sym_ent(b"func_clobber", text_va + 0x38, 16)
    )
    off_shstr = off_dynsym + len(dynsym_bytes)
    off_shdrs = (off_shstr + len(shstrtab) + 7) & ~7

    def shdr(name_s: bytes, stype: int, flags: int, addr: int, off: int, sz: int, link: int, entsz: int) -> bytes:
        idx = shstrtab.index(name_s) if name_s else 0
        return struct.pack("<IIQQQQIIQQ", idx, stype, flags, addr, off, sz, link, 0, 8, entsz)

    shdrs = (
        shdr(b"", 0, 0, 0, 0, 0, 0, 0)
        + shdr(b".text", 1, 0x6, text_va, off_text, len(text_bytes), 0, 0)
        + shdr(b".rodata", 1, 0x2, rodata_va, off_rodata, len(rodata_bytes), 0, 0)
        + shdr(b".dynsym", SHT_DYNSYM, 0x2, 0, off_dynsym, len(dynsym_bytes), 4, 24)
        + shdr(b".dynstr", 3, 0x2, 0, off_dynstr, len(dynstr), 0, 0)
        + shdr(b".shstrtab", 3, 0, 0, off_shstr, len(shstrtab), 0, 0)
    )

    ehdr = struct.pack(
        "<16sHHIQQQIHHHHHH",
        b"\x7fELF\x02\x01\x01" + b"\x00" * 9,
        3, EM_AARCH64, 1, 0, 0, off_shdrs, 0, 64, 0, 0, 64, 6, 5,
    )

    out = bytearray(off_shdrs + len(shdrs))
    out[0:64] = ehdr
    out[off_text : off_text + len(text_bytes)] = text_bytes
    out[off_rodata : off_rodata + len(rodata_bytes)] = rodata_bytes
    out[off_dynstr : off_dynstr + len(dynstr)] = dynstr
    out[off_dynsym : off_dynsym + len(dynsym_bytes)] = dynsym_bytes
    out[off_shstr : off_shstr + len(shstrtab)] = shstrtab
    out[off_shdrs : off_shdrs + len(shdrs)] = shdrs
    return bytes(out)


def verify_libc_patcher(out_dir: Path, libc_stock: Path) -> int:
    """Run unit tests + determinism check + manifest audit (--verify)."""
    print("[S4 Patcher Verify] 1/3 Synthetic AArch64 ELF64 unit test...")
    synth = _build_synthetic_test_elf()
    patched_synth, synth_manifest = patch_libc_seccomp_elf(
        synth, min_expected_sites=2, source_name="synthetic_test.so"
    )
    assert synth_manifest["patched_site_count"] == 2, f"Expected 2 sites, got {synth_manifest}"
    names = [s["symbol_name"] for s in synth_manifest["patched_sites"]]
    assert names == ["func_clone3", "func_rseq"], f"Unexpected patched symbols: {names}"
    # Verify .rodata decoy and negative .text decoys were NOT modified
    secs = _parse_elf64_sections(patched_synth)
    ro_off = secs[".rodata"]["sh_offset"]
    assert struct.unpack_from("<I", patched_synth, ro_off + 4)[0] == AARCH64_SVC0, ".rodata decoy was modified!"
    tx_off = secs[".text"]["sh_offset"]
    assert struct.unpack_from("<I", patched_synth, tx_off + 0x04)[0] == AARCH64_MOV_X0_ENOSYS
    assert struct.unpack_from("<I", patched_synth, tx_off + 0x14)[0] == AARCH64_MOV_X0_ENOSYS
    assert struct.unpack_from("<I", patched_synth, tx_off + 0x20)[0] == AARCH64_SVC0, "func_read was modified!"
    assert struct.unpack_from("<I", patched_synth, tx_off + 0x30)[0] == AARCH64_SVC0, "func_branch was modified!"
    assert struct.unpack_from("<I", patched_synth, tx_off + 0x40)[0] == AARCH64_SVC0, "func_clobber was modified!"
    print("  PASS: 2/2 positive sites patched, 4/4 negative decoys (.rodata/read/branch/clobber) preserved!")

    if not libc_stock.exists():
        print(f"[S4 Patcher Verify] ERROR: stock libc not found at {libc_stock}", file=sys.stderr)
        return 1

    print("[S4 Patcher Verify] 2/3 Stock Ubuntu 24.04 libc.so.6 determinism check...")
    stock_bytes = libc_stock.read_bytes()
    p1, m1 = patch_libc_seccomp_elf(stock_bytes, min_expected_sites=4, source_name=libc_stock.name)
    p2, m2 = patch_libc_seccomp_elf(stock_bytes, min_expected_sites=4, source_name=libc_stock.name)
    assert p1 == p2 and m1 == m2, "Non-deterministic patch output!"
    nrs = sorted(s["syscall_nr"] for s in m1["patched_sites"])
    for req_nr in (99, 293, 435, 439):
        assert req_nr in nrs, f"Missing required syscall {req_nr} in patched sites: {nrs}"
    print(f"  PASS: Deterministic ({m1['patched_site_count']} sites, syscalls={nrs}, sha256={m1['output_sha256'][:16]}...)")

    print("[Patcher Verify] 3/3 Cross-checking build/android/libc_patch_manifest.json & guest_runtime.zip...")
    manifest_path = out_dir / "libc_patch_manifest.json"
    if manifest_path.exists():
        disk_m = json.loads(manifest_path.read_text())
        assert disk_m["output_sha256"] == m1["output_sha256"], "Manifest SHA mismatch!"
        assert disk_m["hardcoded_offsets"] is False
        zip_path = out_dir / "guest_runtime.zip"
        if zip_path.exists():
            with zipfile.ZipFile(zip_path, "r") as zf:
                zip_libc = zf.read("lib/libc.so.6")
                assert hashlib.sha256(zip_libc).hexdigest() == m1["output_sha256"], "guest_runtime.zip libc SHA mismatch!"
        print(f"  PASS: {manifest_path} & guest_runtime.zip match byte-for-byte!")
    else:
        print(f"  NOTE: {manifest_path} not yet written (will be created on package run)")

    return 0


# =============================================================================
# Ubuntu Package Fetcher & Runtime Packager
# =============================================================================

def parse_packages_index(cache_dir: Path, force_refresh: bool = False) -> dict[str, str]:
    index_cache = cache_dir / "noble_arm64_index_v2.json"
    if index_cache.exists() and not force_refresh:
        cached = json.loads(index_cache.read_text())
        if all(p in cached for p in REQUIRED_PKGS):
            return cached

    pkg_map: dict[str, str] = {}
    for name, url in [("main", PACKAGES_URL), ("universe", UNIVERSE_URL)]:
        print(f"[S4 Runtime] Fetching Ubuntu noble arm64 {name} index...")
        with urllib.request.urlopen(url, timeout=60) as resp:
            raw = gzip.decompress(resp.read()).decode("utf-8", errors="replace")
        cur_pkg = None
        for line in raw.splitlines():
            if line.startswith("Package: "):
                cur_pkg = line[len("Package: "):].strip()
            elif line.startswith("Filename: ") and cur_pkg:
                if cur_pkg in REQUIRED_PKGS and cur_pkg not in pkg_map:
                    pkg_map[cur_pkg] = line[len("Filename: "):].strip()
            elif line == "":
                cur_pkg = None

    index_cache.write_text(json.dumps(pkg_map, indent=2))
    return pkg_map


def extract_deb(deb_path: Path, root_dir: Path) -> None:
    """Extract data.tar.* from a .deb archive using ar + tar (no dpkg needed)."""
    tmp = deb_path.parent / (deb_path.stem + "_extract")
    if tmp.exists():
        shutil.rmtree(tmp)
    tmp.mkdir(parents=True)
    subprocess.run(["ar", "x", str(deb_path)], cwd=tmp, check=True)
    data_tar = None
    for cand in tmp.glob("data.tar*"):
        data_tar = cand
        break
    if data_tar is None:
        raise RuntimeError(f"No data.tar* in {deb_path}")
    subprocess.run(["tar", "-xf", str(data_tar), "-C", str(root_dir)], check=True)
    shutil.rmtree(tmp)


# Valve depot SONAME & collapsed-symlink map (metadata JSON ONLY — zero Valve binaries bundled!)
VALVE_BIN_SYMLINKS = {
    "game/bin/linuxsteamrtarm64/libfontconfig.so": "libfontconfig.so.1.14.0",
    "game/bin/linuxsteamrtarm64/libfontconfig.so.1": "libfontconfig.so.1.14.0",
    "game/bin/linuxsteamrtarm64/libfreetype.so": "libfreetype.so.6.20.2",
    "game/bin/linuxsteamrtarm64/libfreetype.so.6": "libfreetype.so.6.20.2",
    "game/bin/linuxsteamrtarm64/libharfbuzz-gobject.so": "libharfbuzz-gobject.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz-gobject.so.0": "libharfbuzz-gobject.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz-icu.so": "libharfbuzz-icu.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz-icu.so.0": "libharfbuzz-icu.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz-subset.so": "libharfbuzz-subset.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz-subset.so.0": "libharfbuzz-subset.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz.so": "libharfbuzz.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libharfbuzz.so.0": "libharfbuzz.so.0.61010.0",
    "game/bin/linuxsteamrtarm64/libpango-1.0.so": "libpango-1.0.so.0.5102.0",
    "game/bin/linuxsteamrtarm64/libpango-1.0.so.0": "libpango-1.0.so.0.5102.0",
    "game/bin/linuxsteamrtarm64/libpangoft2-1.0.so": "libpangoft2-1.0.so.0.5102.0",
    "game/bin/linuxsteamrtarm64/libpangoft2-1.0.so.0": "libpangoft2-1.0.so.0.5102.0",
    "game/bin/linuxsteamrtarm64/libavcodec.so": "libavcodec.so.58.91.100",
    "game/bin/linuxsteamrtarm64/libavcodec.so.58": "libavcodec.so.58.91.100",
    "game/bin/linuxsteamrtarm64/libavformat.so": "libavformat.so.58.45.100",
    "game/bin/linuxsteamrtarm64/libavformat.so.58": "libavformat.so.58.45.100",
    "game/bin/linuxsteamrtarm64/libavresample.so": "libavresample.so.4.0.0",
    "game/bin/linuxsteamrtarm64/libavresample.so.4": "libavresample.so.4.0.0",
    "game/bin/linuxsteamrtarm64/libavutil.so": "libavutil.so.56.51.100",
    "game/bin/linuxsteamrtarm64/libavutil.so.56": "libavutil.so.56.51.100",
    "game/bin/linuxsteamrtarm64/libswscale.so": "libswscale.so.5.7.100",
    "game/bin/linuxsteamrtarm64/libswscale.so.5": "libswscale.so.5.7.100",
    "game/bin/linuxsteamrtarm64/libSDL2-2.0.so.0": "libSDL2.so",
}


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


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    _load_env_local(repo_root)

    parser = argparse.ArgumentParser(description="Package clean-room PLyx guest runtime & patch stock libc.so.6")
    parser.add_argument("out_dir", nargs="?", default=None, help="Output directory (default: build/android)")
    parser.add_argument("--verify", action="store_true", help="Run programmatic libc patcher unit tests & manifest audit")
    args = parser.parse_args()

    android_root = Path(__file__).resolve().parent
    out_dir = Path(args.out_dir) if args.out_dir else (repo_root / "build" / "android")
    out_dir.mkdir(parents=True, exist_ok=True)

    cache_dir = repo_root / "third_party" / "s4-ubuntu-arm64"
    deb_dir = cache_dir / "debs"
    root_dir = cache_dir / "rootfs"
    deb_dir.mkdir(parents=True, exist_ok=True)
    root_dir.mkdir(parents=True, exist_ok=True)

    lib_src = root_dir / "usr" / "lib" / "aarch64-linux-gnu"
    if not lib_src.exists():
        lib_src = root_dir / "lib" / "aarch64-linux-gnu"

    if args.verify:
        libc_stock = (lib_src / "libc.so.6").resolve() if (lib_src / "libc.so.6").exists() else (lib_src / "libc.so.6")
        return verify_libc_patcher(out_dir, libc_stock)

    stamp = cache_dir / ".extracted_v2_hla_closure"
    if not stamp.exists():
        pkg_map = parse_packages_index(cache_dir)
        missing = [p for p in REQUIRED_PKGS if p not in pkg_map]
        if missing:
            print(f"[S4 Runtime] WARNING: missing packages in index: {missing}", file=sys.stderr)
        for pkg in REQUIRED_PKGS:
            if pkg not in pkg_map:
                continue
            rel_url = pkg_map[pkg]
            deb_file = deb_dir / Path(rel_url).name
            if not deb_file.exists():
                url = f"{UBUNTU_BASE}/{rel_url}"
                print(f"[S4 Runtime] Downloading {pkg} ({deb_file.name})...")
                tmp_deb = deb_file.with_suffix(".deb.tmp")
                subprocess.run(
                    ["curl", "-fSL", "--retry", "4", "--retry-delay", "1", "-o", str(tmp_deb), url],
                    check=True,
                )
                tmp_deb.rename(deb_file)
            extract_deb(deb_file, root_dir)
        stamp.write_text("ok\n")

    lib_src = root_dir / "usr" / "lib" / "aarch64-linux-gnu"
    if not lib_src.exists():
        lib_src = root_dir / "lib" / "aarch64-linux-gnu"

    ld_src = lib_src / "ld-linux-aarch64.so.1"
    if not ld_src.exists():
        alt = root_dir / "lib" / "ld-linux-aarch64.so.1"
        if alt.exists():
            ld_src = alt.resolve()
    if not ld_src.exists():
        raise RuntimeError(f"Could not locate ld-linux-aarch64.so.1 under {root_dir}")

    ld_dst = out_dir / "libld_linux.so"
    shutil.copy2(ld_src.resolve(), ld_dst)
    os.chmod(ld_dst, 0o755)
    print(f"[S4 Runtime] Copied stock Ubuntu glibc linker -> {ld_dst} ({ld_dst.stat().st_size} bytes)")

    # Programmatically patch stock Ubuntu 24.04 libc.so.6 and write JSON audit report
    libc_src = (lib_src / "libc.so.6").resolve()
    patched_libc, libc_manifest = patch_libc_seccomp_elf(
        libc_src.read_bytes(), min_expected_sites=4, source_name=libc_src.name
    )
    manifest_path = out_dir / "libc_patch_manifest.json"
    manifest_path.write_text(json.dumps(libc_manifest, indent=2) + "\n")
    print(
        f"[S4 Runtime] Programmatically patched {libc_manifest['patched_site_count']} seccomp svc #0 sites "
        f"in stock libc.so.6 -> {manifest_path}"
    )
    for s in libc_manifest["patched_sites"]:
        print(f"    {s['file_offset']} ({s['syscall_name']}={s['syscall_nr']}) in {s['symbol_name']}+{s['symbol_offset']}")

    # Assemble clean guest_runtime.zip
    zip_path = out_dir / "guest_runtime.zip"
    added_names: set[str] = set()
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for p in sorted(lib_src.iterdir()):
            if ".so" not in p.name:
                continue
            if p.name.endswith(".a") or p.name.endswith(".o") or p.name.endswith(".py"):
                continue
            # Never bundle an Ubuntu libasound.so.2 — our clean-room S4 audio bridge owns it!
            if p.name.startswith("libasound"):
                continue
            target = p.resolve()
            if not target.is_file():
                continue
            arcname = f"lib/{p.name}"
            if arcname in added_names:
                continue
            if p.name == "libc.so.6":
                zf.writestr(arcname, patched_libc)
            else:
                zf.write(target, arcname)
            added_names.add(arcname)

        # Ensure libSPIRV-Tools.so is present (build from official Ubuntu libSPIRV-Tools.a if needed)
        spirv_so = out_dir / "libSPIRV-Tools.so"
        spirv_a = lib_src / "libSPIRV-Tools.a"
        zig_bin = os.environ.get("ZIG") or shutil.which("zig") or "/opt/homebrew/bin/zig"
        if not spirv_so.exists() and spirv_a.exists():
            subprocess.run(
                [
                    zig_bin, "c++", "-target", "aarch64-linux-gnu.2.38",
                    "-shared", "-Wl,-soname,libSPIRV-Tools.so",
                    "-Wl,--whole-archive", str(spirv_a), "-Wl,--no-whole-archive",
                    "-o", str(spirv_so),
                ],
                check=True,
            )
            print(f"[Runtime] Built clean libSPIRV-Tools.so from Ubuntu libSPIRV-Tools.a ({spirv_so.stat().st_size} bytes)")
        if spirv_so.exists() and "lib/libSPIRV-Tools.so" not in added_names:
            zf.write(spirv_so, "lib/libSPIRV-Tools.so")
            added_names.add("lib/libSPIRV-Tools.so")

        # Clean-room ALSA -> AAudio bridge (libasound.so.2)
        alsa_so = out_dir / "libasound.so.2"
        if alsa_so.exists():
            zf.write(alsa_so, "lib/libasound.so.2")
            added_names.add("lib/libasound.so.2")
            print(f"[Runtime] Bundled clean-room libasound.so.2 ({alsa_so.stat().st_size} bytes)")

        # Clean-room platform preload shim (libpico_platform.so)
        plat_so = repo_root / "build" / "runtime" / "platform" / "libpico_platform.so"
        if plat_so.exists():
            zf.write(plat_so, "lib/libpico_platform.so")
            added_names.add("lib/libpico_platform.so")
            print(f"[Runtime] Bundled clean-room libpico_platform.so ({plat_so.stat().st_size} bytes)")

        # Open-source gbe_fork offline SteamAPI (libsteam_api.so + steam_settings/)
        steam_dir = repo_root / "build" / "runtime" / "steam"
        steam_so = steam_dir / "libsteam_api.so"
        if steam_so.exists():
            zf.write(steam_so, "lib/s1_gbe/libsteam_api.so")
            added_names.add("lib/s1_gbe/libsteam_api.so")
            steam_cfg = steam_dir / "steam_settings"
            if steam_cfg.is_dir():
                for cfg_f in sorted(steam_cfg.rglob("*")):
                    if cfg_f.is_file():
                        rel = cfg_f.relative_to(steam_dir)
                        zf.write(cfg_f, f"lib/s1_gbe/{rel}")
                        added_names.add(f"lib/s1_gbe/{rel}")
            print(f"[Runtime] Bundled open-source gbe_fork libsteam_api.so ({steam_so.stat().st_size} bytes)")

        # Self-built Mesa Turnip ICD (Adreno 840 ETFR + LRZ + ir3 UBO fix)
        turnip_candidates = [
            repo_root / "build" / "runtime" / "turnip" / "turnip-s2",
            repo_root / "build" / "runtime" / "turnip",
        ]
        turnip_dir = next((d for d in turnip_candidates if (d / "libvulkan_freedreno.so").exists()), None)
        if turnip_dir is not None:
            turnip_so = turnip_dir / "libvulkan_freedreno.so"
            zf.write(turnip_so, "libvulkan_freedreno.so")
            added_names.add("libvulkan_freedreno.so")
            turnip_icd = turnip_dir / "turnip_icd.json"
            if turnip_icd.exists():
                zf.write(turnip_icd, "turnip_icd.json")
            else:
                icd = {
                    "file_format_version": "1.0.1",
                    "ICD": {
                        "library_path": "./libvulkan_freedreno.so",
                        "api_version": "1.4.370",
                        "library_arch": "64",
                    },
                }
                zf.writestr("turnip_icd.json", json.dumps(icd, indent=2) + "\n")
            drirc = turnip_dir / "00-pico-turnip.conf"
            if drirc.exists():
                zf.write(drirc, "drirc.d/00-pico-turnip.conf")
            print(f"[Runtime] Bundled self-built Mesa Turnip ({turnip_so.stat().st_size} bytes)")

        # Clean-room xrizer vrclient.so
        openvr_candidates = [
            repo_root / "build" / "runtime" / "openvr" / "bin" / "linuxarm64" / "vrclient.so",
            repo_root / "build" / "runtime" / "openvr" / "vrclient.so",
        ]
        openvr_so = next((c for c in openvr_candidates if c.exists()), None)
        if openvr_so:
            zf.write(openvr_so, "xrizer/bin/linuxarm64/vrclient.so")
            added_names.add("xrizer/bin/linuxarm64/vrclient.so")
            print(f"[Runtime] Bundled xrizer vrclient.so ({openvr_so.stat().st_size} bytes) from {openvr_so}")
        else:
            print("[Runtime] WARNING: build/runtime/openvr/**/vrclient.so not built yet", file=sys.stderr)

        # Clean-room PLyx launch script run_plyx.sh
        launch_sh = android_root / "scripts" / "run_plyx.sh"
        if launch_sh.exists():
            zf.write(launch_sh, "run_plyx.sh")
            added_names.add("run_plyx.sh")

        # Valve SONAME symlink map JSON (~1 KB metadata only — ZERO Valve code!)
        zf.writestr("valve_symlinks.json", json.dumps(VALVE_BIN_SYMLINKS, indent=2, sort_keys=True) + "\n")
        added_names.add("valve_symlinks.json")

        # Embed libc patch manifest for on-device transparency
        zf.write(manifest_path, "libc_patch_manifest.json")
        added_names.add("libc_patch_manifest.json")

    print(f"[Runtime] Built {zip_path} ({zip_path.stat().st_size:,} bytes, {len(added_names)} entries)")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
