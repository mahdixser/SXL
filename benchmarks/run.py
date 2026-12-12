#!/usr/bin/env python3
"""PHASE 0 benchmark harness for SX Lang.

Runs the 5 core workloads (fib, loop_sum, matmul, tokenize, bintree) across
every available implementation (SXL interpreter, SXL native build, C, Python,
Rust when a toolchain is present), N times each, and reports:

  - wall-clock seconds (mean of N runs)
  - peak RSS (KB, max of N runs, measured per-child)
  - binary size (bytes) for compiled forms

Outputs: benchmarks/results.csv and a markdown table on stdout.

Usage:
  python3 benchmarks/run.py [--runs N] [--langs sxl,c,python,rust] [--benchs ...]

Every later phase re-runs this suite and records the delta. No performance
claim is accepted without a row in results.csv.
"""
import argparse, csv, json, os, shutil, subprocess, sys, statistics

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "src")
SXL = os.path.join(os.path.dirname(HERE), "sxl")
MEASURE = os.path.join(HERE, "_measure.py")

BENCHES = ["fib", "loop_sum", "matmul", "tokenize", "bintree"]

def build_c(bench):
    out = os.path.join(HERE, "bin", bench)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    r = subprocess.run(["gcc", "-O2", "-o", out, os.path.join(SRC, bench + ".c")],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(f"[skip] C {bench}: gcc failed: {r.stderr[:200]}", file=sys.stderr)
        return None
    return out

def build_rust(bench):
    if not shutil.which("rustc"):
        return None
    out = os.path.join(HERE, "bin", bench + "_rs")
    r = subprocess.run(["rustc", "-O", "-o", out, os.path.join(SRC, bench + ".rs")],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(f"[skip] rust {bench}: {r.stderr[:200]}", file=sys.stderr)
        return None
    return out

def variants():
    """(lang, label, argv_template, binary_path_or_None)."""
    out = []
    for b in BENCHES:
        out.append(("sxl-vm", b, ["./sxl", "run", f"benchmarks/src/{b}.sx"], None))
        # v1.12.0: the native AOT backend (shared codegen, no C transpilation)
        out.append(("sxl-aot", b, [f"benchmarks/bin/{b}_aot"], None))
        out.append(("sxl-native", b, [f"benchmarks/bin/{b}_sxl", "run", f"benchmarks/src/{b}.sx"], None))
        out.append(("c", b, None, f"benchmarks/bin/{b}"))
        out.append(("python", b, ["python3", f"benchmarks/src/{b}.py"], None))
        out.append(("rust", b, None, f"benchmarks/bin/{b}_rs"))
    return out

def measure(argv, runs):
    rows = []
    for _ in range(runs):
        r = subprocess.run(["python3", MEASURE] + argv, capture_output=True, text=True)
        try:
            rows.append(json.loads(r.stdout.strip().splitlines()[-1]))
        except Exception:
            rows.append({"wall_s": None, "rss_kb": None, "exit": -1, "out": r.stdout[-200:]})
    ok = [r for r in rows if r["exit"] == 0]
    return ok, rows

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--langs", default="all")
    ap.add_argument("--benchs", default="all")
    ap.add_argument("--csv", default=os.path.join(HERE, "results.csv"))
    args = ap.parse_args()

    want_langs = None if args.langs == "all" else set(args.langs.split(","))
    want_benches = None if args.benchs == "all" else set(args.benchs.split(","))

    os.chdir(os.path.dirname(HERE))
    # Build native binaries.
    for b in BENCHES:
        build_c(b)
        build_rust(b)
        # v1.12.0: AOT-compile every benchmark with the native backend.
        aot = os.path.join(HERE, "bin", b + "_aot")
        os.makedirs(os.path.dirname(aot), exist_ok=True)
        subprocess.run(["./sxl", "build", "-o", aot, f"benchmarks/src/{b}.sx"],
                       capture_output=True, text=True)

    results = []
    for lang, bench, argv, binpath in variants():
        if want_langs and lang not in want_langs:
            continue
        if want_benches and bench not in want_benches:
            continue
        if argv is None:
            if not binpath or not os.path.exists(binpath):
                continue
            argv = [binpath]
        if argv is not None and argv[0].startswith("benchmarks/bin") and not os.path.exists(argv[0]):
            continue  # native binary not built (subset limitation) - skip quietly
        ok, rows = measure(argv, args.runs)
        if not ok:
            continue
        walls = [r["wall_s"] for r in ok]
        binary = os.path.getsize(binpath) if binpath else os.path.getsize("./sxl")
        results.append({
            "lang": lang, "bench": bench,
            "wall_mean": statistics.mean(walls),
            "wall_min": min(walls),
            "wall_max": max(walls),
            "rss_kb_max": max(r["rss_kb"] or 0 for r in ok),
            "runs_ok": len(ok), "runs": args.runs,
            "binary_bytes": binary,
        })

    if not results:
        print("no results"); return
    with open(args.csv, "w", newline="") as f:
        wcsv = csv.DictWriter(f, fieldnames=list(results[0].keys()))
        wcsv.writeheader()
        wcsv.writerows(results)
    print(f"wrote {args.csv}")

    # Markdown, grouped by bench with speedup vs python.
    hdr = f"| {'benchmark':9} | {'lang':10} | {'wall mean (s)':>13} | {'min':>8} | {'max':>8} | {'peak RSS (MB)':>13} | {'binary (KB)':>11} |"
    print(hdr)
    print("|" + "-" * (len(hdr) - 1) + "|")
    for b in BENCHES:
        rows = [r for r in results if r["bench"] == b]
        py = next((r for r in rows if r["lang"] == "python"), None)
        for r in sorted(rows, key=lambda r: r["wall_mean"]):
            speed = ""
            if py and py["wall_mean"] > 0:
                speed = f"  ({py['wall_mean']/r['wall_mean']:.1f}x vs py)"
            print(f"| {r['bench']:9} | {r['lang']:10} | {r['wall_mean']:>13.3f} | "
                  f"{r['wall_min']:>8.3f} | {r['wall_max']:>8.3f} | "
                  f"{r['rss_kb_max']/1024:>13.1f} | {r['binary_bytes']/1024:>11.1f} |{speed}")

if __name__ == "__main__":
    main()
