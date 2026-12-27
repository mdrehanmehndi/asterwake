#!/usr/bin/env python3
"""Self-contained Kaggle build script for a clean Adreno 750 Turnip driver.

Base: Mesa da3f9ea9b1 (exact same base commit as hang-free Turnip_Gen8_V41).
Patches (from mamcjr/Swap2-Turnip, EXCLUDING A8xx/hang-suspect 0002, 0004, 0005c):
  - 0001-ir3-spill-sparse-next-use.patch        (peak CS compile RAM 4.24 -> 0.80 GB)
  - 0007-vk-pipeline-cache-borrowed-initial-data.patch (zero-copy pipeline cache load)
  - 0010-occlusion-query-no-wfi-in-pass.patch   (drop per-OQ WFI inside render passes; TU_OQ_PASS_BARRIER=1 to restore)
  - 0012-ir3-spill-slot-reuse.patch             (IR3_SPILL_SLOT_REUSE)
  - 0013-tu-pvtmem-grow-to-size-needed.patch    (TU_PVTMEM_GROW=512)
  - 0014-tu-pvtmem-backed-at-first-bind.patch   (TU_PVTMEM_LAZY=1)
  - 0019-nir-range-phi-search-stops-at-known-ranges.patch (faster nir_opt_uub)
Note: upstream ce116a018e (drop CCU depth invalidation on OQ end) is NOT needed on da3f9ea9b1
because FD_CCU_INVALIDATE_DEPTH is not present in tu_query_pool.cc at da3f9ea9b1.
Plus thermal-gated KGSL_PROP_PWR_CONSTRAINT in tu_knl_kgsl.cc (PWR_MAX only while
AThermal_getThermalHeadroom() < 0.75, release at >= 0.80; TU_PWR_CONSTRAINT=0 disables).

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
    "0010-occlusion-query-no-wfi-in-pass.patch",
    "0012-ir3-spill-slot-reuse.patch",
    "0013-tu-pvtmem-grow-to-size-needed.patch",
    "0014-tu-pvtmem-backed-at-first-bind.patch",
    "0019-nir-range-phi-search-stops-at-known-ranges.patch",
]

PWR_CONSTRAINT_HELPER = r'''
static void
tu_kgsl_update_pwr_constraint(int fd, uint32_t ctx_id, bool is_new)
{
   static int enabled = -1;
   if (enabled < 0) {
      const char *env = os_get_option("TU_PWR_CONSTRAINT");
      enabled = (!env || atoi(env) != 0) ? 1 : 0;
   }
   if (!enabled)
      return;

   typedef void *(*fn_acquire_t)(void);
   typedef float (*fn_headroom_t)(void *, int32_t);
   static int sym_init = 0;
   static void *mgr = NULL;
   static fn_headroom_t get_hr = NULL;
   if (!sym_init) {
      sym_init = 1;
      void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
      if (lib) {
         fn_acquire_t acq = (fn_acquire_t)dlsym(lib, "AThermal_acquireManager");
         get_hr = (fn_headroom_t)dlsym(lib, "AThermal_getThermalHeadroom");
         if (acq && get_hr)
            mgr = acq();
      }
   }

   float hr = (mgr && get_hr) ? get_hr(mgr, 0) : NAN;
   static std::atomic<int> cur_state{-1}; /* -1=unset, 0=none, 1=max */
   int prev = cur_state.load(std::memory_order_relaxed);
   int want = prev;
   if (isnan(hr)) {
      if (is_new)
         want = 1;
      else
         return;
   } else if (hr < 0.75f) {
      want = 1;
   } else if (hr >= 0.80f) {
      want = 0;
   } else if (is_new) {
      want = 0;
   }

   if (!is_new && want == prev)
      return;

   struct kgsl_device_constraint_pwrlevel pwr = {
      .level = KGSL_CONSTRAINT_PWR_MAX,
   };
   struct kgsl_device_constraint constraint = {
      .type = want ? KGSL_CONSTRAINT_PWRLEVEL : KGSL_CONSTRAINT_NONE,
      .context_id = ctx_id,
      .data = want ? &pwr : NULL,
      .size = want ? sizeof(pwr) : 0,
   };
   struct kgsl_device_getproperty prop = {
      .type = KGSL_PROP_PWR_CONSTRAINT,
      .value = &constraint,
      .sizebytes = sizeof(constraint),
   };
   int ret = safe_ioctl(fd, IOCTL_KGSL_SETPROPERTY, &prop);
   if (ret == 0)
      cur_state.store(want, std::memory_order_relaxed);
   if (is_new || want != prev)
      fprintf(stderr, "tu_kgsl: pwr_constraint ctx=%u want=%s hr=%.2f ret=%d errno=%d\n",
              ctx_id, want ? "MAX" : "NONE", isnan(hr) ? -1.0f : hr, ret, ret ? errno : 0);
}
'''


def patch_kgsl_pwr_constraint(mesa_dir: Path) -> None:
    kgsl_cc = mesa_dir / "src/freedreno/vulkan/tu_knl_kgsl.cc"
    src = kgsl_cc.read_text()

    anchor_hdr = '#include "tu_rmv.h"\n'
    if anchor_hdr not in src:
        raise RuntimeError("tu_knl_kgsl.cc header anchor not found")
    src = src.replace(anchor_hdr, '#include <atomic>\n#include <dlfcn.h>\n#include <math.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include "util/os_misc.h"\n' + anchor_hdr, 1)

    anchor_helper = 'static int\nkgsl_submitqueue_new('
    if anchor_helper not in src:
        raise RuntimeError("tu_knl_kgsl.cc kgsl_submitqueue_new signature not found")
    src = src.replace(anchor_helper, PWR_CONSTRAINT_HELPER + '\n' + anchor_helper, 1)

    anchor_new = '   queue->msm_queue_id = req.drawctxt_id;\n\n   return 0;\n}'
    repl_new = (
        '   queue->msm_queue_id = req.drawctxt_id;\n'
        '   tu_kgsl_update_pwr_constraint(dev->physical_device->local_fd, queue->msm_queue_id, true);\n\n'
        '   return 0;\n}'
    )
    if anchor_new not in src:
        raise RuntimeError("tu_knl_kgsl.cc kgsl_submitqueue_new anchor not found")
    src = src.replace(anchor_new, repl_new, 1)

    anchor_sub = '#if HAVE_PERFETTO\n   if (profiling_buffer) {\n      struct tu_perfetto_clocks clocks = { 0 };\n      tu_perfetto_end_submit(queue, queue->device->submit_count,'
    repl_sub = (
        '   {\n'
        '      static std::atomic<uint64_t> pwr_submit_ctr{0};\n'
        '      if ((pwr_submit_ctr.fetch_add(1, std::memory_order_relaxed) + 1) % 1000 == 0)\n'
        '         tu_kgsl_update_pwr_constraint(queue->device->physical_device->local_fd,\n'
        '                                       queue->msm_queue_id, false);\n'
        '   }\n\n' + anchor_sub
    )
    if anchor_sub not in src:
        raise RuntimeError("tu_knl_kgsl.cc kgsl_queue_submit anchor not found")
    src = src.replace(anchor_sub, repl_sub, 1)

    kgsl_cc.write_text(src)
    print("Patched tu_knl_kgsl.cc with thermal-gated KGSL_PROP_PWR_CONSTRAINT", flush=True)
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

    # 4b. Verify ce116a018e not needed on da3f9ea9b1, then add thermal-gated KGSL_PROP_PWR_CONSTRAINT
    qp_src = (mesa_dir / "src/freedreno/vulkan/tu_query_pool.cc").read_text()
    print(f"tu_query_pool.cc has FD_CCU_INVALIDATE_DEPTH: {'FD_CCU_INVALIDATE_DEPTH' in qp_src}", flush=True)
    patch_kgsl_pwr_constraint(mesa_dir)
    applied.append("kgsl-thermal-pwr-constraint")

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
        "description": f"Adreno 750 Turnip v4 (Mesa {MESA_COMMIT} + safe 0001 0007 0010 0012 0013 0014 0019 + thermal-gated KGSL_PROP_PWR_CONSTRAINT; excludes 0002 0004 0005c)",
        "author": "asterwake-a750",
        "packageVersion": "4",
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
