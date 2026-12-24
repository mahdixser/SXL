#!/usr/bin/env python3
# speedtest matrix runner: builds every language's binary, runs each
# benchmark N times per language, verifies checksum agreement across
# languages, and writes results.csv.
#
# Usage:
#   python3 run.py --runs 3              # full build + timed matrix
#   python3 run.py --runs 1 --verify-only  # checksum agreement pass only
import argparse
import csv
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
SXL = os.path.join(REPO, "sxl")
SRC = os.path.join(HERE, "src")
BIN = os.path.join(HERE, "bin")
RUST_ENV = dict(os.environ)
RUST_ENV["RUSTUP_HOME"] = "/tmp/rust/rustup"
RUST_ENV["CARGO_HOME"] = "/tmp/rust/cargo"
RUST_ENV["PATH"] = "/tmp/rust/cargo/bin:" + RUST_ENV.get("PATH", "")

BENCHES = [
    "fib", "loop_lcg", "primes_sieve", "primes_trial", "nbody", "mandel",
    "matmul", "dot_f64", "trig", "crc32", "sha256",
    "wordcount", "charfreq", "digitsum", "popcount", "sortuniq",
    "stats", "linreg", "histogram", "kmeans", "fft", "blur", "movavg",
    "arrayops", "hashmap", "strbuild", "bintree",
    "jsonparse", "kvparse", "base64", "gzip",
    "httpget", "httpparse", "pingpong",
]

DOMAINS = {
    "fib": "compute", "loop_lcg": "compute", "primes_sieve": "compute",
    "primes_trial": "compute", "nbody": "compute", "mandel": "compute",
    "matmul": "compute", "dot_f64": "compute", "trig": "compute",
    "crc32": "compute", "sha256": "compute",
    "wordcount": "counting", "charfreq": "counting", "digitsum": "counting",
    "popcount": "counting", "sortuniq": "counting",
    "stats": "analysis", "linreg": "analysis", "histogram": "analysis",
    "kmeans": "analysis", "fft": "analysis", "blur": "analysis",
    "movavg": "analysis",
    "arrayops": "memory", "hashmap": "memory", "strbuild": "memory",
    "bintree": "memory",
    "jsonparse": "text", "kvparse": "text", "base64": "text", "gzip": "text",
    "httpget": "network", "httpparse": "network", "pingpong": "network",
}

# hand-written asm kernels
ASM_BENCHES = [
    "loop_lcg", "fib", "primes_trial", "digitsum", "popcount", "crc32",
    "wordcount", "charfreq", "matmul", "histogram", "dot_f64", "stats",
    "movavg", "mandel",
]

# languages that implement each benchmark (asm handled by ASM_BENCHES)
EXCLUDE = {
    "jsonparse": {"c", "cpp", "rust"},      # no stdlib JSON in C/C++; Rust has none in std
    "gzip": {"rust"},                        # no stdlib deflate in Rust
}
LANGS = ["c", "cpp", "rust", "python", "sxl-aot", "sxl-jit"]

SXL_BUILDS = os.path.join(BIN, "sxl-aot")


def build():
    os.makedirs(BIN, exist_ok=True)
    os.makedirs(SXL_BUILDS, exist_ok=True)
    print("== build C")
    r = subprocess.run(["gcc", "-O2", "-o", os.path.join(BIN, "c_bench"),
                        os.path.join(SRC, "c", "part1.c"),
                        os.path.join(SRC, "c", "part2.c"),
                        os.path.join(SRC, "c", "main.c"),
                        "-lm", "-lz", "-lpthread"], capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr[:3000]); sys.exit(1)
    print("== build C++")
    r = subprocess.run(["g++", "-O2", "-std=c++20", "-o", os.path.join(BIN, "cpp_bench"),
                        os.path.join(SRC, "cpp", "part1.cpp"),
                        os.path.join(SRC, "cpp", "part2.cpp"),
                        os.path.join(SRC, "cpp", "main.cpp"),
                        "-lm", "-lz", "-lpthread"], capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr[:3000]); sys.exit(1)
    print("== build Rust")
    r = subprocess.run(["rustc", "-O", "--edition", "2021", "-o",
                        os.path.join(BIN, "rust_bench"),
                        os.path.join(SRC, "rust", "bench.rs")],
                       env=RUST_ENV, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr[:3000]); sys.exit(1)
    print("== build asm")
    for name in ASM_BENCHES:
        r = subprocess.run(["gcc", "-O2", "-o", os.path.join(BIN, "asm_" + name),
                            os.path.join(SRC, "asm", name + ".s")],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print("asm build failed:", name, r.stderr[:1000]); sys.exit(1)
    print("== build SXL AOT")
    aot_ok = {}
    for name in BENCHES:
        out = os.path.join(SXL_BUILDS, name)
        r = subprocess.run([SXL, "build", os.path.join(SRC, "sxl", name + ".sx"),
                            "-o", out, "--no-cache"], capture_output=True, text=True)
        aot_ok[name] = (r.returncode == 0 and os.path.exists(out))
        if not aot_ok[name]:
            print("  AOT unavailable for", name, "-", (r.stderr or r.stdout).strip().splitlines()[-1:] )
    return aot_ok


def run_one(lang, name, aot_ok, timeout=600):
    if lang == "c":
        cmd = [os.path.join(BIN, "c_bench"), name]
    elif lang == "cpp":
        cmd = [os.path.join(BIN, "cpp_bench"), name]
    elif lang == "rust":
        cmd = [os.path.join(BIN, "rust_bench"), name]
    elif lang == "python":
        cmd = ["python3", os.path.join(SRC, "py", "bench.py"), name]
    elif lang == "asm":
        cmd = [os.path.join(BIN, "asm_" + name)]
    elif lang == "sxl-jit":
        cmd = [SXL, "run", os.path.join(SRC, "sxl", name + ".sx")]
    elif lang == "sxl-aot":
        if not aot_ok.get(name):
            return None
        cmd = [os.path.join(SXL_BUILDS, name)]
    cwd = os.path.join(SRC, "py") if lang == "python" else HERE
    t0 = time.perf_counter()
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"error": "timeout"}
    wall = time.perf_counter() - t0
    if r.returncode != 0:
        return {"error": (r.stderr or r.stdout).strip().splitlines()[-1][:200] if (r.stderr or r.stdout).strip() else "exit %d" % r.returncode}
    m = re.findall(r"CHECKSUM (-?\d+)", r.stdout)
    if not m:
        return {"error": "no checksum"}
    return {"wall": wall, "checksum": int(m[-1])}


def httpget_with_server(lang, name, aot_ok, runs, timeout):
    """httpget runs against the fixture server; start/stop it around the runs."""
    server = subprocess.Popen(["python3", os.path.join(HERE, "server", "httpd.py")],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.5)
    try:
        return timed_runs(lang, name, aot_ok, runs, timeout)
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()


def timed_runs(lang, name, aot_ok, runs, timeout):
    times = []
    checksums = []
    for _ in range(runs):
        res = run_one(lang, name, aot_ok, timeout)
        if res is None:
            return {"status": "no-binary"}
        if "error" in res:
            return {"status": "error:" + res["error"]}
        times.append(res["wall"])
        checksums.append(res["checksum"])
    return {
        "status": "ok",
        "wall_min": min(times),
        "wall_mean": sum(times) / len(times),
        "checksum": checksums[0],
        "self_consistent": len(set(checksums)) == 1,
        "runs": runs,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--out", default=os.path.join(HERE, "results.csv"))
    args = ap.parse_args()

    aot_ok = build()

    langs_for = {}
    for b in BENCHES:
        ls = []
        for l in LANGS:
            if l in EXCLUDE.get(b, set()):
                continue
            if l == "sxl-aot" and not aot_ok.get(b):
                continue
            ls.append(l)
        if b in ASM_BENCHES:
            ls.append("asm")
        langs_for[b] = ls

    rows = []
    ref = {}  # benchmark -> canonical checksum (prefer C, else python)
    for b in BENCHES:
        print("==", b)
        for l in langs_for[b]:
            if b == "httpget":
                res = httpget_with_server(l, b, aot_ok, args.runs, args.timeout)
            else:
                res = timed_runs(l, b, aot_ok, args.runs, args.timeout)
            if res.get("status") == "ok":
                if b not in ref and l in ("c", "python"):
                    ref[b] = res["checksum"]
                print("   %-8s %8.3fs  cs=%s%s" % (l, res["wall_min"], res["checksum"],
                      "" if res["self_consistent"] else " (inconsistent runs)"))
            else:
                print("   %-8s %s" % (l, res.get("status", "?")))
            rows.append({
                "lang": l, "bench": b, "domain": DOMAINS[b],
                "status": res.get("status", "?"),
                "checksum": res.get("checksum", ""),
                "self_consistent": res.get("self_consistent", ""),
                "wall_min": "%.6f" % res["wall_min"] if res.get("status") == "ok" else "",
                "wall_mean": "%.6f" % res["wall_mean"] if res.get("status") == "ok" else "",
                "runs": res.get("runs", ""),
            })

    with open(args.out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["lang", "bench", "domain", "status",
                                          "checksum", "self_consistent",
                                          "wall_min", "wall_mean", "runs"])
        w.writeheader()
        w.writerows(rows)
    print("results ->", args.out)

    if args.verify_only:
        print("\n== checksum agreement ==")
        bad = 0
        for b in BENCHES:
            want = ref.get(b)
            if want is None:
                continue
            for r in rows:
                if r["bench"] != b or r["status"] != "ok":
                    continue
                if r["lang"] in ("c", "python") and b not in ("gzip",):
                    continue  # reference langs
                if b == "gzip":
                    continue  # compressor-specific by design
                if int(r["checksum"]) != want:
                    print("  MISMATCH %s %s: %s != %s" % (r["lang"], b, r["checksum"], want))
                    bad += 1
        print("  mismatches:", bad)


if __name__ == "__main__":
    main()
