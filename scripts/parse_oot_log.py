#!/usr/bin/env python3
"""Summarize one or more Asterwake OoT Android logs (table or markdown row)."""
from __future__ import annotations

import argparse
import re
import statistics
import sys
from pathlib import Path


def parse_log(path: Path) -> dict:
    text = path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    d: dict = {
        "path": str(path),
        "lines": len(lines),
        "build_commit": None,
        "hotfix_loaded": None,
        "hotfix_sha": None,
        "rollback": None,
        "caps": None,
        "gmem_hits": 0,
        "gmem_errs": 0,
        "rawload": [],
        "pace_3d": [],
        "timing_3d": [],
        "major_faults": [],
        "ndsr_mode": None,
        "rc_3d": [],
        "mesh_3d": [],
        "ram_samples": [],
        "swap_clamped": None,
        "adpf_sessions": [],
        "adpf_ebusy": 0,
        "adpf_mode": None,
        "probe_last": None,
        "crash": None,
        "hang": None,
        "stopped": None,
    }

    re_commit = re.compile(r"\[dm\] build: commit ([0-9a-f]+)")
    re_hf_load = re.compile(r"\[hotfix\] Tier 3 loaded hotfix \S+ sha256=([0-9a-f]{64})")
    re_hf_rb = re.compile(r"\[hotfix\] (auto-rollback|Tier 3 skipped|blocklisted).*")
    re_caps = re.compile(r"\[probe0\] caps: (.+)")
    re_gmem_hit = re.compile(r"raw global memory replay: vertex shader .* \((\d+) site")
    re_gmem_err = re.compile(r"raw global memory replay failed")
    re_rawload = re.compile(r"raw loads: (\d+) modules' wide helper calls \((\d+) calls\) (.+?) \(DM_VK_RAWLOAD=(\d+)\)")
    re_pace = re.compile(
        r"pace up to frame (\d+) \(([0-9.]+) s\): .*?; ([0-9.]+) fps; "
        r"GPU busy p50/p90 ([0-9.]+)/([0-9.]+) ms, "
        r"recording start to GPU end p50/p90 ([0-9.]+)/([0-9.]+) ms; "
        r"replay recording ([0-9.]+) ms a frame \(its CPU ([0-9.]+)\), ([0-9.]+) draws; "
        r"GPU clock floor ([^;]+); ADPF ([^;]+); window (\d+) fps, panel ([0-9.]+) Hz; "
        r"thermal (-?\d+), headroom ([0-9.nan]+); CPU MHz ([^;]+); GPU MHz ([^;]+)"
    )
    re_rc = re.compile(
        r"render conditions: per frame ([0-9.]+) decided by the CPU .*?, "
        r"([0-9.]+) unknown and drawn .*?, ([0-9.]+) on the GPU .*?; "
        r"unknown by reason: switch off ([0-9.]+),.*?GPU results read ([0-9.]+) blocks "
        r"\(([0-9.]+) not read\): ([0-9.]+) skipped on the GPU"
    )
    re_mesh = re.compile(
        r"mesh draws through compute: (\d+) draws in (\d+) batches .*?, (\d+) render passes split"
    )
    re_ram = re.compile(
        r"RAM saver: budget ([0-9.]+) MiB, total ([0-9.]+) MiB "
        r"\(anon ([0-9.]+), swap ([0-9.]+), GPU ([0-9.]+) MiB.*?\), "
        r"allocated cache ([0-9.]+) MiB, cap ([0-9.]+) MiB, .*?"
        r"saver evicted (\d+) images \(([0-9.]+) MiB\)"
    )
    re_probe = re.compile(
        r"\[probe0\] frame=(\d+) mesh_draws=(\d+) mesh_batches=(\d+) "
        r"render_pass_splits=(\d+) arena_bytes_peak=(\d+) occl_queries=(\d+) ndsr_intercept_hits=(\d+)"
        r"(?: gmem_vs=(\d+) gmem_sites=(\d+) sgsr2_evals=(\d+) sgsr2_depth=(\d+) sgsr2_resets=(\d+))?"
    )
    re_timing = re.compile(
        r"\[nvn\] timing up to frame (\d+): frame time p50 ([0-9.]+) / p95 ([0-9.]+) / max ([0-9.]+) ms"
    )
    re_lf = re.compile(
        r"\[longframe\] frame (\d+) .*?page faults (\d+) major / (\d+) minor"
    )
    re_ndsr = re.compile(
        r"NDSR upscaler(?: replaced by)? (?:DM_VK_NDSR=\d+ \([^)]+\)|[^:]+: \d+x\d+ -> \d+x\d+)"
    )

    for ln in lines:
        if (m := re_commit.search(ln)) and not d["build_commit"]:
            d["build_commit"] = m.group(1)
        if m := re_hf_load.search(ln):
            d["hotfix_loaded"] = True
            d["hotfix_sha"] = m.group(1)
        if m := re_hf_rb.search(ln):
            d["rollback"] = m.group(0)
        if m := re_caps.search(ln):
            d["caps"] = m.group(1)
        if re_gmem_hit.search(ln):
            d["gmem_hits"] += 1
        if re_gmem_err.search(ln):
            d["gmem_errs"] += 1
        if m := re_rawload.search(ln):
            d["rawload"].append(f"{m.group(1)}m/{m.group(2)}c {m.group(3)}")
        if "ADPF graphics pipeline session" in ln and "EBUSY" in ln:
            d["adpf_ebusy"] += 1
        if "ADPF session" in ln:
            d["adpf_sessions"].append(ln.split("ADPF session", 1)[1].lstrip(": ").strip())
        if "RAM saver swap-pressure:" in ln:
            d["swap_clamped"] = ln.split("RAM saver swap-pressure:", 1)[1].strip()
        if m := re_pace.search(ln):
            rec = {
                "frame": int(m.group(1)),
                "fps": float(m.group(3)),
                "gpu_p50": float(m.group(4)),
                "gpu_p90": float(m.group(5)),
                "span_p50": float(m.group(6)),
                "span_p90": float(m.group(7)),
                "rec_ms": float(m.group(8)),
                "rec_cpu": float(m.group(9)),
                "draws": float(m.group(10)),
                "floor": m.group(11).strip(),
                "adpf": m.group(12).strip(),
                "thermal": int(m.group(15)),
                "headroom": m.group(16),
                "cpu_mhz": m.group(17).strip(),
            }
            d["adpf_mode"] = rec["adpf"]
            if rec["draws"] >= 500:
                d["pace_3d"].append(rec)
        if m := re_rc.search(ln):
            rec = {
                "cpu": float(m.group(1)),
                "unknown": float(m.group(2)),
                "on_gpu": float(m.group(3)),
                "switch_off": float(m.group(4)),
                "blocks_read": float(m.group(5)),
                "blocks_unread": float(m.group(6)),
                "skipped_gpu": float(m.group(7)),
            }
            if rec["unknown"] + rec["on_gpu"] >= 50:
                d["rc_3d"].append(rec)
        if m := re_mesh.search(ln):
            draws_n = int(m.group(1))
            if draws_n >= 1000:
                d["mesh_3d"].append({
                    "draws": draws_n,
                    "batches": int(m.group(2)),
                    "splits": int(m.group(3)),
                })
        if m := re_ram.search(ln):
            d["ram_samples"].append({
                "budget": float(m.group(1)),
                "total": float(m.group(2)),
                "anon": float(m.group(3)),
                "swap": float(m.group(4)),
                "gpu": float(m.group(5)),
                "cache": float(m.group(6)),
                "cap": float(m.group(7)),
                "evict_n": int(m.group(8)),
                "evict_mb": float(m.group(9)),
            })
        if m := re_probe.search(ln):
            d["probe_last"] = {
                "frame": int(m.group(1)),
                "mesh_draws": int(m.group(2)),
                "mesh_batches": int(m.group(3)),
                "splits": int(m.group(4)),
                "arena_peak": int(m.group(5)),
                "occl_queries": int(m.group(6)),
                "ndsr_hits": int(m.group(7)),
                "gmem_vs": int(m.group(8)) if m.group(8) is not None else None,
                "gmem_sites": int(m.group(9)) if m.group(9) is not None else None,
                "sgsr2_evals": int(m.group(10)) if m.group(10) is not None else None,
                "sgsr2_depth": int(m.group(11)) if m.group(11) is not None else None,
                "sgsr2_resets": int(m.group(12)) if m.group(12) is not None else None,
            }
        if m := re_timing.search(ln):
            d["timing_3d"].append({
                "frame": int(m.group(1)),
                "p50": float(m.group(2)),
                "p95": float(m.group(3)),
                "max": float(m.group(4)),
            })
        if m := re_lf.search(ln):
            d["major_faults"].append(int(m.group(2)))
        if re_ndsr.search(ln):
            if "NDSR upscaler replaced by" in ln:
                d["ndsr_mode"] = ln.split("NDSR upscaler replaced by ", 1)[1].split(" (DM_VK_NDSR", 1)[0].strip()
            elif d["ndsr_mode"] is None and "NDSR upscaler:" in ln:
                d["ndsr_mode"] = ln.split("NDSR upscaler: ", 1)[1].split(" from network", 1)[0].strip()
        if "NDSR SGSR 2 (" in ln:
            d["ndsr_mode"] = ln.split("NDSR ", 1)[1].strip()
        if "GPU hang: a command buffer slot wait returned -4" in ln or "received GPU hang: graceful exit" in ln:
            d["hang"] = ln
        if "SIGSEGV" in ln or "SIGABRT" in ln or "Fatal signal" in ln:
            d["crash"] = ln
        if "[nxlaunch] stopped" in ln:
            d["stopped"] = ln

    return d


def avg(xs: list[float]) -> float | None:
    return sum(xs) / len(xs) if xs else None


def fmt_summary(d: dict) -> dict[str, str]:
    pace = d["pace_3d"]
    # Drop loading window if >= 3 windows exist.
    steady = pace[1:] if len(pace) >= 3 else pace
    rc = d["rc_3d"]
    rc_last = rc[-1] if rc else None
    mesh = d["mesh_3d"]
    mesh_last = mesh[-1] if mesh else None
    ram = d["ram_samples"]

    hf = "unknown"
    if d["hotfix_loaded"]:
        hf = f"YES ({d['hotfix_sha'][:12]}...)"
    elif d["rollback"]:
        hf = f"ROLLED BACK ({d['rollback'][:48]})"
    elif d["build_commit"]:
        hf = f"bundled ({d['build_commit']})"

    if steady:
        fps_vals = [x["fps"] for x in steady]
        fps_s = f"{avg(fps_vals):.1f} / {statistics.median(fps_vals):.1f} / {min(fps_vals):.1f} fps (avg/p50/min, n={len(fps_vals)})"
        gpu_s = f"{avg([x['gpu_p50'] for x in steady]):.1f} / {avg([x['gpu_p90'] for x in steady]):.1f} ms"
        draws_s = f"{avg([x['draws'] for x in steady]):.0f}"
        rec_s = f"{avg([x['rec_ms'] for x in steady]):.1f} ms (CPU {avg([x['rec_cpu'] for x in steady]):.1f})"
        last_p = steady[-1]
        therm_s = f"thermal={last_p['thermal']}, headroom={last_p['headroom']}, CPU={last_p['cpu_mhz']}"
    else:
        gpu_s = fps_s = draws_s = rec_s = therm_s = "n/a (no 3D pace)"

    splits_s = f"{mesh_last['splits']} (in {mesh_last['batches']} batches / {mesh_last['draws']} draws)" if mesh_last else "n/a"

    if rc_last:
        rc_s = (
            f"on_gpu={rc_last['on_gpu']:.1f}/f, skipped_gpu={rc_last['skipped_gpu']:.1f}/f, "
            f"switch_off={rc_last['switch_off']:.1f}/f"
        )
    else:
        rc_s = "n/a"

    if ram:
        pk_gpu = max(x["gpu"] for x in ram)
        pk_swap = max(x["swap"] for x in ram)
        ev_n = max(x["evict_n"] for x in ram)
        ev_mb = max(x["evict_mb"] for x in ram)
        last_cap = ram[-1]["cap"]
        ram_s = f"peak GPU={pk_gpu:.0f} MiB, peak swap={pk_swap:.0f} MiB, evicted={ev_n} ({ev_mb:.1f} MiB), cap={last_cap:.0f} MiB"
    else:
        ram_s = "n/a"

    adpf_last = d["adpf_sessions"][-1] if d["adpf_sessions"] else "n/a"
    adpf_s = f"{adpf_last} | EBUSY={d['adpf_ebusy']}"

    caps_s = d["caps"] if d["caps"] else "MISSING"
    pl = d["probe_last"]
    if pl and pl.get("gmem_vs") is not None:
        gmem_s = f"vs={pl['gmem_vs']} sites={pl['gmem_sites']} (log={d['gmem_hits']}, errs={d['gmem_errs']})"
    else:
        gmem_s = f"hits={d['gmem_hits']}, errs={d['gmem_errs']}"
    rawload_s = d["rawload"][-1] if d["rawload"] else "0/off"
    if d["timing_3d"]:
        tlast = d["timing_3d"][-1]
        frame_s = f"{tlast['p50']:.1f} / {tlast['p95']:.1f} / {tlast['max']:.0f} ms (f={tlast['frame']})"
    else:
        frame_s = "n/a"
    if d["major_faults"]:
        mf = d["major_faults"]
        mf_s = f"n={len(mf)} mean={avg([float(x) for x in mf]):.0f} max={max(mf)}"
    else:
        mf_s = "0"
    if d["hang"]:
        status_s = "GPU HANG"
    elif d["crash"]:
        status_s = f"CRASH: {d['crash'][:60]}"
    else:
        status_s = "OK"

    return {
        "File": Path(d["path"]).name,
        "Commit / Hotfix": hf,
        "Build Commit": d["build_commit"] or "n/a",
        "[probe0] caps": caps_s,
        "NDSR mode": d["ndsr_mode"] or "n/a",
        "FPS avg/p50/min": fps_s,
        "GPU busy p50/p90": gpu_s,
        "Whole frame p50/p95/max": frame_s,
        "Replay rec / CPU": rec_s,
        "Draws / frame": draws_s,
        "render_pass_splits (300f)": splits_s,
        "render conditions": rc_s,
        "RAWLOAD": rawload_s,
        "GMEM replay VS": gmem_s,
        "RAM saver": ram_s,
        "Major faults (longframe)": mf_s,
        "ADPF": adpf_s,
        "Thermal / CPU MHz": therm_s,
        "Hang / Crash": status_s,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("logs", nargs="+", type=Path, help="One or more OoT log files")
    ap.add_argument("--boot-log", type=Path, default=None, help="Optional hotfix_boot.log for Tier 3 status")
    args = ap.parse_args()

    boot_info = None
    if args.boot_log and args.boot_log.is_file():
        bt = args.boot_log.read_text(encoding="utf-8", errors="replace").splitlines()
        relevant = [l for l in bt if "[hotfix]" in l][-4:]
        boot_info = relevant

    rows = [fmt_summary(parse_log(p)) for p in args.logs]
    keys = list(rows[0].keys())
    if len(rows) == 1:
        for k in keys:
            print(f"{k:26s}: {rows[0][k]}")
    else:
        col_w = 26
        val_w = max(28, min(58, max(len(r[k]) for r in rows for k in keys)))
        header = f"{'Metric':<{col_w}}" + "".join(f" | {r['File']:<{val_w}}" for r in rows)
        print(header)
        print("-" * len(header))
        for k in keys[1:]:
            print(f"{k:<{col_w}}" + "".join(f" | {r[k]:<{val_w}}" for r in rows))

    if boot_info:
        print("\nRecent hotfix_boot.log lines:")
        for l in boot_info:
            print("  " + l)
    return 0


if __name__ == "__main__":
    sys.exit(main())
