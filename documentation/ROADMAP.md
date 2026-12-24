# SX Lang Roadmap

This document tracks the planned evolution of SX Lang. The v1.0.0 release
delivers a complete, working language: a Python-inspired syntax, a tested
tree-walking interpreter, and a standard library covering the core use
cases. Each subsequent release will move SXL closer to its long-term goal of
native execution performance while preserving the simple developer
experience.

## v1.32.0 - developer tools (complete)

- `sxl fmt` - real token-based formatter with parse-verified output.
- `sxl doc` - markdown API reference from the AST.
- `sxl dbg` - breakpoints, stepping and live-scope expression printing.

## v1.31.0 - generics + SXP (complete)

- Declared type parameters (`def f[T](x: List[T])`) with enforced
  call-boundary annotations on every path.
- `sxl sxp init|install|list` + filesystem module imports under
  sxl_modules/ (transitive deps, manifest recording, module caching).

## v1.29.0 - ADTs, pattern matching, traits (complete)

- `enum` tagged constructors with structural equality and namespaces.
- `match`/`case`: literals, captures, wildcard, sequences, (nested)
  constructor patterns, alternation, guards - subject evaluated once.
- `trait` with required/default methods, loud conformance errors and
  `isinstance` support - all soft-keyword safe with existing code.

## v1.28.0 - Concurrency (complete)

- Real `async def` / `await` on stackful fibers with an event loop
  (`asyncio.run`/`sleep`/`gather`/`spawn`) - the keywords reserved since
  v1.0 finally work end to end.
- A `threading` module with real OS threads under a GIL (locks, joins,
  results, error propagation), I/O blocking points release the lock so
  threads genuinely overlap.
- `sxl build` rejects async functions loudly and runs threads natively in
  standalone AOT binaries.

The versioning policy is `MAJOR.MINOR.PATCH`:

- **MAJOR** for very large changes (a new execution engine, breaking syntax
  changes).
- **MINOR** for medium changes (new standard-library modules, new language
  constructs).
- **PATCH** for small changes (bug fixes, minor improvements).

## v1.6.0 - v1.10.0 — Compiler roadmap (complete)

The Phase 0-4 plan introduced with the v1.6.0 compiler rewrite is
complete as of v1.10.0:

- Phase 0 (measurement): `benchmarks/` with SXL/C/Rust/Python workloads.
- Phase 1: typed register IR + bytecode VM (`compiler/ir/`).
- Phase 2: IR optimisation - constant folding/propagation, copy
  propagation, DCE, CSE, strength reduction, LICM, inlining (`--opt`).
- Phase 3: x86-64 JIT (`compiler/jit/`), full-IR coverage; since v1.11.0
  the JIT is the DEFAULT backend (`--no-jit` opts out) with fully-native
  typed list reads and dynamic int arithmetic, byte-identical output
  enforced in CI. The remaining per-op step fallback covers the rare
  dynamic shapes (dicts, strings, floats pow/mod, dynamic calls).
- Phase 4: ownership/borrow checking with interprocedural contracts,
  arena-backed container storage, native ownership transfer at returns.

## v1.0.x — Stabilisation and polish

- Bug fixes reported against the v1.0.0 interpreter. (v1.2.0 corrected
  `nonlocal`/closure scoping and step slicing; v1.1.0 fixed slice starts
  and dict.pop retention.)
- Additional standard-library module coverage. Done so far: base64,
  hashlib, subprocess, datetime, csv (v1.1.0) and re, statistics (v1.2.0);
  compression is still open.
- Improved error messages with "did you mean" suggestions for undefined
  names.
- Fuzz testing of the lexer and parser to harden against malformed input.

## v1.1 — Intermediate representation

- Introduce a typed intermediate representation (IR) between the AST and the
  evaluator.
- The IR will be the foundation for both optimisation passes and the future
  native backend.
- The tree-walking interpreter remains available as a fallback and as the
  reference semantics.
- Constant folding, dead-code elimination and simple inlining at the IR
  level.

## v2.0 — Native execution

- AOT compilation to native machine code, producing standalone executables.
  *(**Landed in v1.5.0**: `sxl build` emits C and compiles it with the
  platform toolchain, no LLVM dependency.)*
- A JIT mode that compiles hot functions in memory.
  *(**Landed in v1.8.0 and completed in v1.9.0**: a real x86-64 backend in
  `compiler/jit/jit.{h,c}` that lowers IR to machine code in mmap'd W^X
  memory. v1.8.0 compiled only pure-numeric functions; v1.9.0 covers the
  full IR - float math, integer division/modulo, calls and recursion natively,
  remaining dynamic ops through a per-op step helper with exact interpreter
  semantics - about 6x the register VM on the arithmetic + call-heavy
  benchmark.)*
- LLVM or Cranelift as the code-generation backend, accessed through a C
  API so the compiler stays in C.
- Profile-guided optimisation as a follow-on capability.
- Benchmark suite comparing SXL against C, Rust and Python on equivalent
  workloads, with reproducible scripts.

## v2.x — Performance and low-level control

- SIMD intrinsics (SSE, AVX2, AVX-512, ARM NEON) with runtime CPU feature
  detection and portable fallbacks.
- Inline assembly syntax for carefully selected performance-critical
  routines.
- Manual memory management primitives: arenas, memory pools, custom
  allocators. *(Landed across v1.7.0 and v1.10.0: the arena allocator
  runtime ships in `compiler/core/sxl_arena.{h,c}`, and since v1.10.0
  list/dict/set backing arrays route through per-call scratch scopes
  under `--arena`, with scope-leave evacuation for escaping objects.)*
- A static type checker that enforces the `i32`/`f64`/... annotations v1
  accepts and ignores. *(**Landed in v1.5.0**: `sxl run --strict-types`.)*
- Ownership and borrowing-inspired safety checks in safe mode.
  *(Landed in v1.7.0, completed in v1.10.0: the borrow checker in
  `compiler/semantic/borrow.{h,c}`, opt-in via `sxl run --borrow-check`.
  Catches use-after-move, double-move, use-after-free and double-free at
  compile time; since v1.10.0 also interprocedural ownership contracts
  (consuming-parameter summaries) and element move-out of `xs[i]` with
  literal indices.)*

## v3.0 — Ecosystem

- A package manager (`SXP`) with dependency resolution, lock files, signed
  releases and an official package registry.
- A source-level debugger with breakpoints, variable inspection and stack
  traces.
- A language server implementing the Language Server Protocol for editor
  integration.
- A formatter that produces canonical source layout.
- A documentation generator that emits API docs from module metadata.
- A cross-platform GUI library with a consistent API on Windows and Linux.

## Cross-cutting work

- Cross-platform CI on Linux and Windows, x86-64 and ARM64.
- Reproducible builds: bit-identical binaries from the same source tree.
- Security auditing of the standard library, especially the cryptography and
  networking modules.
- Stability guarantees for the public language surface and module ABI.

## Non-goals

- SXL will not claim to be faster than C, Rust or Mojo without reproducible
  benchmarks.
- SXL will not invent proprietary cryptographic algorithms.
- SXL will not add malware-generation, credential-theft, stealth or
  security-evasion features. The security ecosystem is strictly defensive.
