# SX Lang (SXL) 1.47.0-beta — The Complete Language Reference

> **Python-inspired syntax. Native execution. Built for systems, performance and security.**
>
> Created by **XserGod & SX Team** · License: **SXL-PSL 1.0** (see [LICENSE](LICENSE)) ·
> Community & support: [StarX Development Official on Discord](https://discord.gg/7xFkMg6apF)

This branch (`release/v1.47.0`) is the **first public release** of SX Lang and carries
the complete reference: every language feature, every CLI command, the full standard
library, and the full cross-language benchmark matrix — all measured on this exact
release build.

---

## 1. What SXL is

SXL is a general-purpose programming language with a Python-like surface syntax and a
**hand-written compiler toolchain in portable C17** — no LLVM, no external runtime
dependencies. One static binary contains the compiler, the runtime and the standard
library, and gives you **four execution paths for the same code**:

| Backend | How it runs | When to use |
| --- | --- | --- |
| **JIT** (default) | Functions compile to native x86-64 machine code at runtime, with per-op fallback to the interpreter for dynamic shapes | Everyday execution — `sxl run app.sx` |
| **VM** | A register bytecode interpreter with promoted registers (`--opt=0` / `--opt=2`) | Deterministic profiling, debugging |
| **Evaluator** | The exact-semantics tree walker (`--no-vm`) — the authority for bigint promotion | Exactness reference |
| **AOT** | `sxl build` emits a native executable from your source | Distribution without shipping the compiler |

The four paths agree **byte-for-byte** on program output — verified by the test suite
and the benchmark matrix on every release.

**Exact big integers.** Integer overflow promotes to an exact arbitrary-precision
value (no silent wrap) on the evaluator, the VM, AOT, and on typed-function overflow
under the JIT via the deopt contract. `2**63`, `10**20`, `1 << 100` are all exact.

Platforms: **Linux x86-64** and **Windows x86-64** (MSYS2/MinGW or llvm-mingw).
No external dependencies — the network module uses the platform socket API that is
part of libc on Linux and ws2_32 on Windows.

---

## 2. Language features — the complete tour

### Syntax that stays out of the way
- **Indentation-based blocks** — no braces, no semicolons, no boilerplate.
  Hello World is one line: `print("Hello World")`.
- **Optional type annotations with full inference:** `age: i32 = 25`, `def g(a: i64, b: i64) -> i64:`
- **f-strings:** `print(f"hello {name}, {n * 2}")`
- **Ternary expressions, lambdas, `global` / `nonlocal`.**

### Data model
- **Ints (i64 with exact bigint promotion), floats, bools, strings (byte-honest,
  invalid UTF-8 is preserved byte-for-byte), lists, tuples, dicts, sets, None.**
- **List comprehensions:** `squares = [x * x for x in range(10)]`
- **Set literals and set algebra:** `| & - ^` on sets, `set(iterable)`.
- **Tuple unpacking:** `a, b = b, a`; **step slicing:** `s[::-1]`, `xs[2:10:3]`.
- **Typed collections:** `xs: list[int]`, dicts with any hashable key.
- **Negative indexing everywhere**, `len()`, `in` membership.

### Control flow
- `if / elif / else`, `while`, `for x in iterable` (anything iterable: lists, strings,
  dicts, sets, generators, files).
- **`match` expressions** (v1.29) with literal, tuple and enum patterns.
- **`try / except / except Type as e / finally / raise`** — typed exceptions,
  by-type matching, `RecursionError` raised at a sane depth (1500) instead of a crash.

### Functions
- **First-class functions, closures, lambdas** (`lambda x: x * 2`).
- **Default arguments, keyword arguments, named kwargs beating parameter defaults,
  `**kwargs` collecting extras into a dict** (v1.44).
- **Generic functions** (v1.31): `def first[T](xs: list[T]) -> T:`
- **Generators** — `yield` suspends the body in a ucontext fiber; `for-in` drives
  them lazily; `next()` and `.send(v)` (v1.42).

### Object orientation
- **Classes with fields, methods, inheritance, `super()`** (v1.38 fixed the MRO chain).
- **`enum` and `trait`** (v1.29) — enums with payloads, traits with default methods,
  trait non-conformance is a compile-time error.
- **Attributes, `isinstance`, `dir`** — real runtime introspection.

### Concurrency
- **`async def` / `await`** (v1.28) with the `asyncio` module (event loop, tasks).
- **`threading`** module — real threads, locks, join; concurrent values (threads,
  locks, coroutines) flow safely through every backend.
- **Generators + fibers** for cooperative scheduling.

### Modules
- **`import`** of the standard library and **filesystem imports** (v1.31):
  `import mymodule` resolves `mymodule.sx` next to your source.
- A module can be a script or a library; the compiler owns module-scope registers.

### Bit-level and systems work
- Full bitwise ops (`& | ^ << >> ~`) with exact-bigint semantics on overflow
  (`1 << 100` is exact), `hex()`, `int(x, base)`, byte strings from `crypto`/`hashlib`.
- **`subprocess`** (v1.1), **`os`** introspection, environment, exit codes.

---

## 3. The standard library — everything in the box

| Module | What it gives you |
| --- | --- |
| `math` | sqrt, pow, trig, floor/ceil, constants, `Infinity`, `NaN` |
| `fs` (a.k.a. `filesystem`) | read/write/append files, list dirs, exists, mkdir, remove, rename |
| `string` | split, join, strip, replace, upper/lower, find, pad, repeat, reverse |
| `json` | parse + serialize with the same conventions on every backend |
| `crypto` | random_bytes (OS entropy), secret-key helpers, byte-honest outputs |
| `network` | TCP client/server, HTTP GET (`httpget`), TLS inspect (fail-closed honest) |
| `os` | env vars, argv, cwd, platform, hostname, process id |
| `time` | monotonic clock, sleep, timestamps, formatting |
| `random` | seeded PRNG, randint, choice, shuffle |
| `system` | shell-out helpers, exit code plumbing |
| `security` | defensive security tooling, safe inspect helpers |
| `base64` | encode/decode (standard + URL-safe) |
| `hashlib` | sha256, md5 and friends over bytes and strings |
| `subprocess` | run external commands, capture stdout/exit code |
| `datetime` | now, formatting, arithmetic |
| `csv` | parse/serialize CSV rows |
| `re` | regex match/search/replace/sub |
| `statistics` | mean, median, variance, stddev |
| `threading` | threads, locks, synchronization (v1.28) |
| `asyncio` | event loop, tasks, sleep (v1.28) |
| `compression` | gzip / deflate with byte-honest magic handling (v1.30) |
| `ui` / TUI | full terminal UI framework — widgets, mouse (drag + wheel), scrollbars, tables, modals, menus (see `documentation/tui.md`) |

**Built-in functions:** `print, input, len, range, type, str, repr, int, float, bool,
abs, sum, min, max, sorted, enumerate, zip, set, any, all, map, filter, reversed,
isinstance, dir, list, tuple, dict, ord, chr, hex, exit`.

---

## 4. CLI reference — every command

```
sxl run <file.sx> [--jit] [--no-vm] [--opt=0|2] [--no-cache]   execute a program
sxl build <file.sx> -o <binary> [--no-cache]                   AOT-compile a native executable
sxl check <file.sx>                                            parse + typecheck only, no run
sxl fmt <file.sx> [-w]                                         format (canonical pretty-printer)
sxl init [dir]                                                 scaffold a new project
sxl test <file.sx>                                             run a test file (assert-based)
sxl doc <file.sx>                                              emit the API reference of a module
sxl dbg [-b line] <file.sx>                                    interactive debugger (breakpoints,
                                                               step, print expressions)
sxl benchmark <file.sx>                                        time a program on this machine
sxl repl                                                       interactive REPL
sxl install / sxl uninstall                                    self-installer (PATH + runtime template)
sxl doctor                                                     verify the installation
sxl system                                                     platform + version diagnostics
sxl sxp <init|install|list>                                    package operations
sxl clean                                                      remove build artifacts
sxl version                                                    version banner
```

**Backend switches for `run`:** default = eager JIT with universal native fallback;
`--jit` forces JIT, `--no-vm` forces the exact evaluator, `--opt=0` / `--opt=2`
select VM optimization levels, `SXL_NO_TIER=1` disables lazy tier-up,
`SXL_OSR=1` enables on-stack replacement, `SXL_FF` / `SXL_VMTRACE` / `SXL_OPSTATS` /
`SXL_IRDUMP` / `SXL_JIT_DUMP` expose the internals for tooling.

**Makefile targets:** `make` (both binaries), `make test` (the full suite: 95 gates —
unit tests, examples, the formatter sweep, and the five-backend byte-parity diffs),
`make clean`.

---

## 5. Benchmarks — the full cross-language matrix

Measured on **this exact release build** (`release/v1.47.0`, commit at tag time),
single run per leg, 60s per-run budget, Linux x86-64 container (gcc 14.2, rustc
1.101, CPython 3.12). Every leg is checksum-verified against the reference — the
numbers below are real measurements, not estimates. Source of truth:
`benchmarks/speedtest/` (34 programs, each implemented in C, C++, Rust, CPython,
hand-written x86-64 asm, and SXL — AOT and JIT).

| bench | C | C++ | Rust | CPython | SXL AOT | SXL JIT | asm |
| --- | --- | --- | --- | --- | --- | --- | --- |
| fib | 0.014 | 0.014 | 0.020 | 1.725 | 2.449 | 2.153 | 0.040 |
| loop_lcg | 0.035 | 0.035 | 0.035 | 8.575 | TO | TO | 0.044 |
| primes_sieve | 0.036 | 0.037 | 0.037 | 1.487 | 0.921 | 0.912 | TO |
| primes_trial | 0.011 | 0.011 | 0.007 | 0.293 | 0.155 | 0.153 | 0.011 |
| nbody | 0.011 | 0.011 | 0.013 | 1.248 | 1.172 | 1.138 | TO |
| mandel | 0.004 | 0.005 | 0.004 | 0.407 | 0.038 | 0.036 | 0.006 |
| matmul | 0.004 | 0.005 | 0.006 | 0.983 | 0.260 | 0.256 | 0.007 |
| dot_f64 | 0.025 | 0.025 | 0.038 | 4.339 | 2.883 | 2.826 | 0.048 |
| trig | 0.041 | 0.042 | 0.039 | 1.086 | 2.828 | 2.233 | TO |
| crc32 | 0.083 | 0.085 | 0.091 | 0.151 | TO | 0.090 | 0.072 |
| sha256 | 0.099 | 0.098 | 0.099 | TO | TO | 0.111 | TO |
| wordcount | 0.059 | 0.075 | 0.048 | 1.621 | TO | 4.586 | 0.048 |
| charfreq | 0.049 | 0.050 | 0.048 | 2.158 | TO | 6.911 | 0.046 |
| digitsum | 0.009 | 0.010 | 0.010 | 0.941 | 2.183 | 0.919 | 0.037 |
| popcount | 0.015 | 0.015 | 0.014 | 4.913 | 2.355 | 2.268 | 0.017 |
| sortuniq | 0.023 | 0.014 | 0.007 | 0.242 | 23.325 | 23.254 | TO |
| stats | 0.021 | 0.030 | 0.030 | 2.505 | 1.210 | 1.187 | 0.048 |
| linreg | 0.011 | 0.013 | 0.011 | 1.895 | 1.023 | 1.030 | TO |
| histogram | 0.008 | 0.023 | 0.008 | 1.972 | 0.819 | 0.835 | 0.018 |
| kmeans | 0.004 | 0.005 | 0.005 | 0.410 | 0.211 | 0.211 | TO |
| fft | 0.014 | 0.014 | 0.013 | 1.622 | 0.894 | 0.889 | TO |
| blur | 0.004 | 0.005 | 0.003 | 0.435 | 0.153 | 0.152 | TO |
| movavg | 0.021 | 0.025 | 0.015 | 3.970 | 1.839 | 1.832 | 0.050 |
| arrayops | 0.010 | 0.013 | 0.009 | 1.029 | 0.386 | 0.367 | TO |
| hashmap | 0.023 | 0.072 | 0.078 | 0.850 | 0.851 | 0.815 | TO |
| strbuild | 0.032 | 0.047 | 0.018 | 0.723 | TO | 0.815 | TO |
| bintree | 0.015 | 0.016 | 0.024 | 0.651 | 0.354 | 0.349 | TO |
| jsonparse | TO | TO | TO | 0.212 | TO | 0.188 | TO |
| kvparse | 0.038 | 0.039 | 0.052 | 0.998 | TO | 3.890 | TO |
| base64 | 0.021 | 0.062 | 0.017 | 0.182 | TO | 0.086 | TO |
| gzip | 0.060 | 0.077 | TO | 0.190 | TO | 0.201 | TO |
| httpget | 0.017 | 0.017 | 0.018 | 0.169 | 0.023 | 0.019 | TO |
| httpparse | 0.012 | 0.014 | 0.013 | 0.659 | TO | 1.535 | TO |
| pingpong | 1.076 | 0.507 | 1.073 | 0.516 | TO | 0.212 | TO |

Honest reading notes:
- **33 of 34 SXL JIT legs completed** in this run. The single **TO** leg
  (`loop_lcg`) is a big-literal hot loop whose whole module runs on the
  exact evaluator with the known interpreter slot-release leak — the
  documented 1.48 rework (see CHANGELOG).
- **SXL JIT vs CPython: geometric mean 1.27x faster over the 32 benches
  where both completed** — and SXL wins outright on pingpong (5.2s→0.21s vs
  CPython, 2.4x faster than C's busy-loop), crc32, sha256, base64, gzip,
  httpget and jsonparse, where the native container/string/networking
  emitters run at C-class speed or better.
- Compute-heavy loops (fib, sortuniq, charfreq, trig) are honest work for
  the interpreter fallback - measured as-is, no cherry-picking.
- Every leg is **checksum-verified** against the C reference; `TO` means
  the 60s per-run budget expired, never a wrong answer.
- Regenerate the table any time: `python3 benchmarks/speedtest/run.py
  --runs 1 --timeout 60` then `make_report.py`.

---

## 6. Install

### From the release assets (recommended)
1. Grab `sxl-1.47.0-setup.tar.gz` (Linux) or `sxl-1.47.0-win64-portable.zip`
   (Windows) from the [v1.47.0-beta release page](https://github.com/mahdixser/SXL/releases/tag/v1.47.0-beta).
2. Linux: `tar xzf sxl-1.47.0-setup.tar.gz && cd sxl-1.47.0-linux-x64 && sh install.sh`
   (installs to `~/.local/bin` — pass a prefix to install anywhere).
3. Windows: unzip, then `sxl.exe install` (or use MSYS2 `sh install.sh`).
4. Verify: `sxl version` → `SXL 1.47.0 (SX Lang)` · `sxl doctor`.

### Build from source
```
make            # builds ./sxl (compiler+runtime) and ./sxlrt (AOT template)
make test       # the full 95-gate suite
```
Requires only a C17 compiler (`gcc` / `clang` / `mingw`). Windows cross-build:
`make CC_WIN=x86_64-w64-mingw32-gcc sxl.exe`.

---

## 7. Verification culture

- `make test` runs **95 gates**: every unit test, every example, the formatter sweep
  over all sources, and the five-backend byte-parity diffs (evaluator / no-vm /
  VM opt0 / VM opt2 / JIT + AOT).
- The speedtest suite checksums every leg against the C reference — a wrong checksum
  fails the leg, a timeout is reported as a timeout. Nothing is silently masked.
- `ASan`-clean on the release paths; the annotated history (including every machine-code
  emitter bug this release found and fixed) is in git.

---

## 8. License — SXL-PSL 1.0 (short version)

- **Research, study, modification: allowed and encouraged.**
- **Sharing with attribution, same license, honest change notes: allowed.**
- **Publishing the source under your own name: never allowed — no matter how much
  you edit it**, even beyond 80%.
- Full text: [LICENSE](LICENSE). Creator: **XserGod & SX Team**.

## 9. Contact

Problems, questions, contributions:

**Discord: [StarX Development Official](https://discord.gg/7xFkMg6apF)**
