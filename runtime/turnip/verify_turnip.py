#!/usr/bin/env python3
"""Offline ELF, ABI, DT_NEEDED, ICD, WSI, extension, and Adreno 840 verifier for S2 Turnip."""

import argparse
import hashlib
import io
import json
import os
import re
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent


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


def _find_ndk_tool(name: str) -> Path:
    sdk = Path(os.environ.get("ANDROID_HOME", str(Path.home() / "Library/Android/sdk")))
    if not sdk.is_dir() and (Path.home() / "Android/Sdk").is_dir():
        sdk = Path.home() / "Android/Sdk"
    ndk = Path(os.environ.get("ANDROID_NDK_HOME", str(sdk / "ndk/29.0.14206865")))
    for host in ("darwin-x86_64", "darwin-arm64", "linux-x86_64"):
        cand = ndk / "toolchains/llvm/prebuilt" / host / "bin" / name
        if cand.is_file():
            return cand
    return Path(name)


_load_env_local(ROOT)
DEFAULT_OUT_DIR = ROOT / "build" / "runtime" / "turnip" / "turnip-s2"
DEFAULT_REPORT = ROOT / "build" / "runtime" / "turnip" / "turnip_verification.json"
GUEST_RT_ZIP = ROOT / "build" / "android" / "guest_runtime.zip"
UBUNTU_RUNTIME_LIBS = ROOT / "third_party" / "s4-ubuntu-arm64" / "rootfs" / "usr" / "lib" / "aarch64-linux-gnu"
READELF = _find_ndk_tool("llvm-readelf")
OBJDUMP = _find_ndk_tool("llvm-objdump")

REQUIRED_INSTANCE_EXTS = [
    "VK_KHR_surface",
    "VK_KHR_xcb_surface",
    "VK_KHR_xlib_surface",
    "VK_KHR_wayland_surface",
    "VK_KHR_get_physical_device_properties2",
]

REQUIRED_DEVICE_EXTS = [
    "VK_KHR_swapchain",
    "VK_KHR_external_memory_fd",
    "VK_EXT_external_memory_dma_buf",
    "VK_EXT_image_drm_format_modifier",
    "VK_KHR_descriptor_update_template",
    "VK_KHR_image_format_list",
    "VK_KHR_maintenance1",
    "VK_KHR_maintenance2",
    "VK_EXT_separate_stencil_usage",
    "VK_KHR_swapchain_mutable_format",
    "VK_KHR_dynamic_rendering",
    "VK_KHR_dynamic_rendering_local_read",
    "VK_KHR_depth_stencil_resolve",
    "VK_KHR_create_renderpass2",
    "VK_EXT_fragment_density_map",
    "VK_EXT_fragment_density_map_offset",
    "VK_QCOM_multiview_per_view_viewports",
    "VK_QCOM_multiview_per_view_render_areas",
    "VK_EXT_host_image_copy",
    "VK_EXT_extended_dynamic_state",
    "VK_EXT_extended_dynamic_state3",
    "VK_EXT_sample_locations",
    "VK_KHR_multiview",
]

MAX_GLIBC = (2, 38)
MAX_GLIBCXX = (3, 4, 32)


def ver_tuple(s: str) -> tuple[int, ...]:
    return tuple(int(p) for p in s.split("."))


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_guest_runtime_libs_and_symbols(needed: list[str]) -> tuple[set[str], set[str]]:
    """Return (available SONAMEs, exported defined symbols from needed libs) in Ubuntu guest runtime."""
    import tempfile

    available: set[str] = set()
    needed_set = set(needed) | {"ld-linux-aarch64.so.1"}
    provided_syms: set[str] = set()

    if GUEST_RT_ZIP.exists():
        with tempfile.TemporaryDirectory() as td:
            with zipfile.ZipFile(GUEST_RT_ZIP) as ep:
                for name in ep.namelist():
                    if not name.startswith("lib/") or name.count("/") != 1 or name == "lib/":
                        continue
                    fname = name.split("/", 1)[1]
                    available.add(fname)
                    m = re.match(r"^(lib[^.]+\.so\.\d+)\..+$", fname)
                    if m:
                        available.add(m.group(1))
                    if fname in needed_set or (m and m.group(1) in needed_set):
                        p = Path(td) / fname
                        p.write_bytes(ep.read(name))
                        out = run_readelf(["--dyn-syms"], p)
                        for line in out.splitlines():
                            parts = line.split()
                            if len(parts) < 8 or not parts[0].endswith(":"):
                                continue
                            bind, ndx, sym = parts[4], parts[6], parts[7]
                            if ndx != "UND" and bind in ("GLOBAL", "WEAK"):
                                provided_syms.add(sym.split("@")[0])
        return available, provided_syms

    if UBUNTU_RUNTIME_LIBS.is_dir():
        for p in UBUNTU_RUNTIME_LIBS.iterdir():
            if ".so" not in p.name:
                continue
            fname = p.name
            available.add(fname)
            m = re.match(r"^(lib[^.]+\.so\.\d+)\..+$", fname)
            if m:
                available.add(m.group(1))
            if fname in needed_set or (m and m.group(1) in needed_set):
                out = run_readelf(["--dyn-syms"], p.resolve())
                for line in out.splitlines():
                    parts = line.split()
                    if len(parts) < 8 or not parts[0].endswith(":"):
                        continue
                    bind, ndx, sym = parts[4], parts[6], parts[7]
                    if ndx != "UND" and bind in ("GLOBAL", "WEAK"):
                        provided_syms.add(sym.split("@")[0])
    return available, provided_syms


def parse_strong_und_symbols(so_path: Path) -> list[str]:
    out = run_readelf(["--dyn-syms"], so_path)
    und = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 8 or not parts[0].endswith(":"):
            continue
        bind, ndx, sym = parts[4], parts[6], parts[7]
        if ndx == "UND" and bind == "GLOBAL":
            und.append(sym.split("@")[0])
    return sorted(set(und))


def run_readelf(args: list[str], so_path: Path) -> str:
    return subprocess.check_output([str(READELF), *args, str(so_path)], text=True, stderr=subprocess.STDOUT)


def parse_elf_header(so_path: Path) -> dict[str, str]:
    out = run_readelf(["-h"], so_path)
    info = {}
    for key in ("Class", "Data", "Type", "Machine"):
        m = re.search(rf"^\s*{key}:\s*(.+)$", out, re.MULTILINE)
        info[key] = m.group(1).strip() if m else ""
    return info


def parse_dynamic(so_path: Path) -> dict:
    out = run_readelf(["-d"], so_path)
    needed = re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", out)
    soname_m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
    rpaths = re.findall(r"\((?:RPATH|RUNPATH)\)\s+Library (?:rpath|runpath):\s+\[([^\]]+)\]", out)
    return {
        "soname": soname_m.group(1) if soname_m else None,
        "needed": needed,
        "rpaths": rpaths,
    }


def parse_versions(so_path: Path) -> dict:
    out = run_readelf(["-V"], so_path)
    in_verneed = False
    cur_file = None
    verneed: dict[str, list[str]] = {}
    for line in out.splitlines():
        if "Version needs section" in line:
            in_verneed = True
            continue
        if not in_verneed:
            continue
        fm = re.search(r"File:\s+(\S+)", line)
        if fm:
            cur_file = fm.group(1)
            verneed.setdefault(cur_file, [])
            continue
        nm = re.search(r"Name:\s+(\S+)", line)
        if nm and cur_file:
            verneed[cur_file].append(nm.group(1))

    glibc_vers = []
    glibcxx_vers = []
    for vers in verneed.values():
        for v in vers:
            if v.startswith("GLIBC_"):
                glibc_vers.append(v.split("_", 1)[1])
            elif v.startswith("GLIBCXX_"):
                glibcxx_vers.append(v.split("_", 1)[1])

    max_glibc = max(glibc_vers, key=ver_tuple) if glibc_vers else None
    max_glibcxx = max(glibcxx_vers, key=ver_tuple) if glibcxx_vers else None
    return {
        "verneed": verneed,
        "max_glibc": max_glibc,
        "max_glibcxx": max_glibcxx,
    }


def parse_exports(so_path: Path) -> list[str]:
    out = run_readelf(["--dyn-syms"], so_path)
    exports = []
    for line in out.splitlines():
        # Num: Value Size Type Bind Vis Ndx Name
        parts = line.split()
        if len(parts) < 8 or not parts[0].endswith(":"):
            continue
        bind, vis, ndx, name = parts[4], parts[5], parts[6], parts[7]
        if bind in ("GLOBAL", "WEAK") and vis == "DEFAULT" and ndx != "UND":
            exports.append(name.split("@")[0])
    return sorted(set(exports))


def check_binary_strings_and_markers(so_path: Path) -> dict:
    raw = so_path.read_bytes()

    def has_cstr(s: str) -> bool:
        return (s.encode("ascii") + b"\x00") in raw

    inst_present = {e: has_cstr(e) for e in REQUIRED_INSTANCE_EXTS}
    dev_present = {e: has_cstr(e) for e in REQUIRED_DEVICE_EXTS}

    extra_exts = [
        "VK_EXT_custom_resolve",
        "VK_QCOM_fragment_density_map_offset",
        "VK_KHR_wayland_surface",
        "VK_KHR_xcb_surface",
        "VK_KHR_xlib_surface",
    ]
    extra_present = {e: has_cstr(e) for e in extra_exts}

    # Check Adreno 840 chip_id 0xffff44050a31 (little-endian 64-bit) in binary data
    chip_id_le = struct.pack("<Q", 0xFFFF44050A31)
    has_a840_chip_id = chip_id_le in raw
    has_a840_name = has_cstr("Adreno (TM) 840")

    # Check KGSL & MSM KMD markers, LRZ debug option, xmlconfig/drirc options
    markers = {
        "adreno_840_name": has_cstr("Adreno (TM) 840"),
        "adreno_840_chip_id_0xffff44050a31": has_a840_chip_id,
        "kgsl_device_path": has_cstr("/dev/kgsl-3d0"),
        "msm_kmd": has_cstr("msm"),
        "tu_debug_nolrz": has_cstr("nolrz"),
        "tu_debug_fdmoffset": has_cstr("fdmoffset"),
        "xmlconfig_drirc_configdir": has_cstr("DRIRC_CONFIGDIR"),
        "drirc_tu_emulate_alpha_to_coverage": has_cstr("tu_emulate_alpha_to_coverage"),
        "drirc_tu_disable_conservative_fdm_binning": has_cstr("tu_disable_conservative_fdm_binning"),
        "turnip_driver_name": has_cstr("turnip Mesa driver"),
    }

    # Extract Mesa version string embedded in binary
    ver_m = re.search(rb"Mesa \d+\.\d+\.\d+[^\x00]{0,60}", raw)
    mesa_version_str = ver_m.group(0).decode("ascii", errors="replace") if ver_m else None

    return {
        "mesa_version_string": mesa_version_str,
        "instance_extensions": inst_present,
        "device_extensions": dev_present,
        "extra_extensions": extra_present,
        "markers": markers,
    }


def verify_icd_and_drirc(out_dir: Path) -> dict:
    icd_path = out_dir / "turnip_icd.json"
    drirc_path = out_dir / "00-pico-turnip.conf"

    icd = json.loads(icd_path.read_text(encoding="utf-8"))
    icd_ok = (
        icd.get("file_format_version") == "1.0.1"
        and icd.get("ICD", {}).get("library_path") == "./libvulkan_freedreno.so"
        and icd.get("ICD", {}).get("library_arch") == "64"
        and bool(icd.get("ICD", {}).get("api_version"))
    )

    tree = ET.parse(drirc_path)
    root = tree.getroot()
    opts = {}
    for app in root.findall(".//device[@driver='turnip']/application[@application_name_match='hlvr']"):
        for opt in app.findall("option"):
            opts[opt.attrib["name"]] = opt.attrib["value"]
    drirc_ok = (
        opts.get("tu_emulate_alpha_to_coverage") == "true"
        and opts.get("tu_disable_conservative_fdm_binning") == "true"
    )
    return {
        "icd_ok": icd_ok,
        "icd": icd,
        "drirc_ok": drirc_ok,
        "drirc_options": opts,
    }


def audit_sections_and_isa(so_path: Path) -> dict:
    secs = run_readelf(["-S"], so_path)
    text_size = 0
    rodata_size = 0
    for line in secs.splitlines():
        if " .text " in line:
            m = re.search(r"\.text\s+\S+\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)", line)
            if m:
                text_size = int(m.group(1), 16)
        elif " .rodata " in line:
            m = re.search(r"\.rodata\s+\S+\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)", line)
            if m:
                rodata_size = int(m.group(1), 16)

    dynsym = run_readelf(["--dyn-syms"], so_path)
    assert_fail_imports = sum(1 for l in dynsym.splitlines() if "__assert_fail" in l)

    # Disassemble unstripped build artifact when present and matching build-id so we can
    # attribute every instruction to its exact symbol (distinguishing Mesa code from Zig's
    # prebuilt static LLVM libunwind DWARF SVE/SME unwinder stubs).
    unstripped = ROOT / "third_party/mesa/_build-s2-arm64/src/freedreno/vulkan/libvulkan_freedreno.so"
    dis_target = so_path
    attributed_symbols = False
    if unstripped.exists():
        b_id_stripped = run_readelf(["-n"], so_path)
        b_id_unstripped = run_readelf(["-n"], unstripped)
        m1 = re.search(r"Build ID:\s*([0-9a-fA-F]+)", b_id_stripped)
        m2 = re.search(r"Build ID:\s*([0-9a-fA-F]+)", b_id_unstripped)
        if m1 and m2 and m1.group(1) == m2.group(1):
            dis_target = unstripped
            attributed_symbols = True

    dis = subprocess.check_output([str(OBJDUMP), "-d", str(dis_target)], text=True, stderr=subprocess.STDOUT)
    lse_pat = re.compile(r"\t(?:ldadd|stadd|ldclr|stclr|ldeor|steor|ldset|stset|ldsmax|stsmax|ldsmin|stsmin|ldumax|stumax|ldumin|stumin|swp|cas)[a-z0-9]*\t")
    llsc_pat = re.compile(r"\t(?:ldxr|stxr|ldaxr|stlxr|ldxp|stxp|ldaxp|stlxp)[a-z0-9]*\t")
    rcpc_pat = re.compile(r"\t(?:ldapr|ldapur|stlur)[a-z0-9]*\t")
    # Disallowed ISA mnemonics/operands: SVE/SVE2, SME, crypto/SHA/SM4, RNG
    sve_sme_pat = re.compile(r"\t(?:while(?:lt|le|lo|ls|hi|hs|ge|gt)|ptrue|pfalse|rdvl|addvl|cnt[bhwd]|smstart|smstop|zero\s+\{za|aese|aesd|aesmc|aesimc|sha1|sha256|sha512|sm4|eor3|rax1|xar|bcax)\b|,\s*z[0-9]+\.[bhsdq]\b|\tz[0-9]+\.[bhsdq],")
    rng_pat = re.compile(r"\bmrs\b.*\brndr")

    lse_count = 0
    llsc_count = 0
    rcpc_count = 0
    plt_calls = 0
    mesa_plt_calls = 0
    mesa_disallowed_count = 0
    libunwind_stub_count = 0
    disallowed_samples: list[str] = []

    cur_fn = ""
    for line in dis.splitlines():
        fm = re.match(r"^[0-9a-f]+ <(.+)>:$", line)
        if fm:
            cur_fn = fm.group(1)
            continue
        if "\t" not in line:
            continue
        is_zig_rt = attributed_symbols and (
            cur_fn.startswith(("_ZN9libunwind", "__libunwind_", "_Unwind_", "_ZNSt3__1", "__cxa_"))
        )
        if "@plt>" in line and "\tbl\t" in line:
            plt_calls += 1
            if not is_zig_rt:
                mesa_plt_calls += 1
        if lse_pat.search(line):
            lse_count += 1
        if llsc_pat.search(line):
            llsc_count += 1
        if rcpc_pat.search(line):
            rcpc_count += 1
        if sve_sme_pat.search(line) or rng_pat.search(line):
            if attributed_symbols and cur_fn.startswith(("_ZN9libunwind", "__libunwind_")):
                libunwind_stub_count += 1
            else:
                mesa_disallowed_count += 1
                if len(disallowed_samples) < 10:
                    disallowed_samples.append(f"{cur_fn}: {line.strip()}")

    return {
        "text_size_bytes": text_size,
        "rodata_size_bytes": rodata_size,
        "assert_fail_imports": assert_fail_imports,
        "lse_atomics": lse_count,
        "llsc_atomics": llsc_count,
        "rcpc_insns": rcpc_count,
        "plt_calls_total": plt_calls,
        "plt_calls_mesa": mesa_plt_calls if attributed_symbols else None,
        "attributed_via_unstripped": attributed_symbols,
        "mesa_disallowed_isa_count": mesa_disallowed_count,
        "libunwind_dwarf_stub_count": libunwind_stub_count,
        "disallowed_isa_samples": disallowed_samples,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--report", type=Path, default=DEFAULT_REPORT)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    out_dir = args.dir
    so_path = out_dir / "libvulkan_freedreno.so"
    if not so_path.exists():
        print(f"FAIL: {so_path} does not exist", file=sys.stderr)
        return 1

    hdr = parse_elf_header(so_path)
    dyn = parse_dynamic(so_path)
    available_libs, provided_syms = load_guest_runtime_libs_and_symbols(dyn["needed"])
    strong_und = parse_strong_und_symbols(so_path)
    missing_strong_und = [s for s in strong_und if s not in provided_syms]

    vers = parse_versions(so_path)
    exports = parse_exports(so_path)
    content = check_binary_strings_and_markers(so_path)
    aux = verify_icd_and_drirc(out_dir)
    isa = audit_sections_and_isa(so_path)

    missing_needed = [lib for lib in dyn["needed"] if lib not in available_libs]
    missing_inst_ext = [e for e, ok in content["instance_extensions"].items() if not ok]
    missing_dev_ext = [e for e, ok in content["device_extensions"].items() if not ok]
    leaked_cpp_exports = [s for s in exports if s.startswith("_Z")]

    checks = {
        "elf64_lsb_dyn_aarch64": (
            hdr["Class"] == "ELF64"
            and "little endian" in hdr["Data"]
            and "DYN" in hdr["Type"]
            and hdr["Machine"] == "AArch64"
        ),
        "soname_libvulkan_freedreno": dyn["soname"] == "libvulkan_freedreno.so",
        "no_host_rpath": len(dyn["rpaths"]) == 0,
        "zero_missing_dt_needed": len(missing_needed) == 0,
        "zero_missing_strong_und_symbols": len(missing_strong_und) == 0,
        "max_glibc_le_2_38": (vers["max_glibc"] is not None and ver_tuple(vers["max_glibc"]) <= MAX_GLIBC),
        "max_glibcxx_le_3_4_32_or_static": (
            vers["max_glibcxx"] is None or ver_tuple(vers["max_glibcxx"]) <= MAX_GLIBCXX
        ),
        "exports_vk_icdGetInstanceProcAddr": "vk_icdGetInstanceProcAddr" in exports,
        "exports_vk_icdNegotiateLoaderICDInterfaceVersion": "vk_icdNegotiateLoaderICDInterfaceVersion" in exports,
        "no_leaked_cpp_exports": len(leaked_cpp_exports) == 0,
        "all_5_instance_extensions": len(missing_inst_ext) == 0,
        "all_23_device_extensions": len(missing_dev_ext) == 0,
        "ext_custom_resolve_present": content["extra_extensions"]["VK_EXT_custom_resolve"],
        "adreno_840_supported": (
            content["markers"]["adreno_840_name"] and content["markers"]["adreno_840_chip_id_0xffff44050a31"]
        ),
        "kgsl_and_msm_enabled": content["markers"]["kgsl_device_path"] and content["markers"]["msm_kmd"],
        "lrz_and_drirc_markers": (
            content["markers"]["tu_debug_nolrz"]
            and content["markers"]["xmlconfig_drirc_configdir"]
            and content["markers"]["drirc_tu_emulate_alpha_to_coverage"]
            and content["markers"]["drirc_tu_disable_conservative_fdm_binning"]
        ),
        "turnip_icd_json_valid": aux["icd_ok"],
        "drirc_conf_valid": aux["drirc_ok"],
        "zero_assert_fail_imports": isa["assert_fail_imports"] == 0,
        "zero_mesa_disallowed_isa_sve_sme_crypto_rng": isa["mesa_disallowed_isa_count"] == 0,
    }

    all_pass = all(checks.values())
    report = {
        "pass": all_pass,
        "binary": str(so_path),
        "size_bytes": so_path.stat().st_size,
        "sha256": sha256_file(so_path),
        "mesa_version_string": content["mesa_version_string"],
        "elf_header": hdr,
        "soname": dyn["soname"],
        "rpaths": dyn["rpaths"],
        "dt_needed": dyn["needed"],
        "missing_dt_needed": missing_needed,
        "strong_und_count": len(strong_und),
        "missing_strong_und_symbols": missing_strong_und,
        "max_glibc": vers["max_glibc"],
        "max_glibcxx": vers["max_glibcxx"],
        "verneed": vers["verneed"],
        "exported_symbols": exports,
        "leaked_cpp_exports": leaked_cpp_exports,
        "instance_extensions_ok": f"{sum(content['instance_extensions'].values())}/{len(content['instance_extensions'])}",
        "device_extensions_ok": f"{sum(content['device_extensions'].values())}/{len(content['device_extensions'])}",
        "missing_instance_extensions": missing_inst_ext,
        "missing_device_extensions": missing_dev_ext,
        "extra_extensions": content["extra_extensions"],
        "markers": content["markers"],
        "icd": aux["icd"],
        "drirc_options": aux["drirc_options"],
        "isa_audit": isa,
        "checks": checks,
    }

    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== S2 Mesa Turnip Offline Verification ({'PASS' if all_pass else 'FAIL'}) ===")
        print(f"Binary:      {so_path} ({report['size_bytes']:,} bytes, sha256={report['sha256'][:16]}...)")
        print(f"Mesa string: {report['mesa_version_string']}")
        print(f"ELF:         {hdr['Class']} / {hdr['Data']} / {hdr['Type']} / {hdr['Machine']}")
        print(f"SONAME:      {dyn['soname']}   RPATH: {dyn['rpaths']}")
        print(f"Max GLIBC:   {vers['max_glibc']} (limit <= 2.38)")
        print(f"Max GLIBCXX: {vers['max_glibcxx'] or 'none (static libc++, hidden)'} (limit <= 3.4.32)")
        print(f"DT_NEEDED ({len(dyn['needed'])}): {', '.join(dyn['needed'])}")
        print(f"Missing DT_NEEDED vs guest_runtime: {len(missing_needed)} {missing_needed}")
        print(f"Strong UND symbols: {len(strong_und)} total, {len(missing_strong_und)} missing vs guest_runtime")
        print(f"Exports ({len(exports)}): {', '.join(exports)}")
        print(f"Instance exts: {report['instance_extensions_ok']} (missing: {missing_inst_ext})")
        print(f"Device exts:   {report['device_extensions_ok']} (missing: {missing_dev_ext})")
        print(f"Extra exts:    {content['extra_extensions']}")
        print(f"Markers:       {content['markers']}")
        print(f"ISA audit:     .text={isa['text_size_bytes']:,} B, .rodata={isa['rodata_size_bytes']:,} B, __assert_fail={isa['assert_fail_imports']}, LSE={isa['lse_atomics']}, LL/SC={isa['llsc_atomics']}, RCPC={isa['rcpc_insns']}, PLT={isa['plt_calls_total']} (Mesa={isa['plt_calls_mesa']}), mesa_disallowed_isa={isa['mesa_disallowed_isa_count']} (libunwind_stubs={isa['libunwind_dwarf_stub_count']})")
        print("\nChecks:")
        for k, v in checks.items():
            print(f"  [{'PASS' if v else 'FAIL'}] {k}")

    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
