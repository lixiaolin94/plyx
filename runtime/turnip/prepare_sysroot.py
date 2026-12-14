#!/usr/bin/env python3
"""Prepare a self-contained aarch64-linux-gnu sysroot + macOS host tools for Mesa Turnip S2."""

import gzip
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
SYSROOT = ROOT / "third_party" / "sysroot-arm64"
CACHE = SYSROOT / ".download-cache"
UBUNTU_RUNTIME_LIBS = ROOT / "third_party" / "s4-ubuntu-arm64" / "rootfs" / "usr" / "lib" / "aarch64-linux-gnu"

UBUNTU_MIRRORS = [
    "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports",
    "https://mirrors.ustc.edu.cn/ubuntu-ports",
]

# Ubuntu 24.04 (noble) arm64 -dev packages for headers & .pc files ONLY
# (Runtime .so libraries come strictly from Ubuntu 24.04 arm64 guest runtime!)
DEB_PACKAGES_MAIN = [
    "libdrm-dev",
    "libx11-dev",
    "libx11-xcb-dev",
    "libxcb1-dev",
    "libxcb-dri3-dev",
    "libxcb-present-dev",
    "libxcb-xfixes0-dev",
    "libxcb-sync-dev",
    "libxcb-randr0-dev",
    "libxcb-shm0-dev",
    "libxcb-render0-dev",
    "libxcb-shape0-dev",
    "libxshmfence-dev",
    "libwayland-dev",
    "libexpat1-dev",
    "zlib1g-dev",
    "libzstd-dev",
    "x11proto-dev",
    "libxrandr-dev",
    "libxext-dev",
    "libxfixes-dev",
    "libxrender-dev",
    "xtrans-dev",
    "libxau-dev",
    "libxdmcp-dev",
    "libpciaccess-dev",
    "libxcb-keysyms1-dev",
    "libffi-dev",
]
DEB_PACKAGES_UNIVERSE: list[str] = []

# Core glibc/libstdc++/runtime libs that MUST NOT be placed into sysroot -L
# so Zig's built-in aarch64-linux-gnu.2.38 libc/libm/etc. stubs & static libc++ are used cleanly.
EXCLUDE_FROM_LINK_DIR = {
    "ld-linux-aarch64.so.1",
    "libc.so.6",
    "libm.so.6",
    "libdl.so.2",
    "libpthread.so.0",
    "librt.so.1",
    "libstdc++.so.6",
    "libgcc_s.so.1",
    "libvulkan.so.1.3.275",
    "libvulkan_freedreno.so",
    "libpico_platform.so",
    "libopenvr_api.so",
    "libsteam_api.so",
}

GLSLANG_VERSION = "16.7.0"
GLSLANG_URL = f"https://github.com/KhronosGroup/glslang/releases/download/{GLSLANG_VERSION}/glslang-{GLSLANG_VERSION}-macos-universal-release.tar.gz"
WAYLAND_VERSION = "1.22.0"
WAYLAND_URL = f"https://gitlab.freedesktop.org/wayland/wayland/-/releases/{WAYLAND_VERSION}/downloads/wayland-{WAYLAND_VERSION}.tar.xz"
WAYLAND_PROTOCOLS_VERSION = "1.50"
WAYLAND_PROTOCOLS_URL = f"https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/{WAYLAND_PROTOCOLS_VERSION}/downloads/wayland-protocols-{WAYLAND_PROTOCOLS_VERSION}.tar.xz"
BISON_VERSION = "3.8.2"
BISON_URL = f"https://mirrors.tuna.tsinghua.edu.cn/gnu/bison/bison-{BISON_VERSION}.tar.xz"


def download(url: str, dest: Path) -> Path:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists() and dest.stat().st_size > 0:
        return dest
    print(f"[dl] {url}")
    tmp = dest.with_suffix(dest.suffix + ".part")
    subprocess.check_call(
        ["curl", "-fL", "--retry", "3", "--connect-timeout", "15", "-o", str(tmp), url]
    )
    tmp.replace(dest)
    return dest


def extract_runtime_libs() -> None:
    print("[1/5] Copying runtime .so libraries from Ubuntu 24.04 arm64 guest sysroot ...")
    lib_dir = SYSROOT / "usr" / "lib" / "aarch64-linux-gnu"
    lib_dir.mkdir(parents=True, exist_ok=True)
    all_libs = []

    if not UBUNTU_RUNTIME_LIBS.is_dir():
        raise RuntimeError(
            f"Ubuntu runtime libs dir not found: {UBUNTU_RUNTIME_LIBS} "
            "(run python3 android/package_guest_runtime.py first)"
        )
    for src in sorted(UBUNTU_RUNTIME_LIBS.iterdir()):
        if ".so" not in src.name or src.name.endswith((".a", ".o", ".py")):
            continue
        target = src.resolve()
        if not target.is_file():
            continue
        fname = src.name
        all_libs.append(fname)
        if fname in EXCLUDE_FROM_LINK_DIR:
            continue
        out_path = lib_dir / fname
        shutil.copy2(target, out_path)

    # Create unversioned and SONAME symlinks for linking
    # e.g., libX11.so.6.4.0 -> libX11.so.6 & libX11.so; libdrm.so.2 -> libdrm.so
    for f in sorted(lib_dir.iterdir()):
        if not f.is_file() or f.is_symlink():
            continue
        m = re.match(r"^(lib[^.]+\.so)\.(\d+)(?:\..+)?$", f.name)
        if not m:
            continue
        base_so = m.group(1)
        major_so = f"{base_so}.{m.group(2)}"
        if f.name != major_so:
            link_major = lib_dir / major_so
            if link_major.exists() or link_major.is_symlink():
                link_major.unlink()
            link_major.symlink_to(f.name)
        link_base = lib_dir / base_so
        if link_base.exists() or link_base.is_symlink():
            link_base.unlink()
        link_base.symlink_to(major_so if (lib_dir / major_so).exists() else f.name)

    manifest = SYSROOT / "runtime_libs_manifest.json"
    manifest.write_text(json.dumps({"source": str(UBUNTU_RUNTIME_LIBS), "libs": all_libs}, indent=2) + "\n")
    print(f"      Copied {len(all_libs) - len(EXCLUDE_FROM_LINK_DIR & set(all_libs))} linkable libs (manifest: {len(all_libs)} total).")


def parse_packages_index(gz_path: Path) -> dict[str, dict[str, str]]:
    pkgs: dict[str, dict[str, str]] = {}
    with gzip.open(gz_path, "rt", encoding="utf-8", errors="replace") as f:
        cur: dict[str, str] = {}
        for line in f:
            line = line.rstrip("\n")
            if not line:
                if "Package" in cur:
                    pkgs[cur["Package"]] = cur
                cur = {}
            elif ":" in line and not line[0].isspace():
                k, v = line.split(":", 1)
                cur[k.strip()] = v.strip()
        if "Package" in cur:
            pkgs[cur["Package"]] = cur
    return pkgs


def extract_deb_headers_and_pc(deb_path: Path) -> None:
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        subprocess.check_call(["ar", "x", str(deb_path)], cwd=td_path)
        data_tar = None
        for cand in td_path.iterdir():
            if cand.name.startswith("data.tar"):
                data_tar = cand
                break
        if data_tar is None:
            raise RuntimeError(f"No data.tar.* in {deb_path}")

        extract_dir = td_path / "extracted"
        extract_dir.mkdir()
        if data_tar.name.endswith(".zst"):
            p1 = subprocess.Popen(["zstd", "-dc", str(data_tar)], stdout=subprocess.PIPE)
            subprocess.check_call(["tar", "-xf", "-", "-C", str(extract_dir)], stdin=p1.stdout)
            p1.wait()
            if p1.returncode != 0:
                raise RuntimeError(f"zstd failed on {data_tar}")
        elif data_tar.name.endswith(".xz"):
            p1 = subprocess.Popen(["xz", "-dc", str(data_tar)], stdout=subprocess.PIPE)
            subprocess.check_call(["tar", "-xf", "-", "-C", str(extract_dir)], stdin=p1.stdout)
            p1.wait()
            if p1.returncode != 0:
                raise RuntimeError(f"xz failed on {data_tar}")
        else:
            subprocess.check_call(["tar", "-xf", str(data_tar), "-C", str(extract_dir)])

        # Copy ONLY usr/include, pkgconfig, and usr/share/wayland (never .a/.so)
        allowed_roots = [
            "usr/include",
            "usr/lib/aarch64-linux-gnu/pkgconfig",
            "usr/lib/pkgconfig",
            "usr/share/pkgconfig",
            "usr/share/wayland",
        ]
        for rel in allowed_roots:
            src = extract_dir / rel
            if not src.exists():
                continue
            dst = SYSROOT / rel
            for root, dirs, files in os.walk(src):
                rel_sub = Path(root).relative_to(src)
                (dst / rel_sub).mkdir(parents=True, exist_ok=True)
                for fn in files:
                    s = Path(root) / fn
                    d = dst / rel_sub / fn
                    if d.exists() or d.is_symlink():
                        d.unlink()
                    if s.is_symlink():
                        d.symlink_to(os.readlink(s))
                    else:
                        shutil.copy2(s, d)


def fetch_ubuntu_dev_packages() -> None:
    print("[2/5] Downloading Ubuntu 24.04 (noble) arm64 -dev packages for headers & .pc files ...")
    mirror = UBUNTU_MIRRORS[0]
    sections = [
        ("main", DEB_PACKAGES_MAIN),
        ("universe", DEB_PACKAGES_UNIVERSE),
    ]
    for section, pkg_list in sections:
        if not pkg_list:
            continue
        idx_url = f"{mirror}/dists/noble/{section}/binary-arm64/Packages.gz"
        idx_file = download(idx_url, CACHE / f"noble-{section}-arm64-Packages.gz")
        index = parse_packages_index(idx_file)
        for pkg in pkg_list:
            if pkg not in index:
                raise RuntimeError(f"Package {pkg} not found in noble/{section}")
            rel_filename = index[pkg]["Filename"]
            deb_name = Path(rel_filename).name
            deb_path = download(f"{mirror}/{rel_filename}", CACHE / "debs" / deb_name)
            extract_deb_headers_and_pc(deb_path)

    # Rewrite prefix=/usr and hardcoded /usr paths in all .pc files
    pc_dirs = [
        SYSROOT / "usr" / "lib" / "aarch64-linux-gnu" / "pkgconfig",
        SYSROOT / "usr" / "lib" / "pkgconfig",
        SYSROOT / "usr" / "share" / "pkgconfig",
    ]
    sysroot_usr = str(SYSROOT / "usr")
    count = 0
    for pc_dir in pc_dirs:
        if not pc_dir.exists():
            continue
        for pc in sorted(pc_dir.glob("*.pc")):
            txt = pc.read_text(encoding="utf-8")
            txt = re.sub(r"^prefix=/usr\b", f"prefix={sysroot_usr}", txt, flags=re.MULTILINE)
            txt = re.sub(r"^exec_prefix=/usr\b", f"exec_prefix={sysroot_usr}", txt, flags=re.MULTILINE)
            txt = re.sub(r"^libdir=/usr/", f"libdir={sysroot_usr}/", txt, flags=re.MULTILINE)
            txt = re.sub(r"^includedir=/usr/", f"includedir={sysroot_usr}/", txt, flags=re.MULTILINE)
            txt = re.sub(r"^datarootdir=/usr/", f"datarootdir={sysroot_usr}/", txt, flags=re.MULTILINE)
            txt = re.sub(r"^datadir=/usr/", f"datadir={sysroot_usr}/", txt, flags=re.MULTILINE)
            # wayland-server is checked by meson when platforms includes wayland,
            # but Vulkan WSI does not link libwayland-server. Keep Libs clean if absent.
            if pc.name == "wayland-server.pc":
                txt = re.sub(r"^Libs:.*$", "Libs:", txt, flags=re.MULTILINE)
            pc.write_text(txt, encoding="utf-8")
            count += 1
    print(f"      Extracted {len(DEB_PACKAGES_MAIN) + len(DEB_PACKAGES_UNIVERSE)} .deb packages and patched {count} .pc files.")


def install_wayland_protocols() -> None:
    print(f"[3/5] Installing wayland-protocols {WAYLAND_PROTOCOLS_VERSION} into sysroot ...")
    tar_path = download(WAYLAND_PROTOCOLS_URL, CACHE / f"wayland-protocols-{WAYLAND_PROTOCOLS_VERSION}.tar.xz")
    dest_root = SYSROOT / "usr" / "share" / "wayland-protocols"
    if dest_root.exists():
        shutil.rmtree(dest_root)
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        p1 = subprocess.Popen(["xz", "-dc", str(tar_path)], stdout=subprocess.PIPE)
        subprocess.check_call(["tar", "-xf", "-", "-C", str(td_path)], stdin=p1.stdout)
        p1.wait()
        src = td_path / f"wayland-protocols-{WAYLAND_PROTOCOLS_VERSION}"
        dest_root.mkdir(parents=True, exist_ok=True)
        for sub in ("stable", "staging", "unstable", "experimental"):
            if (src / sub).exists():
                shutil.copytree(src / sub, dest_root / sub)

    pc_dir = SYSROOT / "usr" / "share" / "pkgconfig"
    pc_dir.mkdir(parents=True, exist_ok=True)
    (pc_dir / "wayland-protocols.pc").write_text(
        f"prefix={SYSROOT / 'usr'}\n"
        f"datarootdir=${{prefix}}/share\n"
        f"pkgdatadir=${{datarootdir}}/wayland-protocols\n"
        f"\n"
        f"Name: Wayland Protocols\n"
        f"Description: Wayland protocol files\n"
        f"Version: {WAYLAND_PROTOCOLS_VERSION}\n",
        encoding="utf-8",
    )


def build_host_wayland_scanner() -> None:
    print(f"[4/5] Building native macOS wayland-scanner {WAYLAND_VERSION} ...")
    host_bin = SYSROOT / "host-bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    scanner_bin = host_bin / "wayland-scanner"
    if not scanner_bin.exists():
        tar_path = download(WAYLAND_URL, CACHE / f"wayland-{WAYLAND_VERSION}.tar.xz")
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            p1 = subprocess.Popen(["xz", "-dc", str(tar_path)], stdout=subprocess.PIPE)
            subprocess.check_call(["tar", "-xf", "-", "-C", str(td_path)], stdin=p1.stdout)
            p1.wait()
            src = td_path / f"wayland-{WAYLAND_VERSION}"
            # Generate minimal wayland-version.h
            major, minor, micro = WAYLAND_VERSION.split(".")
            ver_h = (src / "src" / "wayland-version.h.in").read_text(encoding="utf-8")
            ver_h = (
                ver_h.replace("@WAYLAND_VERSION_MAJOR@", major)
                .replace("@WAYLAND_VERSION_MINOR@", minor)
                .replace("@WAYLAND_VERSION_MICRO@", micro)
                .replace("@WAYLAND_VERSION@", WAYLAND_VERSION)
            )
            (src / "src" / "wayland-version.h").write_text(ver_h, encoding="utf-8")
            # Build wayland-scanner natively on macOS using host clang + SDK expat
            subprocess.check_call(
                [
                    "clang",
                    "-O2",
                    f"-I{src / 'src'}",
                    f"-I{src}",
                    "-DPACKAGE=\"wayland\"",
                    f"-DPACKAGE_VERSION=\"{WAYLAND_VERSION}\"",
                    "-DHAVE_STRNDUP=1",
                    str(src / "src" / "scanner.c"),
                    str(src / "src" / "wayland-util.c"),
                    "-lexpat",
                    "-o",
                    str(scanner_bin),
                ]
            )
    # Verify it runs
    out = subprocess.check_output([str(scanner_bin), "--version"], stderr=subprocess.STDOUT, text=True).strip()
    print(f"      Built native {out}")

    # Also write host-pkgconfig/wayland-scanner.pc so meson native pkg-config finds it
    host_pc = SYSROOT / "host-pkgconfig"
    host_pc.mkdir(parents=True, exist_ok=True)
    (host_pc / "wayland-scanner.pc").write_text(
        f"prefix={SYSROOT}\n"
        f"exec_prefix=${{prefix}}\n"
        f"datarootdir=${{prefix}}/usr/share\n"
        f"pkgdatadir=${{datarootdir}}/wayland\n"
        f"wayland_scanner={scanner_bin}\n"
        f"\n"
        f"Name: Wayland Scanner\n"
        f"Description: Wayland scanner\n"
        f"Version: {WAYLAND_VERSION}\n",
        encoding="utf-8",
    )


def install_host_glslang() -> None:
    print(f"[5/5] Installing native macOS glslangValidator {GLSLANG_VERSION} ...")
    host_bin = SYSROOT / "host-bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    glslang_bin = host_bin / "glslangValidator"
    if not glslang_bin.exists():
        tar_path = download(GLSLANG_URL, CACHE / f"glslang-{GLSLANG_VERSION}-macos-universal-release.tar.gz")
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            subprocess.check_call(["tar", "-xzf", str(tar_path), "-C", str(td_path)])
            found = None
            for cand in td_path.rglob("glslangValidator"):
                if cand.is_file() or cand.is_symlink():
                    found = cand.resolve()
                    break
            if found is None:
                for cand in td_path.rglob("glslang"):
                    if cand.is_file() and cand.parent.name == "bin":
                        found = cand.resolve()
                        break
            if found is None:
                raise RuntimeError("Could not find glslangValidator in archive")
            shutil.copy2(found, glslang_bin)
            glslang_bin.chmod(0o755)
    out = subprocess.check_output([str(glslang_bin), "--version"], text=True).splitlines()[0]
    print(f"      Installed native {out}")


def build_host_bison() -> None:
    print(f"[6/6] Building native macOS GNU bison {BISON_VERSION} ...")
    host_bin = SYSROOT / "host-bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    host_tools = SYSROOT / "host-tools"
    bison_bin = host_bin / "bison"
    if not bison_bin.exists():
        tar_path = download(BISON_URL, CACHE / f"bison-{BISON_VERSION}.tar.xz")
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            p1 = subprocess.Popen(["xz", "-dc", str(tar_path)], stdout=subprocess.PIPE)
            subprocess.check_call(["tar", "-xf", "-", "-C", str(td_path)], stdin=p1.stdout)
            p1.wait()
            src = td_path / f"bison-{BISON_VERSION}"
            ncpu = str(os.cpu_count() or 8)
            subprocess.check_call(
                ["./configure", f"--prefix={host_tools}", "--disable-nls", "--disable-dependency-tracking"],
                cwd=src,
                stdout=subprocess.DEVNULL,
            )
            subprocess.check_call(["make", f"-j{ncpu}"], cwd=src, stdout=subprocess.DEVNULL)
            subprocess.check_call(["make", "install"], cwd=src, stdout=subprocess.DEVNULL)
        installed_bison = host_tools / "bin" / "bison"
        if bison_bin.exists() or bison_bin.is_symlink():
            bison_bin.unlink()
        bison_bin.symlink_to(installed_bison)
    out = subprocess.check_output([str(bison_bin), "--version"], text=True).splitlines()[0]
    print(f"      Built native {out}")


def main() -> None:
    SYSROOT.mkdir(parents=True, exist_ok=True)
    extract_runtime_libs()
    fetch_ubuntu_dev_packages()
    install_wayland_protocols()
    build_host_wayland_scanner()
    install_host_glslang()
    build_host_bison()
    print(f"\n[OK] Sysroot ready at: {SYSROOT}")


if __name__ == "__main__":
    main()
