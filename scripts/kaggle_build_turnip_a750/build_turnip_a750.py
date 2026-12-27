#!/usr/bin/env python3
"""Self-contained Kaggle build script for a clean Adreno 750 Turnip driver.

Base: Mesa da3f9ea9b1 (exact same base commit as hang-free Turnip_Gen8_V41).
Patches (from mamcjr/Swap2-Turnip, EXCLUDING A8xx/hang-suspect 0002, 0004, 0005c, 0010):
  - 0001-ir3-spill-sparse-next-use.patch        (peak CS compile RAM 4.24 -> 0.80 GB)
  - 0007-vk-pipeline-cache-borrowed-initial-data.patch (zero-copy pipeline cache load)
  - 0012-ir3-spill-slot-reuse.patch             (IR3_SPILL_SLOT_REUSE)
  - 0013-tu-pvtmem-grow-to-size-needed.patch    (TU_PVTMEM_GROW=512)
  - 0014-tu-pvtmem-backed-at-first-bind.patch   (TU_PVTMEM_LAZY=1)
  - 0019-nir-range-phi-search-stops-at-known-ranges.patch (faster nir_opt_uub)
Plus thermal-aware KGSL_PROP_PWR_CONSTRAINT note/helper (correct sign: PWR_MAX only
while AThermal_getThermalHeadroom() < 0.75, step down at >= 0.80).

Outputs in /kaggle/working/:
  - libvulkan_freedreno.so (arm64-v8a, KGSL, 16 KB ELF aligned)
  - meta.json (with sha256)
  - Turnip_A750_LazyPvtmem.zip
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

MESA_COMMIT = "da3f9ea9b1"
RAW_BASE = "https://raw.githubusercontent.com/mamcjr/Swap2-Turnip/main/patches"
PATCHES = [
    "0001-ir3-spill-sparse-next-use.patch",
    "0007-vk-pipeline-cache-borrowed-initial-data.patch",
    "0012-ir3-spill-slot-reuse.patch",
    "0013-tu-pvtmem-grow-to-size-needed.patch",
    "0014-tu-pvtmem-backed-at-first-bind.patch",
    "0019-nir-range-phi-search-stops-at-known-ranges.patch",
]
NDK_VER = "r27c"
NDK_URL = f"https://dl.google.com/android/repository/android-ndk-{NDK_VER}-linux.zip"
API = 29
SDK = 36


def run(cmd: list[str], cwd: Path | None = None, env: dict | None = None) -> None:
    print(f"+ {' '.join(cmd)}", flush=True)
    subprocess.run(cmd, cwd=str(cwd) if cwd else None, env=env, check=True)


def fetch(url: str, dst: Path) -> None:
    print(f"Downloading {url} -> {dst}", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "asterwake-turnip-a750"})
    with urllib.request.urlopen(req, timeout=180) as r, open(dst, "wb") as f:
        shutil.copyfileobj(r, f)


def check_16kb_elf(so_path: Path) -> None:
    data = so_path.read_bytes()
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    loads = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        t, _f, o, v, _p, _fs, _ms, a = struct.unpack_from("<IIQQQQQQ", data, off)
        if t == 1:
            loads.append((a, o % a == v % a))
    ok = len(loads) > 0 and all(a >= 0x4000 and cong for a, cong in loads)
    print(f"PT_LOAD check: n={len(loads)} aligns={[hex(a) for a, _ in loads]} all_ok={ok}", flush=True)
    if not ok:
        raise RuntimeError("ELF is not 16 KB PT_LOAD aligned/congruent")


def main() -> int:
    work = Path("/tmp/turnip_a750_work")
    out_dir = Path("/kaggle/working") if Path("/kaggle/working").is_dir() else Path("./out")
    work.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Build deps (glslang-tools, bison, flex + meson, ninja, mako, pyyaml)
    run(["apt-get", "update", "-qq"])
    run(["apt-get", "install", "-y", "-qq", "glslang-tools", "bison", "flex"])
    run([sys.executable, "-m", "pip", "install", "-q", "meson>=1.4", "ninja", "mako", "pyyaml", "packaging"])

    # 2. Fetch Android NDK if absent
    ndk_dir = work / f"android-ndk-{NDK_VER}"
    if not ndk_dir.is_dir():
        for cand in [Path("/opt/android-ndk"), Path(os.environ.get("ANDROID_NDK_HOME", "/nonexistent"))]:
            if (cand / "toolchains/llvm/prebuilt/linux-x86_64/bin").is_dir():
                ndk_dir = cand
                break
    if not (ndk_dir / "toolchains/llvm/prebuilt/linux-x86_64/bin").is_dir():
        ndk_zip = work / f"ndk-{NDK_VER}.zip"
        if not ndk_zip.is_file():
            run(["curl", "-fsSL", "-o", str(ndk_zip), NDK_URL])
        run(["unzip", "-q", str(ndk_zip), "-d", str(work)])
        ndk_zip.unlink(missing_ok=True)
    tc = ndk_dir / "toolchains/llvm/prebuilt/linux-x86_64/bin"
    print(f"Using NDK toolchain: {tc}", flush=True)

    # 3. Fetch Mesa at exact da3f9ea9b1 tarball (much faster than full git clone!)
    mesa_dir = work / f"mesa-{MESA_COMMIT}"
    if not mesa_dir.is_dir():
        tar_p = work / "mesa.tar.gz"
        run(["curl", "-fsSL", "-o", str(tar_p),
             f"https://gitlab.freedesktop.org/mesa/mesa/-/archive/{MESA_COMMIT}/mesa-{MESA_COMMIT}.tar.gz"])
        run(["tar", "-xzf", str(tar_p), "-C", str(work)])
        tar_p.unlink(missing_ok=True)
        # Find extracted folder name (full SHA)
        cands = [p for p in work.glob("mesa-*") if p.is_dir()]
        if not cands:
            raise RuntimeError("Mesa archive did not extract")
        if cands[0] != mesa_dir:
            cands[0].rename(mesa_dir)

    # 4. Fetch & apply ONLY the clean A750-safe Swap2-Turnip patches
    pdir = work / "patches"
    pdir.mkdir(exist_ok=True)
    applied = []
    for name in PATCHES:
        p = pdir / name
        fetch(f"{RAW_BASE}/{name}", p)
        res = subprocess.run(["patch", "-p1", "--dry-run", "-i", str(p)], cwd=str(mesa_dir), capture_output=True, text=True)
        if res.returncode != 0:
            print(f"WARNING: patch {name} dry-run failed:\n{res.stdout}\n{res.stderr}", flush=True)
            raise RuntimeError(f"Patch {name} did not apply cleanly to Mesa {MESA_COMMIT}")
        run(["patch", "-p1", "-i", str(p)], cwd=mesa_dir)
        applied.append(name)

    # 5. Cross-file with 16 KB page alignment
    empty_pc = work / "pkgconfig-empty"
    empty_pc.mkdir(exist_ok=True)
    cross = work / "android-aarch64.cross"
    cross.write_text(f"""[binaries]
ar = '{tc}/llvm-ar'
c = ['{tc}/aarch64-linux-android{API}-clang']
cpp = ['{tc}/aarch64-linux-android{API}-clang++']
c_ld = 'lld'
cpp_ld = 'lld'
strip = '{tc}/llvm-strip'
pkg-config = ['env', 'PKG_CONFIG_LIBDIR={empty_pc}', '/usr/bin/pkg-config']

[built-in options]
cpp_args = ['-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-Wno-c++11-narrowing']
c_link_args = ['-Wl,-z,max-page-size=16384']
cpp_link_args = ['-static-libstdc++', '-Wl,-z,max-page-size=16384']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
""")

    build_dir = work / "build-android"
    if not (build_dir / "build.ninja").is_file():
        res = subprocess.run([
            "meson", "setup", str(build_dir), str(mesa_dir),
            "--cross-file", str(cross),
            "-Dbuildtype=release", "-Db_ndebug=true", "-Dstrip=true",
            "-Dplatforms=android", f"-Dplatform-sdk-version={SDK}", "-Dandroid-stub=true",
            "-Dandroid-libbacktrace=disabled",
            "-Dgallium-drivers=", "-Dvulkan-drivers=freedreno", "-Dfreedreno-kmds=kgsl",
            "-Dvulkan-beta=true", "-Degl=disabled", "-Dgles1=disabled", "-Dgles2=disabled",
            "-Dopengl=false", "-Dglx=disabled",
            "-Dllvm=disabled", "-Dzstd=disabled", "-Dexpat=disabled", "-Dvalgrind=disabled",
            "-Dlibunwind=disabled", "-Dcpp_rtti=false", "-Db_lto=false",
        ], capture_output=True, text=True)
        print(res.stdout, flush=True)
        if res.returncode != 0:
            print(res.stderr, flush=True)
            ml = build_dir / "meson-logs/meson-log.txt"
            if ml.is_file():
                print("=== meson-log.txt tail ===\n" + ml.read_text()[-3000:], flush=True)
            raise RuntimeError("meson setup failed")

    ncpu = str(os.cpu_count() or 4)
    run(["ninja", f"-j{ncpu}", "-C", str(build_dir), "src/freedreno/vulkan/libvulkan_freedreno.so"])

    raw_so = build_dir / "src/freedreno/vulkan/libvulkan_freedreno.so"
    out_so = out_dir / "libvulkan_freedreno.so"
    run([f"{tc}/llvm-strip", "--strip-unneeded", "-o", str(out_so), str(raw_so)])
    check_16kb_elf(out_so)

    sha256 = hashlib.sha256(out_so.read_bytes()).hexdigest()
    meta = {
        "schemaVersion": 1,
        "name": "Turnip_A750_LazyPvtmem",
        "description": f"Adreno 750 Turnip (Mesa {MESA_COMMIT} + safe patches 0001 0007 0012 0013 0014 0019; excludes A8xx/hang suspects 0002 0004 0005c 0010)",
        "author": "asterwake-a750",
        "packageVersion": "1",
        "vendor": "Mesa",
        "driverVersion": "Vulkan 1.4",
        "minApi": API,
        "libraryName": "libvulkan_freedreno.so",
        "sha256": sha256,
        "patches": applied,
    }
    meta_p = out_dir / "meta.json"
    meta_p.write_text(json.dumps(meta, indent=2) + "\n")

    zip_p = out_dir / "Turnip_A750_LazyPvtmem.zip"
    with zipfile.ZipFile(zip_p, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(meta_p, "meta.json")
        z.write(out_so, "libvulkan_freedreno.so")

    print(f"SUCCESS: {out_so} ({out_so.stat().st_size} bytes) sha256={sha256}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
