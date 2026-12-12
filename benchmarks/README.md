# SXL Benchmark Suite (Phase 0+)

Five workloads with byte-identical algorithms across SXL / C / Rust / Python
(fib, loop_sum 1e8, matmul 512, tokenize 300k words, bintree depth-16).
Every claim in CHANGELOG/ROADMAP must have a row in results.csv.

## Baseline vs current (mean of 3 runs, this machine, gcc -O2 / python3)

| benchmark  | C      | CPython | tree-walker (v1.5.0) | IR VM + opt (current) | VM vs walker | VM vs CPython |
|----------- |-------:|--------:|---------------------:|----------------------:|-------------:|--------------:|
| fib(35)    | 0.014s | 1.43s   | 8.34s                | 1.40s                 | 5.9x         | ~1.0x         |
| loop_sum   | 0.141s | 26.2s   | 12.84s               | 4.75s                 | 2.7x         | 5.6x faster   |
| matmul 512 | 0.117s | 28.6s   | 31.30s               | 12.65s                | 2.5x         | 2.2x faster   |
| tokenize   | 0.008s | 0.232s  | 0.588s               | 0.21s                 | 2.8x         | ~1.1x faster  |
| bintree    | 0.006s | 0.069s  | 0.201s               | 0.10s                 | 2.0x         | ~0.8x         |

fib peak RSS: 925 MB (tree-walker) -> 12.6 MB (VM).

## Honest notes

- The VM beats CPython on loop-heavy workloads, is at parity on the
  recursion-heavy fib, and still loses to CPython on allocation-heavy
  bintree (refcount churn on every OBJ register).
- Rust sources are checked in but rustc is unavailable in the build
  environment; the row is omitted rather than estimated.
- `sxl build` (native AOT) does not cover these benchmarks yet - they use
  dynamic features the native subset rejects; future AOT-subset work.
- JIT comparisons use `benchmarks/v190_jit.sx` (the v1.9.0 Phase-3
  workload: mix-hash 20M + call loop + fib_iter(90)); VM, JIT and AOT
  outputs are asserted byte-identical by the benchmark script before
  timing.
- Phase 2 passes (--opt=1..3, default 3): since v1.10.0 - constant propagation + folding, copy propagation, DCE, LICM, CSE and inlining; previously constant folding on
  prologue-constant registers, DCE, CSE in straight-line regions, strength
  reduction, small-function inlining. Measured deltas on the current suite
  are small (the builder already emits tight code); the passes matter more
  as the IR gains higher-level lowering. LICM is NOT implemented as a
  general pass (see compiler/ir/opt.c comment) - the prologue literal table
  covers the dominant case.
- Checker: every benchmark prints checksums; all implementations agree.

## Reproduce

    python3 benchmarks/run.py --runs 3            # CSV + markdown table
    ./sxl run benchmarks/src/fib.sx               # single workload
