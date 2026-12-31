# SX Lang Changelog

All notable changes to SX Lang are documented in this file. The format is
based on [Keep a Changelog](https://keepachangelog.com/) and the project
adheres to [Semantic Versioning](https://semver.org/).

## [1.47.0] - 2026-12-31 (beta) (JIT speed work: native dynamic arithmetic and typed-list stores)

### Changed
- **Native dynamic arithmetic (`BIN_DYN`).** The JIT no longer falls back to
  the interpreter for every dynamic operation: int ADD/SUB/MUL compile to one
  instruction with a `JO` overflow site (the v1.39.0 deopt contract - the
  evaluator re-runs the op with exact bigint semantics), and every INT/FLOAT
  mix of ADD/SUB/MUL/DIV compiles to SSE2 (`cvtsi2sd` +
  `addsd`/`subsd`/`mulsd`/`divsd`), with DIV escaping to the helper when the
  divisor compares equal to zero (SXL raises `ZeroDivisionError` for int 0
  AND float 0.0). Every other op/type shape still falls back to
  `sxl_rt_arith`, the exact-semantics authority.
- **Native typed-list stores (`SET_LIST_I/F/O`).** Typed-list assignment no
  longer round-trips through the shared op helper: the fast path retains the
  new value (obj kinds, `SXL_REF_IMMORTAL` guarded), releases the old element
  (kind-guarded, memory-form dec, free-at-zero), stores the box inline, and
  keeps the flat i64 mirror truthful - an inline `flat[idx] = payload` for
  INT/BOOL stores within `flat_cap`, a `SXH_FLAT_KILL` helper call
  otherwise. Retain-before-release makes `xs[i] = xs[j]` self-alias stores
  safe exactly like the VM. `SXH_FLAT_KILL` is plumbed through
  `aot_reloc.h`, the JIT helper resolver and the AOT boot table.
- **Hot-loop environment flags are cached once per process** (`SXL_FF`,
  `SXL_VMSP`, `SXL_TD`, `SXL_NO_TIER`, `SXL_OSR`, `SXL_VMTRACE`): `getenv`
  scans the whole environ block on every call, and `frame_free` plus the
  `OP_LT_I` trace paid that per frame / per compare. `SXL_ARITH_DEBUG` is
  cached the same way.
- **The release source ships comment-free** (beta drop request): every
  comment was removed from the tracked `.c`/`.h` sources by a string-aware
  stripper (verified idempotent, zero comment starts remain, byte-identical
  test results before and after). The annotated history stays in git. The
  sweep was then completed over the remaining code files - the Makefile and
  every tracked `.py`/`.sh` script (benchmarks, packaging, speedtest) - with
  shebangs preserved, and the stale `1.40.0` version refs in the Makefile
  and the packaging README were aligned to `1.47.0` - the version string itself stays plain, the beta label lives beside it (release tag `v1.47.0-beta`), not inside it.

### Fixed
- **The flat-mirror store bug.** The first native store emitter bypassed the
  mirror maintenance that `sxl_rt_list_set` performs, so a typed store
  followed by a fast typed read returned the stale pre-store value under
  `--jit`. The native emitter now maintains the mirror inline or kills it.
- **`emit_get_list_obj`'s retain was a REGISTER-form `inc r11`** (`FF /0`
  with mod=3): it never touched any refcount and corrupted the container
  pointer register instead. It is now the `SXL_REF_IMMORTAL`-guarded
  memory-form increment of the element pointer - the same dance the VM's
  `frame_load_obj` does.
- **Two register-form `dec rcx` sites** (same `FF /1` mod=3 bug family): the
  old-element release in the native paths now decrements the refcount in
  memory, so release-to-zero actually frees.
- **`sxl_rt_list_set` leaked the old element**: the header contract says
  "releases old" but the body only retained the new value. It releases now
  (retain-before-release), and the tree-walker's compensating explicit
  pre-release was removed before it could become a double-free.
- **Four machine-code emitter bugs found by the five-backend matrix and the
  JIT dumps while landing the native paths** (any one of them would have
  shipped silently): a `jmp rel8` skipping 8 bytes of a 10-byte `movsd`
  block; two operand-selector `je +10` that landed on the trailing `jmp`
  instead of the `movsd` (the FLOAT path executed with a stale xmm register
  - `v * 4` returned 0.0); a stray disp8 byte after a `mod=0` /
  SIB-base=`rsp` `movsd` that executed as code (segfault one byte past the
  park store); and the mirror-update capacity compare clobbering the INT
  payload register (`xs[0] = 3` read back `2*flat_cap` - 16 and 262144 in
  the repro), fixed with correctly REX.R/B-encoded r10 forms.

### Verified
- `make test`: 126 PASS, exit 0 - evaluator / VM (opt 0+2) / JIT byte-
  identical, and the AOT native output byte-identical - run twice, before
  AND after the comment strip.
- JIT == VM byte-identical on focused probes: overflow deopt (the v1.45
  suite's test_v145_overflow covers the JO deopt path), float/int dynamic
  arithmetic, typed-list stores including the flat mirror, bigint cold-path
  arithmetic.
- ASan over the probe and regression set: no use-after-free, no
  double-free; the LeakSanitizer report is the pre-existing
  process-lifetime set (globals, registry, IR, JIT code pool) and appears
  on the evaluator path too.

### Known (beta)
- The vs-Rust speedtest matrix has NOT been re-measured for this build; the
  `benchmarks/speedtest/results.csv` numbers predate the native paths.
  The kvparse/httpparse timeouts and the hashmap checksum mismatch from the
  v1.45.0 baseline are still open.
- Beta means the tag says so: expect rough edges.

## [1.40.0] - 2026-12-26 (part 8 - side effects happen exactly once)

### Fixed
- **Overflow promotion no longer re-executes calls (the critical 1.39 regression).**
  In 1.39, when a typed i64 operation overflowed, the deopt protocol asked the
  caller to re-run the whole call on the tree-walker, repeating every side
  effect: a `bump()` that writes a file ran 3x under the default JIT, 2x under
  AOT. v1.40.0 fixes this at three levels:
  - **The interpreter (VM) promotes in place.** The overflowed operation is
    re-computed exactly via bigint arithmetic and the result lands in the
    register it belongs to (`ri_promoted[r]`); execution continues at the next
    instruction. `BOX`, `RET`, `MOV`, `UNBOX`, the comparisons, `I2F`,
    `GET_LIST_IC` and `JMPIF` all understand promoted registers, and a bigint
    flowing into a typed slot via `UNBOX` promotes the destination instead of
    raising. No call is ever re-executed.
  - **Side-effectful defs never lower to native code.** A def that calls an
    import-module function (`fs.read`, ...) - or transitively calls another
    such def - stays on the interpreter, so the 1.39-style deopt re-run
    (which remains sound for pure numeric functions like `fib`) can never
    repeat an observable call. When any side-effectful def exists, the module
    top level also stays on the evaluator.
  - **AOT binaries re-run from the carried source** on deopt (unchanged from
    1.39, and now safe for the same reason); builds containing side-effectful
    defs are refused with a clear message, as before.
- **Native-frame teardown double-release (heap corruption).** The JIT
  dispatcher's frame teardown released every object register once via the
  parameter pass and a second time via `frame_free`'s release-all loop,
  corrupting the heap on any call whose callee allocated objects. Teardown
  now releases params, then non-params, then any promoted bigints, exactly
  once, matching the interpreter's discipline.
- **Generator IR builder out-of-bounds write (ASan, ir_build.c:2468).**
  After a mid-statement bail (e.g. a `yield` inside a long `elif` chain),
  `emit()` returns -1 but the if/while backpatch code still wrote
  `code[-1].imm`. Emission now stops at the first failed emit and no
  post-bail backpatch runs. `tests/test_v140_gen.sx` is clean under
  AddressSanitizer.
- **VM output buffering restored.** The 1.39 buffered-output protocol
  (partial native output discarded on deopt, tree-walker re-emits) is back,
  so a deopted pure function's partial prints are not doubled.

### Added
- `tests/test_v146_sideeffect.sx`: overflow promotion must not repeat side
  effects (append-once, counter-once, exact bigint square, plain path
  unaffected). Part of `make test`.
- `ir_func_calls_module_attr` / `ir_func_calls_side_effect` walkers: the
  lowering gate for side-effectful defs (statement bodies are plain
  AstBlocks; the walker handles wrapped expressions, if/elif chains,
  while/for bodies and nested call arguments).

## [1.39.0] - 2026-12-25 (part 7 - the correctness release)

### every audit bug fixed; overflow now promotes to exact bigints

- **Integer overflow promotes to bigint (Python semantics)**:
  `9223372036854775807 + 1` is `9223372036854775808`, not a negative
  number; `10**10 * 10**10` is `100000000000000000000` even inside
  typed i64 functions. The evaluator promotes directly; the VM's typed
  i64 ops and the native JIT sites detect overflow and deopt the call to
  the dynamic evaluator (the machine-code stubs jump to the None-return
  epilogue, the VM wrapper discards the partial run, the tree-walker
  re-executes from the call entry with exact semantics - buffered output
  of the partial run is discarded so nothing prints twice).
- **INT64_MIN // -1 is exactly 2**63** on every backend (was a SIGFPE /
  silent wrap); INT64_MIN % -1 is 0; shifts are defined: negative counts
  raise, `1 << 100` is exact, `x >> 64+` matches Python's floor rules.
- **Binary strings (invalid UTF-8) are byte-honest**: strings are
  classified at creation - pure ASCII, valid UTF-8 (code point
  semantics) or INVALID UTF-8 (byte semantics). The gzip magic
  `len(chr(31)+chr(139)+chr(8))` is 3 (was 0/2); `len(chr(139))` is 1;
  indexing/slicing binary payloads is byte-wise O(1).
- **Named keyword arguments now beat parameter defaults**: `f(1, b=5)`
  with `def f(a, b=2)` binds b=5 (it silently used the default before).
- **`**kwargs`**: `def f(a, b=2, **kw)` collects the extra keyword
  arguments as a dict (functions with it run on the evaluator, like
  generators, so all backends agree). `-INT64_MIN` is exact too.
- **Generator if-chain bound**: the elif-chain end buffer was written
  before its bound check (ends[64] on the 65th branch); the check now
  precedes the write.
- **AOT deopt**: the native payload carries the source text; a typed
  overflow inside an AOT binary re-runs the program on the evaluator
  (byte-identical output), instead of failing.
- **Diagnostics**: SXL_OVF_TRACE=1 counts deopt firings; --jit no longer
  turns on the IR stats (use --ir-stats).

### suite
`make test` exits 0 with 88 passing targets: the full 86-test matrix,
backend agreement (evaluator/VM x3/JIT/AOT byte-identical), plus the new
kwargs and overflow suites. The speedtest matrix holds at the 1.38.0
level (httpparse 0.49s, matmul 0.26s, mandel 0.06s, wordcount 1.10s).

## [1.38.0] - 2026-12-25 (part 6 - the performance release)

### goal: the heaviest computations run smooth - measured, byte-identical

Every optimization below preserves the evaluator/VM x3/JIT/AOT
byte-parity and the full 86-test suite.

- **O(1) string indexing + immortal 1-char cache**: string reads
  (`s[i]`) used to scan the whole string TWICE per read (code point
  count + offset search) - quadratic on big text. The speedtest
  httpparse benchmark (10MB, ~15M char reads) timed out at 600s; it now
  runs in 0.48s (1250x). Pure-ASCII strings index bytes directly and
  return an immortal cached 1-char object - zero scans, zero heap
  allocations per read. Non-ASCII keeps exact Python semantics (code
  points) with a single scan; negative indexing scans from the end.
- **Memoized character facts**: len(), slices and the character cache
  share the code point count + ASCII flag computed once at string
  creation (SXL strings are immutable) - len() on a 10MB string went
  from O(n) per call to O(1).
- **Memoized dict-key hashing**: FNV-1a hashes of string keys are
  computed once per string; hot dict workloads (counters, maps) stop
  re-hashing the same keys on every lookup.
- **Identity fast path in value_equals**: comparing an object to itself
  short-circuits; hot char-scanning loops compare cached 1-char strings
  without touching memcmp.
- **Eager JIT by default**: scripts execute __top__ exactly once, so
  call-count tier-up never fired and every heavy loop ran on the
  interpreter (~10ns/op). Every function now compiles to native code at
  registration (the same machine code the AOT ships; microseconds per
  function, per-function interpreter fallback on bail). The native
  fallback was made universal: ops the emitters punt delegate to the
  interpreter's one-step executor instead of erroring (found by the
  suite: method calls in eagerly compiled functions). SXL_NO_EAGER_JIT=1
  or --no-jit restores interpreter-only.
- **Diagnostics**: SXL_OPSTATS=1 dumps the executed opcode mix;
  SXL_IRDUMP=1 dumps each function's IR.

### speedtest matrix (default `sxl run`, before -> after, all checksums identical)
- httpparse >600s (timeout) -> 0.48s   | matmul 0.95 -> 0.27 (3.5x)
- mandel 0.28 -> 0.06 (4.7x)           | wordcount 2.33 -> 1.10 (2.1x)
- hashmap 1.10 -> 0.91                 | fft 1.90 -> 1.53
- nbody 2.15 -> 1.74                   | blur 0.35 -> 0.25
- kmeans 0.48 -> 0.37                  | strbuild 0.57 -> 0.44
- jsonparse 0.17 -> 0.13               | 30M-int loop 1.55 -> 1.4
Suite: **86 PASS / 0 FAIL**; the 6-backend byte-parity matrix is green.

## [1.37.0] - 2026-12-25 (part 5 - external-audit fixes)

### audit round: every reported defect reproduced, root-caused, fixed

The external audit ran against the SHIPPED v1.34.0 binaries; its claims
were re-checked one by one against the current build. Outcome: the
headline wrong answers (STRLOOP 24->490, array sum 255, even squares,
matmul, fdiv, i64::MIN SIGFPE, f-string overflow, self-ref list, fmt
segfault, Persian len, big ints, yield, *args, super) were ALREADY
fixed on the current line - verified with value-level probes, not just
"runs without error". The remaining REAL defects, now fixed:

- **`threading` under the evaluator (ROOT CAUSE, since v1.28.0)**: the
  tree-walker's attribute-call dispatch had NO branches for
  VAL_THREAD/VAL_LOCK/VAL_CORO - only the VM runtime knew them. Any
  module that ran on the evaluator (top-level `try`, *args defs, big
  literals...) failed `thread.result()`/`lock.acquire()` with "Cannot
  call method on this value". The audit's "locked counter fails" was
  THIS, not a lock race (the lock itself is a real mutex; the locked
  counter reaches its exact total 5/5 runs). The dispatch now routes
  all three conc kinds to the shared conc-method layer.
- **Typed exceptions**: standard classes (ValueError, TypeError,
  KeyError, IndexError, ZeroDivisionError, NameError, RuntimeError,
  RecursionError, StopIteration, ArithmeticError, Exception) exist now;
  `raise ValueError("boom")` fires a typed error carrying the message;
  `except ValueError as e` matches BY TYPE (previously the first
  handler caught EVERYTHING); the evaluator and the VM agree on the
  type names (NameError for undefined vars, ZeroDivisionError for div
  by zero and i64 overflow, IndexError, StopIteration).
- **RecursionError**: deep recursion segfaulted the C stack (the
  evaluator crashed around 3000 frames). Both the evaluator and the VM
  now cap the call depth at 1500 and raise a proper RecursionError -
  same limit, same message on both paths (Python uses 1000).
- **random_bytes entropy**: the xorshift seed was a compile-time
  CONSTANT - every run produced the identical byte sequence (the audit
  was right). Now getrandom()/dev/urandom on POSIX and rand_s() on
  Windows, with the PRNG kept only as a last-resort fallback seeded
  from the OS.
- **inspect_tls honesty**: the fabricated `protocol: "TLS 1.3"` field
  is gone - the dict now carries only true facts (fail-closed, no TLS
  stack). Also fixed latent nondeterminism this exposed in
  examples/stdlib.sx (len() counts Unicode CODE POINTS - correct for
  text, meaningless for random bytes; the example now proves entropy
  with two differing draws instead).
- tests/test_v143_audit.sx; suite: **86 PASS / 0 FAIL**; the locked
  counter is exact 4000/4000 x5; the AOT backend-parity matrix is green
  (byte-identical, incl. the new entropy demo).

## [1.37.0-wip] - 2026-12-25 (part 4)

### language completion round 4: next() and send()

- **`next(g)`**: explicit one-step generator driving - resumes the fiber
  once and returns the yielded value; exhaustion surfaces as a runtime
  error (Python raises StopIteration; SXL states it in the message).
- **`g.send(v)`**: resumes with v as the value of the pending yield
  expression (Python semantics; requires one priming next()/for step).
  The accumulator pattern (`d = yield total; total += d`) works.
  Both paths share one implementation on the evaluator and the VM
  (sxl_rt_core_method + the evaluator's attr dispatch). tests/
  test_v142_next_send.sx.
- Suite: 85 PASS / 0 FAIL.

## [1.37.0-wip] - 2026-12-25 (part 3)

### language completion round 3: big integer literals

- **Big integer LITERALS**: a decimal literal that does not fit i64 no
  longer wraps silently through strtoll - the lexer emits an exact
  big-integer token (digit text in the token stream), the parser stores
  it verbatim and the evaluator produces the exact VAL_BIG. The v1.37
  part-1 limitation is closed: `1267650600228229401496703205376` in
  source is now the exact 2**100, comparisons/arithmetic against
  computed bigs agree, 40-digit literals work. Functions containing big
  literals run on the evaluator; the AOT compiler rejects them
  explicitly by policy (the 6-way backend matrix now runs its AOT leg on
  an AOT-clean file with its own eval reference). tests/
  test_v141_biglit.sx.
- Suite: 84 PASS / 0 FAIL.

## [1.37.0-wip] - 2026-12-25 (part 2)

### language completion round 2: generators (yield)

- **`yield` / generators**: calling a function whose body contains `yield`
  returns a lazy generator value. Each resume enters the body's ucontext
  fiber (shared with the coroutine runtime); `yield expr` stores the value
  and switches back to the driver fiber, so loops and call state genuinely
  suspend mid-body (Fibonacci generators, yield inside if/while, generator
  arguments all work). for-in drives it lazily through IterState; a resume
  failure surfaces as a for-loop error. Generator functions (and modules
  containing one) run on the evaluator; the IR bails explicitly.
  Known v1 limits: bare `yield` yields None, no `send()`, no generator
  expressions, `next(g)` comes with the builtin round. tests/
  test_v140_gen.sx.
- Suite: 83 PASS / 0 FAIL.

## [1.37.0-wip] - 2026-12-25

### language completion round 1: *args, super(), arbitrary-precision integers

- **`*args` (vararg parameters)**: `def f(a, *rest)` collects the extra
  positional arguments as a list - in plain functions, methods and class
  `__init__`, mixed with defaults. The IR bails to the evaluator for
  vararg functions (and for any module containing one), keeping semantics
  exact on every backend. tests/test_v137_args.sx.
- **`super().method(args)`**: lexical-class base-chain resolution - the
  method object carries its DEFINING class (tagged at class creation,
  inherited copies keep the base's tag), so an inherited method's super()
  resolves against its own class exactly like Python; super() inside
  `__init__` chains construction; chained A->B->C super calls work. The
  IR bails to the evaluator for functions calling super(). tests/
  test_v138_super.sx.
- **arbitrary-precision integers (VAL_BIG)**: integer `**` overflowing the
  i64 range now produces an exact bigint (decimal sign-magnitude) instead
  of an error - `2 ** 100` is exactly 1267650600228229401496703205376 on
  the evaluator, the VM and the JIT (`**` always lowers to the shared
  dynamic binop). Arithmetic (+ - * // % **), unary minus, equality,
  ordering and printing all work; // mirrors OP_FLOORDIV_I (truncating)
  and % mirrors OP_MOD_I (floor-corrected). Known limitation: big integer
  LITERALS in source are still i64 (build bigs arithmetically).
  tests/test_v139_bigint.sx.
- Suite: 82 PASS / 0 FAIL.

## [1.36.0-wip] - 2026-12-24

### second audit round: formatter stack overflow, DCE vs OP_SLICE, parity, fail-closed security

- **`sxl fmt` no longer crashes on any source** (the audit's segfaults on
  gzip/httpparse/kvparse/test_v131_sxp and the original report). Three
  layered fixes: (1) the parser's `peek()` past the token stream now
  returns EOF, never the last real token - a malformed stream (a failed
  lex leaves no EOF sentinel) used to make the unary-prefix branches
  re-consume one token until the stack overflowed; (2) the formatter's
  self-check refuses to parse a failed lex and surfaces the error; (3)
  string re-quoting escapes the DECODED token content (a source "\n"
  carries a real 0x0A byte - quoting it raw produced a broken literal
  with a newline inside quotes, which then failed the relex). The
  punctuation table also gained `& ^ << >> @ ! ? ::`, so fft/kmeans
  format cleanly instead of erroring on `[T_DGT]` placeholders. `make
  test` now sweeps `fmt` over every `.sx` source.
- **DCE no longer erases definitions read by OP_SLICE** - a wrong-answer
  family beyond the audit list: the use-model's slice window wrote the
  I64 bound reads over `use[0]`, erasing the OBJ operand read, so any
  top-level (or loop) slice whose only keeper was the slice itself read
  an unwritten register ("Cannot slice this value" / silent wrong data).
  The window uses now start at use[1].
- **evaluator/IR parity for slices and indexing**: the evaluator's inline
  AST_SLICE/AST_INDEX copies (byte-based) are gone - both delegate to the
  shared `sxl_rt_slice`/`sxl_rt_index` (char-based, UTF-8). This fixes
  `test_v130_comp` "output diverges (--no-vm)" and makes non-ASCII
  slicing identical on every backend. `w[::-1]` now reverses Persian
  characters, not bytes.
- **display-string recursion guard**: printing a self-referential list
  (`x.append(x)`) segfaulted; containers render `[...]` / `{...}` at
  depth 24 (Python-style elision) instead.
- **`except <Exc> as e` works**: the handler binds the error message as a
  string (`except ZeroDivisionError as e` gives e = "Division by zero").
- **`security.inspect_tls` is fail-closed**: the stub returned
  `valid=True` unconditionally; it now returns `valid=False`,
  `checked=False` and an explanatory error - this build has no TLS stack,
  and claiming validity without checking was a security lie.
- Suite: 79 PASS / 0 FAIL (test_v136_bugs.sx + the fmt sweep wired in).

## [1.35.0-wip] - 2026-12-24

### root fixes from the external audit: OSR wrong answers, f-string corruption, UTF-8 strings, honest overflow

- **OSR (on-stack replacement) disabled by default - the wrong-answer family
  root**. The mid-loop native handoff desynced the compiled register model
  from the interpreter's live frame: nested loops that append to a fresh
  inner list froze the outer loop after two iterations (`a.append(len(r))`
  produced `[4, 4]` instead of `[4, 4, 4, 4]`), which is exactly what broke
  the project's own matmul ("List index out of range") and the
  string-loop/`987654321` digit-sum shapes the audit reported. OSR is now
  opt-in (`SXL_OSR=1`); call-count promotion (whole-function native at 48
  calls) stays on. Verified: matmul now matches `--no-vm` byte-for-byte.
- **f-string parser heap corruption fixed**: the parts array was malloc'd
  with capacity 4 and never grown - any f-string with more than 4 parts
  overflowed it (`free(): invalid size`, silent exit 0). Parts now grow
  geometrically; a 10-part f-string parses and renders.
- **UTF-8 strings**: `len()` and string indexing count Unicode CODE POINTS
  like Python - `len("سلام")` is 4, `w[0]` is "س" (was 8 and a broken
  byte). Fixed in the shared `sxl_rt_index` (evaluator + VM + JIT),
  `bi_len`, the VM's OP_LEN and GET_STRCHAR. ASCII strings keep byte-fast
  paths. (Slicing on non-ASCII remains byte-based - follow-up.)
- **Integer pow is exact**: `2 ** 100` no longer rounds through double -
  integer multiply with overflow detection raises "Integer ** overflow
  (i64 range)" instead of returning a silently wrong value (bigint is the
  follow-up that lifts the limit).
- **`i64_min // -1` is an error, not a silent saturation** ("Integer
  division overflow"); `i64_min % -1` is exactly 0 (C idiv would SIGFPE).
  The VM, the JIT fallback and the evaluator agree.
- Known follow-ups from the audit (documented, not yet fixed): `sxl fmt`
  segfaults on some valid files, self-referential list print recurses,
  `except ... as e`, `super()`, `*args`, `yield`, `security.inspect_tls`
  real validation, char-based string slicing/reverse for non-ASCII.

## [1.34.0] - 2026-12-24

### root fixes for suite bugs 5/1/2/3 - zero workarounds left in the language

Four real compiler bugs the speedtest suite exposed are now fixed at the
root, and the suite sources no longer need their workarounds. Every fix is
covered by `tests/test_v134_bugs.sx`, which `make test` runs on the
evaluator, `--no-vm`, VM opt=0, VM opt=2, JIT **and** a standalone AOT
binary - all six must agree byte for byte (75 PASS / 0 FAIL).

### bug 5 (new, found while reproducing bug 2): `//=` and `**=` never lexed

- Writing `m //= 10` or `p **= 10` was a hard parse error ("Unexpected
  token '=' in expression"). The parser supported both operators since
  they were added, but the lexer's `*` and `/` branches peeked the
  CURRENT character after consuming the first operator character instead
  of the NEXT one, so `//=` came out as `//` + `=` and `**=` as `**` +
  `=`. The `=` then hit the expression parser as a stray token. Fixed by
  checking `peek2()` (the character after the second operator char);
  `+=` `-=` `*=` `/=` `%=` `//=` `**=` all lex and evaluate correctly now.

### bug 1: integer init into a typed f64 slot crashed or aliased

- `acc: f64 = 0` lowered to `UNBOX k=F64 b=<raw i64 register>` - UNBOX's
  b operand is an OBJ register, so the runtime read `ro[b]` out of bounds:
  "type error: expected number", or worse, a silent alias of a neighbouring
  slot. `emit_copy` now emits a real `I2F` for the int->f64 direction and
  `F2I` for the mirror (f64->i64 truncation), so the lowering is total and
  UNBOX never sees a raw register from this path.
- Typed-list stores (`xs[0] = v` with `xs: List[T]`) had the same family
  bug: a raw i64 value was boxed with k=F64, storing garbage floats. A
  value whose kind differs from the declared element kind now keeps its
  runtime identity through the generic boxed store (lists keep runtime
  identities everywhere - top-level lists already routed through
  SET_INDEX_DYN), and only matching-kind stores take the SET_LIST_I/F
  fast path. A boxed value still unboxes with the runtime kind check.
- Semantic contract (now uniform in every backend): a scalar annotation
  widens an int at the BIND (`acc: f64 = 0` binds 0.0), float-annotated
  parameters widen int arguments, float-annotated returns widen int
  results - the tree-walking evaluator got the same three coercions
  (annotated-bind widen in AST_ASSIGN, param-kind widen at the call
  boundary, return-kind widen at the return boundary). Plain re-stores
  and list content keep runtime identities everywhere.

### bug 2: `%` mixed with `//` froze the accumulator (JIT/AOT dirty-register sync)

- The JIT's div/mod fast paths (`%`, `//`, int `/`) checked the divisor
  and forked to the interpreter on zero. The fork's register sync ran ONLY
  on the cold path while clearing the compile-time dirty flags for BOTH
  paths - the hot path kept executing with stale memory while the model
  believed memory was authoritative. The first reload of a dirty cached
  register then read the pre-loop value: `total += m % 10; m = m // 10`
  froze `total` at 0 from the second call on (after tier-up), and the AOT
  froze it from the first call. The flush now runs before the divisor
  test, on both paths, which also makes the raw operand loads below it
  safe for dirty-cached operands.
- This was the root of bug 3 as well: list-append growth and boxed
  big-int arithmetic in the same loop as scalar updates hit the same
  stale-memory reload. The masked-LCG shapes now agree with the evaluator
  on every call, and the suite sources' `nxt()` workarounds can be lifted
  later.

### hw: assembly-class bare-metal hardware access (Linux x86-64)

- Ten new global builtins put assembly-grade hardware reach one call away,
  each failing gracefully with a runtime error that names the missing
  capability (root/permissions) instead of crashing:
  `hw_cpu_name()` (CPUID brand string), `hw_cpuid(leaf, subleaf)` (raw
  eax/ebx/ecx/edx dump), `hw_rdtsc()` (the cycle counter - precise
  in-process timing), `hw_meminfo()`, `hw_pci_list()` (full
  /sys/bus/pci/devices scan: slot, vendor, device, class),
  `hw_msr(addr)` (MSR read via /dev/cpu/0/msr), `hw_ioport_read(port)` /
  `hw_ioport_write(port, value)` (ioperm + inb/outb),
  `hw_phys_read(addr, size)` (mmap /dev/mem, hex dump, 4 KB cap) and
  `hw_info()` (one-call composition). Covered by
  `tests/test_v134_hw.sx` (CPU name, TSC monotonicity, CPUID leaf 1,
  meminfo, PCI tree, info composition).
- This is the first slice of the UEFI/firmware roadmap: the same
  freestanding AOT + inline-asm direction will grow `hw` UEFI-boot
  targets next.

### lightweight build: Rust-class footprint (Rust-like lightweight)

- The default build now compiles with `-ffunction-sections -fdata-sections`
  and links with `-Wl,--gc-sections`: the linker drops every unreferenced
  function/data section. Measured on this environment:
  `sxl` 562,592 -> 528,096 bytes, `sxlrt` 472,624 -> 454,112, and an AOT
  built hello-world program 473,379 -> 454,867 bytes (the program embeds
  the runtime template, so every `sxl build` output shrinks with it).
  Zero semantic change - the full suite passes (75 PASS / 0 FAIL) and the
  speedtest matrix was re-run on this exact binary.
- Measured footprint of the shipped artifacts (reference points: a
  stripped Rust hello release binary is ~300-350 KB, C hello ~750 KB,
  CPython interpreter startup ~10 MB RSS): interpreter startup ~2 ms and
  ~8.6 MB RSS for the whole compiler+runtime, an AOT program ~1 ms and
  ~5.4 MB RSS with the runtime embedded, AOT kernels from 245 code bytes.

### verification

- `tests/test_v134_bugs.sx`: lexer ops, typed-slot binds, typed-list
  stores, annotated param/return boundaries, the digit-extraction loop
  across repeated calls, and both allocation-heavy loop shapes.
- `make test`: 75 PASS / 0 FAIL (was 73 + the new block).
- The four-way byte-diff matrix (evaluator / no-vm / opt0 / opt2 / JIT)
  plus a standalone `sxl build` binary all agree on the new file.

## [1.33.0] - 2026-12-24

### speedtest suite + stdlib/network fix

### speedtest: a 34-benchmark cross-language speed suite (the new perf contract)

- **`benchmarks/speedtest/`** - 34 real workloads (compute, counting,
  analysis, memory/data structures, text/codecs, networking) each
  implemented byte-for-byte identically in SXL, C, C++, Rust (std-only),
  CPython and - for the 14 hottest kernels - hand-written x86-64 System V
  assembly. Every program prints a deterministic `CHECKSUM`; the runner
  (`run.py`) verifies cross-language agreement before trusting any timing.
  `make_report.py` regenerates `speedtest.md` at the repo root from
  `results.csv`. Policy: **every future compiler/runtime change re-runs
  the matrix and commits a fresh `speedtest.md`** - the report is
  generated, never hand-edited.
- Timing is external wall-clock (best of 3), no `-ffast-math`, no
  `-march=native`, so float checksums are bit-identical across languages.

### network.get: honor an explicit :port in the URL

- `network.get("http://127.0.0.1:8975/bench")` used to resolve the string
  `"127.0.0.1:8975"` as a hostname with the port hardcoded to 80, so any
  non-80 URL failed with "DNS resolution failed". The port is now parsed
  out of the host component and honored in `connect()`.

### compiler bugs found BY the suite (documented; workarounds in the SXL sources; **ALL ROOT-FIXED in 1.34.0 - see the 1.34.0 section below. 75 PASS / 0 FAIL, five-backend byte agreement (evaluator/no-vm/VM opt0/opt2/JIT) plus the standalone AOT binary.**)

1. **Integer init into a typed f64 slot** (`acc: f64 = 0`): either a
   "type error: expected number" or, worse, a silently aliased slot value.
   Initializing with `0.0` behaves correctly.
2. **`%` mixed with `//` on one variable inside a `while` loop** (e.g.
   digit extraction `total += m % 10; m //= 10`): from the 4th iteration
   on, the accumulator stops receiving updates. `int(m / 10)` avoids it.
3. **Live scalars clobbered at allocation points**: a loop whose body both
   updates scalar locals and allocates (list append growth, boxed big-int
   arithmetic) freezes those scalars - `state` in the masked-LCG loops
   stops advancing the first time the consumer list grows. Routing the
   update through a helper function (`state = nxt(state)`) keeps the value
   alive; the suite's SXL sources use that shape.
4. **A range-variable used in float division inside an append loop**
   (`xs.append(i / 1024.0)`) yields zeros; multiplication by the exact
   power-of-two reciprocal - or routing through a helper function - is
   correct. The same variable in float MULTIPLICATION is fine.

## [1.32.0] - 2026-12-24

### developer tools: sxl fmt (real formatter), sxl doc, sxl dbg

- **`sxl fmt [-w] file.sx`** - a real formatter: token-based reflow that
  never touches token text (strings/f-strings/numbers verbatim) but
  rebuilds layout - one statement per line, 4-space indent levels from
  the INDENT/DEDENT stream, canonical operator/keyword/call spacing
  (`def add(a, b):`, `x = a + b`, `xs[0]`, `self.x`). Every formatted
  result is re-parsed before it is written (loud failure, never corrupt
  a file); `-w` writes in place. Three formatter bugs were caught by the
  self-check: identifier text is not NUL-terminated in the source (emit
  with explicit lengths or a name followed by `(` leaks the whole file),
  the EOF token must never be emitted, and keyword-vs-punctuation text
  resolution order matters.
- **`sxl doc file.sx`** - markdown API reference: functions (type
  parameters, annotated params, return types, async flag), classes with
  bases and methods, enums with constructors and fields, traits with
  required/default markers.
- **`sxl dbg [-b line] file.sx`** - a real debugger: statement-level
  breakpoints (b/d), single stepping (n), continue (c), and expression
  evaluation in the LIVE scope at the stop point (p <expr>); quit (q)
  aborts with a clear runtime error.
- Matrix: fmt round-trip (formatted output re-parses AND still runs),
  doc reference generation, dbg breakpoint/print e2e - all in `make
  test`.

## [1.31.0] - 2026-12-23

### generics (declared type parameters, enforced annotations) + SXP package manager

**Generics**
- `def first[T](xs: List[T]) -> T:` - declared type parameters with
  annotations ENFORCED at call boundaries: `T` binds to the first checked
  value's type name and every later use must conform (mixed
  `[1, "x", 2]` fails loudly and catchably), `List[T]`/`Set[T]` check
  every element, `Dict[K, V]` checks keys and values separately,
  `Tuple[A, B]` checks arity and slots, `any` accepts anything, concrete
  names (int/float/string/bool) check kinds, and enum constructor names
  check the tag. Multiple parameters stay independent.
- Enforcement happens on BOTH call paths (the evaluator and the VM's
  dynamic-call fallback) and functions declaring type parameters bail IR
  lowering so no native path can skip the checks.
- 15 assertions in tests/test_v131_gen.sx with backend agreement across
  evaluator/VM x3/JIT.

**SXP - the package manager**
- `sxl sxp init|install|list`: packages live in a registry directory
  (SXP_REGISTRY env or ~/.sxp/registry) as <name>/sxp.toml +
  <name>/<name>.sx; install copies packages AND their transitive
  dependencies into ./sxl_modules/ and records resolved versions back
  into the manifest's [dependencies].
- The foundation `import` needed: filesystem module resolution - after
  the builtin table misses, `import X` walks up from the cwd to
  sxl_modules/X.sx or sxl_modules/X/__init__.sx, evaluates the file in
  its own globals (builtins registered, __name__ set), caches it per
  process, and errors loudly when nothing matches.
- Module lifecycle fixes uncovered by real e2e runs: the lexer's tokens
  point into the source (kept alive through parse), the module's AST
  arena must outlive its function values (parse result now lives in the
  module cache), the globals scope is retained past env_free, fs-imported
  modules stay on the tree-walker (their IrFuncs are built outside the
  VM registry lifetime), and the VM's module-method dispatch accepts ANY
  callable member, not just C builtins. fs.write now creates missing
  parent directories.
- Makefile e2e: init/install/transitive-dep/list against a throwaway
  registry. Matrix 67 PASS / 0 FAIL.

## [1.30.0] - 2026-12-23

### compression module: hand-rolled DEFLATE + gzip (zero dependencies)

- **`import compression`** with `gzip(data)` / `gunzip(bytes)` /
  `deflate(data)` / `inflate(bytes)` / `crc32(bytes)` - byte buffers are
  SXL strings (binary-safe: NUL bytes round-trip).
- The compressor is a greedy LZ77 (32 KiB window, hash chains over
  3-byte prefixes) emitting fixed-Huffman blocks; the decompressor is a
  FULL inflate (stored / fixed / dynamic blocks), so real gzip files
  decode correctly.
- **Cross-validated both ways against the system zlib**: `gunzip` decodes
  files produced by the gzip CLI, and zlib.decompress accepts SXL's
  deflate output byte-for-byte. Two spec bugs were caught by exactly
  this cross-check and fixed: Huffman codes (literal/length AND the
  5-bit distance code) must be written bit-reversed (MSB-first per
  code, LSB-first per stream), which hand-rolled encoders get wrong
  silently.
- gzip container: RFC 1952 header with MTIME=0 (deterministic output),
  CRC32 + ISIZE trailer validated on decode - corrupt input raises a
  catchable runtime error.
- Matrix: 65 PASS / 0 FAIL incl. tests/test_v130_comp.sx (17 assertions)
  with backend agreement across evaluator/VM x3/JIT; the codec ships in
  sxlrt, so AOT binaries have it too.
- Recorded follow-up: zip archive support (store + deflate entries).

## [1.29.0] - 2026-12-23

### ADTs: user-defined enums + match/case + traits (the second language gap, closed)

- **`enum Name: Ctor(fields), Bare, ...`** - tagged constructors as real
  values. Calling a constructor binds fields positionally; the enum name
  becomes a module-like namespace (`Option.Some(3)`); no-field tags are
  singleton constructor values. `type(Some(1))` reports the tag, `str`
  prints `Some(42)` / `Nothing`, and equality is STRUCTURAL (same
  constructor + equal fields), so `Some(1) == Some(1)` is true.
- **`match`/`case`** with alternation (`case A | B:`), guards
  (`case C(r) if r > 2:`), literal patterns, captures, wildcard `_`,
  sequence patterns (`[a, b]` matching lists and tuples), constructor
  patterns with NESTED sub-patterns (`Some(Some(n))`), and bare tag
  patterns. The subject is evaluated exactly once (pinned by a test);
  captures bind in the enclosing scope and a failed guard rolls its
  captures back. A name that resolves to an enum constructor is a TAG
  pattern and never captures; a non-enum subject simply fails a
  constructor pattern (no spurious error).
- **`trait`** declarations: `def m(self)` with no body is abstract
  (required), a body is a default implementation. `class X(Trait)` copies
  only the trait's concrete defaults, must implement every required
  method (loud error naming the class, method and trait - pinned by
  tests/test_v129_adt_err.sx raising with exit 3), and gets marked so
  `isinstance(x, Trait)` reports conformance.
- **Soft keywords, deliberately**: match/enum/trait stay plain names in
  the lexer and only introduce their statement forms at statement start
  with unambiguous lookahead - existing code using `re.match(...)`,
  `m.match` or variables named `enum` keeps working (test_v120.sx covers
  `re.match` in the matrix).
- **Honest boundaries**: match/enum/trait bail IR lowering with a clear
  message - modules using them run on the evaluator while their sync
  functions keep full VM/JIT speed; `sxl build` and the native-mode C
  emitter reject the new statement kinds loudly; backend agreement
  (evaluator/VM x3/JIT) is asserted in the matrix for the new test file.
- **Build hygiene**: builtins.inc and sxl_conc_rt.h are now in the
  Makefile's header dependencies (editing builtins.inc used to leave
  stale binaries because only eval.c's recompile was triggered).
- Matrix: 60 PASS / 0 FAIL including tests/test_v129_adt.sx (31
  assertions) and the trait error contract. Recorded follow-up:
  struct-style product types with named-field patterns, `async for` /
  `async with`, trait inheritance (union of requireds).

## [1.28.0] - 2026-12-23

### Concurrency: real async/await on fibers + a threading module (the language's biggest open gap, closed)

- **`async def` / `await` are real now.** `async def` parsed since v1.0 but
  bodies ran synchronously and bare `await` was a Syntax Error; now calling
  an async function creates a coroutine object and `await` suspends the
  caller on a stackful fiber until the child completes. `asyncio.run(coro)`
  drives an event loop (FIFO ready queue + deadline wheel), `asyncio.sleep`
  starts its timer at the await (Python semantics; `sleep(0)` is a yield),
  `asyncio.gather` completes when all children finish and returns results
  in argument order, and `asyncio.spawn`/`Task` schedules fire-and-forget
  tasks. Fibers: ucontext on POSIX, Win32 fibers on Windows - 1 MB stacks,
  created lazily on first schedule, destroyed as soon as the body finishes.
- **`threading` with real OS threads under a GIL.** `spawn(fn, *args)`
  (alias `start_new_thread`) runs the function on a pthread/Win32 thread;
  the interpreter holds one process-wide recursive lock while running SXL
  code and releases it at blocking points (`time.sleep`, `join`, `lock
  .acquire`, subprocess `pclose`, the network GET round-trip, event-loop
  idle), so I/O-bound threads overlap while CPU-bound code stays
  serialized and memory-safe - the CPython model. Lock objects
  (`acquire/release/locked`, non-blocking `acquire(False)`), `join(timeout)`,
  `result()` (re-raises a thread error at the join site), `is_alive`,
  `active_count`, `yield_now`. Threads still running at program end are
  joined before the globals scope dies (non-daemon semantics).
- **Semantics details that are pinned by tests** (tests/test_v128_async.sx,
  9 assertions; tests/test_v128_threading.sx, 8 assertions; both in the
  matrix with a backend-agreement block for the async file): gather
  results in argument order even when completion order differs; awaited
  errors re-raise at the await site and are catchable with try/except;
  awaiting a finished coroutine returns its stored result; awaiting a
  never-awaited coroutine fails it with "coroutine was never awaited";
  an await cycle fails the loop with "event loop stalled" instead of
  hanging; two 50 ms sleeps on two threads overlap (wall-clock assertion).
- **Compilation boundaries stay honest.** Async functions bail IR lowering
  (the check already existed in sxl_ir_build_func_caps; AST_AWAIT now bails
  with a clear message) so the VM/JIT never see them - sync code keeps its
  full native speed. `sxl build` with an async function fails loudly
  ("not IR-lowerable"), and the legacy native-mode C emitter now rejects
  async defs explicitly instead of emitting them as plain functions. AOT
  binaries DO run threads: the sxlrt template carries the concurrency
  runtime, and an AOT-compiled 4-thread locked counter produced 400.
- **`--arena` is force-disabled for runs that use threads or coroutines**
  (a fiber can suspend inside a scratch-arena scope, which one process-wide
  arena cannot represent) with a stderr notice.
- **Refcounting/lifetime design for the new value kinds** (VAL_THREAD,
  VAL_LOCK, VAL_CORO): the loop registry owns one reference per
  participating coroutine so a queued/suspended coro cannot be freed out
  from under the scheduler; thread records are reaped either by the handle
  value's release or by the exit-time join, whichever comes last (an
  `obj_alive` flag prevents the double free); zombie fibers are destroyed
  by the scheduler right after the body finishes.
- **Windows/Linux parity**: both platforms compile from the same sources -
  the platform layer (sxl_conc_rt.c) is ucontext/pthread vs Win32
  fibers/CRITICAL_SECTION/CreateThread, nothing else differs; the matrix
  runs 56 PASS / 0 FAIL with the two new files included.
- Recorded follow-up: `async for` / `async with`, thread-safe network
  timeouts, and per-task timeouts are the natural next concurrency steps;
  the error-location parity debt from v1.24.0 is unchanged.

## [1.27.0] - 2026-12-23

### Windows port: sxl.exe + a registered installer (PATH, App Paths, Uninstall, .sx association)

- **sxl.exe** - the full compiler (evaluator + VM + JIT) cross-built for
  x86-64 Windows with llvm-mingw. One shim (compiler/core/win_compat.h)
  routes mmap/mprotect/munmap/sysconf to VirtualAlloc/VirtualProtect and
  resolves the two /proc/self/exe sites through GetModuleFileName; the
  evaluator, VM, value runtime and CLI are plain C and were already
  ws2_32-aware (the network module). PE32+ console, imports only system
  DLLs (UCRT api-ms-win-crt-*, WS2_32, KERNEL32, USER32) - nothing to
  redistribute on Windows 10/11. `sxl build` (AOT) reports "not
  supported in this Windows build yet": it emits Linux ELF binaries and
  stays a Linux-only feature for now.
- **SXL-1.27.0-win64-setup.exe** (NSIS 3.10, x86-unicode, silent /S
  supported): per-user install to %LOCALAPPDATA%\Programs\SXL, no
  elevation. Registers everything the way Python does:
  - PATH: the install dir is appended to the user PATH
    (HKCU\Environment) with a WM_SETTINGCHANGE broadcast, so `sxl` runs
    from ANY console - no cd-ing into the install folder;
  - App Paths (HKCU ...\App Paths\sxl.exe) for Start/Run `sxl`;
  - an Uninstall entry (HKCU ...\Uninstall\SXL) with version, publisher
    and estimated size, backed by a working uninstaller;
  - PEP-514-style discovery (HKCU Software\SXL\SXLCore\1.27 with
    InstallPath + ExecutablePath) so other tools can locate the install
    the way they locate PythonCore;
  - the .sx file association (SXL.Script, open-with command);
  - a full uninstall: registry keys removed, the PATH entry stripped,
    files deleted.
- **Code signing (Authenticode)**: sxl.exe (before packing) and the
  setup are signed with osslsigncode 2.9 over a SHA-256 digest. The
  certificate is SELF-SIGNED (CN=SXL Project) - structurally valid
  Authenticode, verifiable with `osslsigncode verify`; SmartScreen will
  still warn until a CA-issued code-signing certificate is used.
  Purchasing one is recorded follow-up.
- **Verification scope (honest)**: PE header/import/section checks
  (pefile + mingw objdump), the NSIS build itself, and
  `osslsigncode verify` on both binaries. A runtime smoke under
  portable wine was attempted but this sandbox's seccomp profile blocks
  wine's syscalls - first real-Windows execution stays follow-up.
  The Linux build is untouched: matrix 56 PASS / 0 FAIL.

## [1.26.0] - 2026-12-23

### Fix: the native cold path no longer swallows runtime errors (the silent-exit-0 bug)

- **sxl_jit_op had no OP_GET_LIST_IC / OP_LIST_HDR cases.** The native
  GET_LIST_IC fast path (v1.23.0 typed-list read hoisting) escapes its
  error shapes - null flat, negative after fixup, out-of-bounds - through
  emit_op_helper -> sxl_jit_op, which fell through to `default: return -1`
  WITHOUT setting *ok. The raise silently vanished: exit 0, no diagnostic,
  the loop continuing on stale register values. Top-level loops, OSR-entered
  loops and in-function calls were all affected; the four-backend error
  parity harness written for the v1.25.0 vector work caught it.
- The two cases now mirror vm.c's implementations byte for byte (same
  diagnostics, same null-flat container fallback, same negative-index
  fixup), and the default case is hardened: an op reaching the helper
  without a matching case fails LOUDLY ("unhandled IR op %d in native
  fallback") instead of vanishing.
- Result: tests/test_v125_over.sx (bound > length) and test_v125_empty.sx
  (empty list) now RAISE with exit 3 on evaluator, VM x3, JIT and the AOT
  binary - previously VM/opt2/JIT/AOT silently exited 0 and opt0 raised
  with a divergent location. The in-function case prints "before" and
  raises the same diagnostic on every backend (the old "type error:
  expected integer" conversion at the print boundary is gone).
- tests/test_v125_over.sx / test_v125_empty.sx join the matrix with
  raise-on-every-backend assertions (VM x4/JIT/AOT), the test_v190_zero
  pattern. Matrix 56 PASS / 0 FAIL.
- Recorded follow-up (v1.24.0 debt, unchanged): the error LOCATION and
  message TEXT still differ across backends (evaluator reports the AST
  node's file:line:col - 10:15; the VM/JIT report the caller's loc - 1:1 -
  and embed ", line %d" in the message text). Full parity needs the AST
  column plumbed into IrInstr and the message texts unified; the raise +
  exit code are the contract this release pins. loop_sum/OSR and the
  v1.25.0 vector pre-loop are unaffected (same 1.8x vector-sum
  throughput, byte-identical outputs).

## [1.25.0] - 2026-12-22

### Phase C/D: true-SIMD list reduction (paddq) on the dual-acc shape

- **Vector pre-loop in the shared JIT/AOT backend**: when the emitter
  reaches a loop header whose body has the exact dual-accumulator shape
  pass_list_reduce emits, it prepends a native vector loop - one movdqu
  (both elements) + one paddq (both lanes) per iteration instead of two
  full GET_LIST_IC chains - and falls back to the scalar body for every
  unusual condition (null flat, negative idx, idx >= min(cnt-1, lim, 2^62)
  so an over-length bound still raises from the scalar body's own
  GET_LIST_IC at the exact element). The scalar header re-evaluates
  idx < lim after the handoff, so exit idx, tail and any error line match
  the pure scalar run instruction for instruction. VM/AOT run the same IR
  unchanged; AOT picks the vector pre-loop up through the shared encoder
  with no relocations (pc-relative jumps, frame-relative loads only).
- **Bring-up found and fixed three real backend bugs**, each caught by the
  byte-identity harness or the runtime lane probe (SXL_VEC_DEBUG writes
  the lanes into the list's flat mirror so the program's own output
  reveals them):
  1. hand-encoded R10/R11 ModRM bytes without REX.R/REX.B decoded as
     rbx/rdx (the vloop compare became `cmp r9, rbx` and corrupted the
     caller-saved pool) - every SSE helper now sets the REX bits its
     fields need, and the rel8 conditional jumps became rel32 because the
     abs-patch fixup assumes a 4-byte displacement;
  2. punpcklqdq was emitted with opcode 0F 62 (PUNPCKLDQ, dword
     interleave) instead of 0F 6C - the high lane was silently destroyed
     (objdump even labels the wrong-opcode bytes "punpckldq");
  3. this platform mis-executes `movq r64, xmm` / `punpckhqdq` from
     JIT/AOT pages (a lane came back as the wrong quad - rdx's form read
     the HIGH quad, legacy AND VEX encodings both affected), so the lane
     extraction no longer uses them: the .sync stores xmm0 to a stack
     scratch (movdqu store, the same discipline as the f64 path's
     st_f64) and reloads both lanes with plain GPR loads.
- **Every new encoding is byte-tested** in tests/encoding_test.c
  (vec_movq_to_xmm 66 48 0F 6E, vec_punpcklqdq 66 0F 6C,
  vec_movdqu_load F3 0F 6F SIB+disp32, vec_paddq 66 0F D4) per the
  v1.13.0 rule that every new instruction encoding gets an exact-bytes
  unit test.
- **tests/test_v125.sx** (new in the matrix): 12 reduce-shape variants -
  even/odd counts, bound < count, empty list, negative elements, i64
  overflow wrap, negative start index (vector entry guard -> scalar
  fixup), break/continue (shape rejected -> pure scalar), two loops in
  one function, += form - all byte-identical across evaluator, VM x3,
  JIT and the AOT binary, and against the v1.24.0 scalar JIT build.
  Known pre-existing v1.24.0 debt, confirmed on the baseline binary and
  recorded as follow-up: top-level runtime-error LOCATIONS and exit
  codes still diverge across backends (evaluator 10:15/exit 3 vs VM 1:1/
  exit 0), so error-path tests stay out of the matrix until that plumbing
  is unified.
- Numbers: isolated vector-sum throughput (20x 1M-element int-list sums,
  JIT) 0.054s -> 0.031s median (1.78x); mixed workload (3M append + 3M
  sum) 1.12x; loop_sum (no list reads) unchanged at 1.00x. Matrix PASS
  throughout, including SXL_NO_REGALLOC.

## [1.24.0] - 2026-12-22

### Phase D: 2x-unrolled dual-accumulator list reduction

- **pass_list_reduce**: recognizes the canonical sum-reduction shape
  pass_list_hoist + copyprop produce ([MOV tmp<-idx][GET_LIST_IC e]
  [ADD acc][ADD idx+1]) and rewrites it to two lanes per iteration with
  independent accumulators - the vectorization-prepare transform, using
  only existing IR ops (the VM, JIT and AOT run it with no backend
  changes). The pre-header gains the lane accumulators, the stride-2
  constant and the narrowed bound (lim = bound - 1); the tail at the old
  exit adds the odd-count element; the combine folds the lanes into s.
- Two correctness bugs caught during bring-up: the lane-2 read must use
  idx+1 BEFORE the stride bump (the first attempt read idx+3, skipping
  every other element and walking OOB), and the tail's JMPIFNOT offset
  must skip exactly the tail add.
- mb2 0.44s median (was 0.65 hoist-only); matmul 4.27-4.53s (was
  5.89-6.01).

### Phase D: on-stack replacement + lazy tiering (the v1.13.0 follow-up)

- **Lazy tiering**: registration no longer compiles eagerly; sxl_vm_call
  pumps hot_calls per call and compiles at the threshold. Short scripts
  never pay the compile (SXL_EAGER_JIT=1 restores the old behavior).
- **OSR**: vm_step's back-edge weight pumps the same counter; at the
  threshold a running interpreted frame compiles the function, fills
  frame->osr_target with (jit_entry + pom[header]) and calls the OSR
  stub - the main entry's prologue verbatim followed by a jump to the
  runtime-provided target (no absolute addresses in the stub; AOT
  emission unaffected). Entering at the header is safe because the
  header is a JOIN: the join-unassign discipline guarantees the entered
  code reloads every value it needs from the frame, and the frame's
  ri/rf/ro ARE the interpreter's live register files.
- loop_sum (100M iterations inside one call): lazy+OSR 0.287-0.290s vs
  eager 0.288-0.316s - full native speed after ~6 interpreted
  iterations. The 6.4x penalty that forced the v1.13.0 revert is gone.

### JIT: redundant sync reload removed

- ra_sync_at_fork emitted store-then-reload of the same slot into the
  same register; the reload re-read what was just written. A byte-level
  scan of emitted code confirmed zero adjacent store->load pairs remain
  (the classic peephole scan was evaluated and skipped - nothing left
  to match).

Matrix: 53 PASS byte-identical throughout.

## [1.23.0] - 2026-12-19

### Interpreter: module statements on the register VM

- **The run path finally uses __top__**: sxl_ir_build_top existed only
  on the build (AOT) path; 'sxl run' kept every module statement on the
  AST evaluator, so the v1.18.0 typed-module-scalar work (annotation
  when present, else infer from the value, merge_kind toward OBJ on
  disagreement - the per-assignment purity scan) never reached the
  interpreter's top level. sxl_eval_program now binds module defs in
  the globals scope exactly as the evaluator does, builds __top__ (any
  bail falls through to the evaluator unchanged) and runs it via
  sxl_vm_call. A VM runtime error surfaces through the same g_err tail
  and is never retried. Top-level 20M-iteration int loop: 11.99s ->
  0.057s (~210x); with --jit the whole module is native.

### Optimizer: register allocator join-unassign + copy-propagation

- **RA join-unassign (linear-compile-correct)**: the allocator map must
  not carry a slot assignment across an edge created before the
  assignment existed. Three drop points, each dropping slots whose
  generation stamp is newer than the region boundary: real IR forks
  (sibling arms), every jump-target entry (the exit edge), and every
  back-edge (the header's second arrival). fork_gen stamps every fresh
  assignment; region_gen advances only at joins; pre-header hoisting
  keeps its registers.
- **Accumulator copy-propagation re-landed**: `t2 = t + k; t = t2` is
  retargeted and the MOV dropped when the ALU result has exactly one
  use and the MOV is not a jump target - one less store+load pair per
  iteration in every hot loop. (The v1.22.0 attempt was reverted; this
  is the same pass on top of the join-unassign it needed.)

### Phase D: typed-list read hoisting

- **LIST_HDR + GET_LIST_IC**: pass_list_hoist decomposes the
  per-access container chain of GET_LIST_I inside a loop region -
  LIST_HDR performs the kind check and extracts (object, count, flat)
  once at the pre-header; GET_LIST_IC reads through the hoisted header.
  Per-access chain: kind branch + object load + object-dereferenced
  neg/bounds (6 loads) -> idx + count + flat + element (4 loads). A
  loop is rewritten only when its region has no list mutator and the
  container register has no writer inside it; GET_LIST_IC falls back
  through the container when flat is NULL. All three backends run the
  new ops.
- **infer_expr(AST_INDEX) fix**: the elem-kind lookup was gated on the
  container's own kind being scalar - a list VALUE is RK_OBJ, so every
  a[k] on an annotated List[i64] inferred OBJ and demoted accumulators
  to BOX + BIN_DYN. The elem kind comes from the container's
  annotation.
- **JIT pre-kill flush**: the hdr sits at the pre-header where
  LICM-hoisted LDCs are still dirty - killing scratch without storing
  lost the hoisted counter constant and spun the first hoisted loop
  forever (caught by the matrix as a hang).
- matmul 6.23 -> 5.89-6.01s (~5%).

### bool-kind coverage

- **tests/test_v123.sx**: the bool-format class pushed through every
  boundary the ternary fix and the top-VM path can reach (ternaries,
  module-scope containers, f-strings, call staging, reassignment
  flips). It caught a real divergence on its first run.
- **'-> bool' retmap fix**: the return-type map classified bool as
  RK_I64, so print(flag(a < b)) printed 1 where the evaluator prints
  True. The v1.14.0 rule (bools stay boxed) applies to return types;
  bool returns are now RK_OBJ.

Matrix: 53 PASS byte-identical (two new checks: the v123 backend
agreement and its AOT check).

## [1.22.0] - 2026-12-18

### Optimizer / JIT codegen (post-1.21.0 work)

- **LICM barren-region fix**: pass_licm returned when the first
  back-edge's region had nothing to hoist, so every loop after a barren
  one (the append/setup loops that precede the compute loop in
  virtually every benchmark) never got LICM at all. Barren
  (header,back) pairs are now marked and the scan moves on to the next
  back-edge; hoisted pairs stay re-analyzable for cascading.
- **Conditional dst preload in emit_iarith**: preloading a freshly
  assigned register slot loaded the STALE dst value for every
  non-accumulator form (the op fully overwrites the dst first) - one
  dead load per ALU op in every loop. Preload now only fires when the
  dst IS an operand (a==b, or a==c for commutative ops).
- **Accumulator copy-propagation: implemented and reverted**. The
  51-test matrix caught it: retargeting `t2 = t + k; t = t2` produces
  cross-branch accumulator uses the register allocator's linear
  slot-lifetime model cannot verify - a slot assigned inside an
  untaken branch holds garbage at a later accumulator use in a sibling
  branch (fcmps returned a heap pointer from the a==b path; confirmed
  in the disassembly: 'add rbx, mem' trusted RBX from a branch that
  never ran). Re-enabling needs join-point slot unassignment in the RA,
  recorded as follow-up work.
- Numbers: mb1 micro-loop 0.463 -> 0.442s median; matmul/mb3 within
  run-to-run noise. Matrix 51 PASS, byte-identical outputs across
  evaluator/VM x3/JIT/AOT.

## [1.21.0] - 2026-12-16

### Compiler backend / JIT (post-1.20.0 work)

- **Ternary bool formatting fixed**: `expr_is_bool` did not know
  AST_TERNARY, so `x = (a > b) if c else False` left the slot unflagged
  and printed 1/0 on every backend that runs the IR (in def bodies).
  The plain slot-assignment path (emit_assign_to -> emit_copy) and the
  ternary's own branch boxes now carry the bool-format flag too - the
  assignment box was the root cause of the AOT divergence this class
  of bugs kept resurfacing from. The evaluator/VM/JIT/AOT matrix is
  uniform again.
- **sxlrt AOT template refreshed** after the ternary fix (the template
  embeds the builder; a stale template would ship the old behavior in
  every 'sxl build' output).
- **Phase D: ro reads through R13** - the frame buffer is
  ri|rf|ro contiguous (sxl_vm_call is its only constructor) and the
  prologue's R13 holds its base, so every ro access addresses
  [r13 + K + off] with K = (n_i64 + n_f64)*8 known at compile time.
  All 16 ro accesses in jit.c read through R13 (ro_disp helper); the
  five per-op `mov r10, [r12+ro]` loads are deleted. No allocator
  change. The dependent-load chain per typed list read drops from 6
  to 4 loads. matmul 512 (JIT run): 6.56s -> 6.02s mean over 3 runs
  (~8%); loop_sum/fib unchanged. Matrix: 51 PASS, byte-identical
  outputs across evaluator/VM x3/JIT/AOT.

## [1.20.0] - 2026-12-16

### Compiler backend / runtime (post-1.19.0 work)

- **Bool formatting through the typed IR**: the IR types comparisons as
  i64 (bools ARE ints in arithmetic), but print/str formatting now
  reproduces the evaluator's True/False on every backend. Formatting-
  boundary BOXes flag themselves (imm=1) when the source expression is
  bool-shaped; vm.c builds the REAL bool (the OP_IN_OP precedent from
  v1.14) and the AOT routes these cold sites through the interpreter
  step. tests/test_v119.sx pins the whole matrix.
- **Flat i64 mirror for int-only lists**: the list object carries a
  mirror (non-NULL iff every element is VAL_INT/VAL_BOOL); the typed
  index read (VM + the JIT's native GET_LIST_I) takes a null-check plus
  a direct load. The boxed array stays the source of truth; append/set
  maintain it, insert/remove/reverse/sort and non-int appends kill it.
  Halves the cache lines per int row; the matmul-class latency win
  needs JIT loop-invariant hoisting / SIMD reduction (next).
- **Makefile: header dependencies** - $(HDRS) was undefined, so editing
  compiler/common.h never triggered a rebuild and a version bump
  shipped stale binaries. Both binaries now depend on the shared
  headers.
- **sxlrt AOT template refreshed**: the template binary committed with
  1.19.0 release prep was linked from pre-bool-fix sources, so every
  'sxl build' output printed 1/0 where the evaluator, VM and JIT print
  True/False (the AOT runs the app by copying this template and
  appending the payload). Rebuilt from current sources
  (344736 -> 348872 bytes); the template rule now depends on the
  shared headers so the stale-binary class cannot recur silently.

## [1.19.0] - 2026-12-16

Everything in [1.18.0] plus the post-release work: the v1.18.0 assets were
cut at the release-prep commit, and the changes below landed after that
cut - they ship here.

### Compiler backend

- **Unannotated top-level scalars type too**: the observer-gated
  typed-slot path no longer requires an explicit annotation - `state = 0`
  at module scope infers the value kind at collect time (i64 from int
  literals and pure arithmetic on them, f64 likewise) and pins the same
  typed register slot an annotated assignment takes. Uninferable values
  (containers, objects) keep the exact v1.13.0 globals routing. A
  top-level unannotated loop now runs on registers.
- **DCE fix: attribute receivers** - `ir_uses` marked the OP_GET_ATTR
  DESTINATION register (a) instead of the receiver (b), so the MOV/BOX
  feeding a receiver held in a named slot looked dead and was deleted:
  every attribute read on an object local (`result.sha256`) then saw an
  uninitialized register. Found while typing unannotated top-level code;
  the two ship together.

### AOT

- **The entry is always `__top__`**: the image writer picked `main` as
  the binary entry whenever the program defined one, on the assumption
  that "its own top-level is then empty" - false ever since module
  imports, classes and typed top-level scalars existed. Such a binary
  NEVER executed the top level: every import/class binding was missing
  and any def reading one raised `Undefined variable` at runtime while
  the evaluator agreed (the examples/stdlib.sx shape, reproduced without
  any other change). The synthetic `__top__` wrapper reproduces the
  evaluator's semantics exactly - including that the evaluator never
  auto-calls `main`: a def named main is a binding like any other, so
  call it explicitly (binaries relying on the old implicit call must add
  the explicit call). The entry fix also closes the "module-level def
  reads a top-level import or class binding" issue recorded as follow-up
  work in the 1.18.0-wip audit - it was THIS bug, not a globals-scope
  problem.
- **The capsule cache key folds the compiler binary**: the key hashed
  the version STRING, so a rebuilt compiler with an unchanged string
  served stale capsules from the previous build - found when the AOT
  entry fix passed a fresh-cache manual run while the Makefile matrix
  kept failing on cached pre-fix capsules. The key now hashes
  /proc/self/exe alongside the version string, template bytes, source
  bytes and the SXL_* environment.

### Tests

- tests/test_v118_defs.sx part 2: a module-level def reads two imports
  and a module-level class through three call shapes - evaluator, VM,
  JIT and the AOT binary agree (47 PASS).
- Recorded follow-up: a bare `print(a > b)` diverges today - the IR
  types comparisons as i64, so the VM/JIT/AOT print 0/1 where the
  evaluator prints True/False; bool-kind tracking through BOX/print is
  the next item.

## [1.18.0] - 2026-12-14

Phase C lands: top-level code now compiles like a function body. A typed
20M-iteration loop at module scope drops from **12.8s to 0.061s** (210x),
and the allocator's 2.3x differential - until now a function-only property
- applies to top-level code as well.

### Compiler backend

- **Allocator gate opens to `__top__`**: the register allocator's
  exclusion list no longer names the top-level function. The gate fix
  alone is invisible on old tests because the v1.13.0 lowering kept every
  top-level name on the globals scope - the second change is what makes
  the opened gate pay.
- **Typed module-scope scalars**: an annotated scalar assignment at top
  level (`state: i64 = ...`) now pins a typed register slot through the
  same `pin_local`/`merge_kind` path function locals take. The pin fires
  ONLY when the whole-program observer scan (`top_scan_stmts`) finds no
  def or lambda anywhere in the module (they read module names through
  the globals scope, and can write them under a `global` declaration),
  no `dir()`/`globals()`-style introspection call, and no `del` of the
  name (del unbinds a globals-scope binding; a pinned register cannot).
  Every other shape keeps the exact v1.13.0 globals routing.
- **Mirror elision**: the v1.14.0 range fastloop mirrored its loop target
  into the globals scope on EVERY iteration (box + global hash store -
  three mirrors per iteration for a state/total/i loop, ~96% of the whole
  loop). `top_global_mirror` now skips the store for pinned names under
  the observer conditions above; unpinned names keep it, since for them
  the mirror IS the binding.
- **Bring-up bug, caught and fixed**: the observer scan first ran on the
  def-FILTERED block and missed module-level defs entirely - a def
  reading an annotated top-level scalar produced an AOT binary printing
  `Undefined variable` while the evaluator and the JIT agreed. The scan
  now walks the whole program AST, and that shape is a permanent
  regression test (`tests/test_v118_defs.sx`) next to the observer-free
  shape (`tests/test_v118.sx`); both run in `make test` with AOT
  byte-identity (43 -> 47 PASS).
- Unannotated top-level code keeps the global routing unchanged; typing
  it needs the full purity scan over every assignment and is recorded as
  follow-up work.
- **AOT entry selection fixed (def reads import/class)**: the image
  writer picked `main` as the binary entry whenever the program defined
  one, on the assumption that "its own top-level is then empty" - false
  ever since module imports, classes and typed top-level scalars
  existed. Such a binary NEVER executed the top level: every import or
  class binding was missing and any def reading one raised "Undefined
  variable" at runtime while the evaluator agreed. The entry is now
  always the synthetic `__top__` wrapper, which reproduces the
  evaluator's semantics exactly (the top level runs; a def named main is
  a binding like any other - call it explicitly). The evaluator never
  auto-called main, so binaries built before this change that relied on
  the implicit call must add the explicit call.
- **Known pre-existing issue, CLOSED with the entry fix**: "module-level
  def reading a top-level import or class binding fails in AOT
  binaries" - recorded as follow-up work in the 1.18.0-wip Phase C
  audit - was THIS entry bug, not a globals-scope problem. The
  regression test gains part 2 (def reads two imports + a module-level
  class through three call shapes).

## [1.17.0] - 2026-12-14

Phase D1 ships: `sxl build` keeps a **binary build cache**, and the release
infrastructure catches up with two releases of drift (a stale self-reported
version, and a .gitignore pattern that had been silently shrinking every
clone of this repository).

### Compiler CLI

- **AOT binary build cache**: the finished capsule (sxlrt template +
  compiled payload + trailer) is stored under `$SXL_CACHE_DIR` or
  `~/.cache/sxl/aot/<key>.sxlbin`. The key is FNV-1a-64 over the compiler
  version string, the sxlrt template bytes, the source bytes and **every
  `SXL_*` environment variable**; a cache hit skips lex/parse/IR/codegen
  entirely and copies the capsule straight to the output. Bring-up caught
  a real bug: the first key ignored the environment, so an
  `SXL_NO_REGALLOC=1` build picked up the allocator-ON capsule - the key
  now over-folds env on purpose (over-folding costs extra entries,
  under-folding costs correctness). `--no-cache` bypasses; writes are
  tmp+rename atomic. The template is read up front so its bytes are part
  of the key: rebuilding the runtime invalidates every cached entry.
- **Version string**: `SXL_VERSION_STRING` had lagged at 1.14.0 for two
  releases (it feeds the installer banner and the cache key); now 1.17.0.
  `sxl version` also works as a bare subcommand (the help text always
  advertised it; only `--version` answered).

### Repository / packaging

- **`.gitignore` fix**: the bare `core` pattern (intended for the root
  crash-dump file) matched the `compiler/core/` DIRECTORY, so
  `aot_boot.c` and `sxlrt.c` were never tracked and every clone of this
  repository failed to build with `make`. The pattern is anchored to
  `/core` and both files are tracked again. The same class of bug was
  caught in the release tooling's `tar --exclude=core`, which had also
  dropped the directory from the source archives.
- **Setup packaging**: `packaging/install.sh`, `uninstall.sh` and
  `README-SETUP.txt` join the built-in cross-platform `sxl install` /
  `sxl uninstall` CLI installer; the release ships a ready-to-run setup
  archive (`sxl-1.17.0-setup.tar.gz`) plus `SXLSRC-1.17.0.zip`.

### Verification

- Full test matrix: 43 PASS. Container/accounting stress matches the
  evaluator byte for byte with the allocator enabled.
- Benchmark (mix_hash + list_scale + mat_loop): **~1.76x** over the
  frame-based path (v1.15.0's baseline was 1.57x).
- End-to-end verified: source archive extract -> `make` -> AOT smoke
  build; setup installer with an isolated HOME; `git bundle` clone ->
  build.

## [1.16.0] - 2026-12-13

Phase C1b: the register allocator reaches container functions, and a
critical parameter-passing bug (present since v1.14.0) is fixed.

- **CRITICAL FIX - parameter slot mismatch**: the typed-call builder
  numbers slots by *kind* (`ri[i]` for the i-th typed parameter) while
  `sxl_vm_call` bound arguments by *parameter order* (`ri[p]`). The two
  agree only while all typed parameters precede obj parameters, so
  `def f(m: list, k: i64)` received 0 instead of k (`v * k == 0`) and the
  accumulator froze on the parameter slot - broken in the VM, JIT and AOT
  alike; only the tree-walking evaluator answered correctly. Fixed with
  `param_slot_of()`, which computes the per-kind index for defaults,
  argument binding and the release loop.
- **Allocator coverage**: v1.15.0's purity gate rejected every function
  that touched list/dict/str. An audit showed `get_list_obj` and
  `bin_dyn` clobber RDI in addition to R8-R11, and the step-based group
  (SET_LIST/APPEND/LEN/BUILD_LIST/TRUTHY/UNBOX/GET_STRCHAR/CALL_BUILTIN/
  CALL_GNAME) had no kills after helper calls. The full caller pool is
  now killed at the two fastpath entries and after the helper group; the
  gate excludes only `__top__`.
- Runtime artifacts refreshed. Full matrix: 43 PASS with the allocator
  enabled.

## [1.15.0] - 2026-12-13

Phase C1: the compiler stops treating the VM frame as its register file.

- **Linear-scan register allocator** in `jit.c`: operand values live in
  real registers instead of a load-op-store round trip through the VM
  frame on every instruction. GPR pool = {RBX, RBP, R15} callee-saved +
  {RSI, RDI, R8..R11} caller-saved (R14 joins when f64 is unused); XMM
  pool = xmm2..xmm11; scratch stays RAX/RCX/RDX and xmm0/xmm1.
- Reverse dataflow liveness, intervals from last use, a join flag for
  multi-predecessor blocks, linear-scan assignment with preload-on-
  allocate and oldest-end eviction, callee-saved preference for
  long-lived ranges.
- Coherence: flush at jumps and at the fall-through edge into joins
  (before the entry point, so the latch path can reach it), kill
  caller-saved after every unconditional call, `ra_sync_at_fork` for
  conditional fallbacks (divide-by-zero, shape checks), scratch kills in
  fastpaths.
- Scope in this release: arithmetic and typed-call functions; container
  operations and `__top__` still take the frame path (v1.16.0 lifts the
  first restriction). `SXL_NO_REGALLOC=1` falls back to the old codegen.
- Full matrix 43 PASS; dense numeric loops (fib/loop_sum/mix_hash/
  invariant) **~1.57x** faster than v1.14.0.

## [1.14.0] - 2026-12-13

Phase B continues: the AOT's coverage grows from 8 to **15 byte-identical
sources** - every program in the repository (all ten `tests/` agreement
sources and all six `examples/`) now produces output byte-identical to the
tree-walking evaluator, and the whole suite runs clean under
AddressSanitizer/UBSan. Only the full-language stress file
(`tests/test_v120.sx`) and the three borrow/move sources still reject, and
they do so at COMPILE TIME with a named diagnostic - never silently wrong.

### Runtime (evaluator + VM share one implementation)

- **Fixed `dict.values()`**, broken since dicts shipped: the insert path
  incremented `key_count` but never `val_count`. Also fixed the v1.13.0
  core-method draft of `keys()`/`values()`, which read `list[]` pairs
  while dicts store separate `keys[]`/`vals[]` arrays.
- **`sort`/`copy`/`insert`/`remove`** list methods, **`items`/`update`/
  `pop`** dict methods and **16 string methods** (`rfind count lstrip
  rstrip starts_with ends_with title capitalize isdigit isalpha isalnum
  isspace splitlines center zfill repeat format`) ported into
  `sxl_rt_core_method` as exact mirrors of the evaluator's semantics,
  including its error messages (`list.index: value not in list`,
  `Value has no method`).
- **Module attribute calls** (`math.sqrt`, `json.loads`, ...) route
  through the module env plus a dynamic call, exactly like the evaluator.
- **Membership `in` / `not in`** now lowered (`OP_IN_OP`), with the
  evaluator's exact per-kind semantics (list scan, set containment,
  string substring with the empty-needle rule, dict keys, range scan) in
  `sxl_rt_membership`. The result is a real `VAL_BOOL`.
- **Step slicing** (`t[0:6:2]`, `t[::-1]`, negative indices) lowered via
  `OP_SLICE`; `sxl_rt_slice` mirrors the evaluator's index normalization
  line for line. Bounds may be dynamic expressions.
- **Tuple literals** (`OP_BUILD_TUPLE`) and `range(5)` single-argument
  form in both the for-loop and comprehension lowerings.
- **First-class module functions**: the boot binds every function as a
  globals value (`apply(factorial, 6)` works; recursion already worked
  through the registry patch).
- **Literal default parameters** (`def f(start = 0)`) compile end to end:
  `sxl_vm_call` fills missing trailing args from serialized defaults
  (image version 3). Non-literal defaults still reject with a diagnostic.
- **For-loop tuple unpacking** (`for num, word in pairs:`) with the
  evaluator's exact unpack validation (`Cannot unpack non-iterable value`,
  `Wrong number of values to unpack`).
- `global x` declarations inside functions route reads and writes to the
  module scope, exactly like the evaluator's `env_set`/`env_get`.

### Closures (Phase B)

- Nested `def`s and lambdas compile to their own IrFunc with hidden
  capture params. Captured variables live in shared one-element LIST
  cells (`OP_NEW_CELL`/`OP_CELL_GET`/`OP_CELL_SET`), so writes through a
  closure are visible everywhere (the make_counter write-through pattern)
  and late binding is exact (`[f() for f in late]` -> `[2, 2, 2]`).
- `OP_MAKE_FUNC` binds the current cell registers into a fresh closure
  scope at def time. The capture analysis implements SX's write-through
  rule (an assignment updates the nearest enclosing binding, never the
  globals scope) with parameter shadowing, and the build-time scan now
  knows the static builtin name list - the runtime registry is empty
  while compiling, so `print` was being captured as an ordinary variable.

### Classes (Phase B)

- `class` statements compile: methods build as their own IrFuncs,
  `OP_NEW_CLASS`/`OP_ADD_METHOD` construct the class object,
  `OP_INHERIT` copies the base's non-overridden members (the evaluator's
  exact inheritance loop), and the class name binds as a module global.
- Instantiation runs an IR-compiled `__init__` on the VM with `self` as
  param 0; bound-method calls dispatch through the same path. Attribute
  reads/writes use the v1.13.0 `OP_GET_ATTR`/`OP_SET_ATTR`.

### Optimizer correctness (each new op is visible to every pass)

- `OP_SET_ATTR`'s value operand was never liveness-marked, so DCE
  deleted the BOX feeding it and every literal attribute assignment
  (`self.count = 0`) stored None - a real v1.13.0 shipped bug the wider
  matrix exposed. `OP_GET_ATTR`'s receiver is marked too.
- Every v1.14.0 op (`ITER_SEQ BUILD_DICT BUILD_SET SET_ADDV NEW_CELL
  CELL_GET CELL_SET MAKE_FUNC NEW_CLASS ADD_METHOD INHERIT IN_OP SLICE
  BUILD_TUPLE IMPORT UNPACKCHK`) is registered in `ir_uses`, `dst_gid`
  and the impure sets, and full-window marked in DCE.
- Call/argument windows now allocate through the temp bump
  (`n_o + t_o`), fixing six latent register-collision sites where a
  window overwrote previously-allocated temps.
- The slice bounds window is read sequentially (argument evaluation
  order between `k++` side effects is unspecified in C).
- Bool literals are real `VAL_BOOL` constants and `bool` annotations
  box (print(True) printed 1 before, in v1.13.0 too).

### Verification

- `make test`: 41 checks green - the 15-source agreement matrix (byte
  for byte, including error text and exit codes), the clean-rejection
  assertions, the JIT escape-hatch raise and the image-format capsule
  test (version 3).
- AddressSanitizer + UBSan clean on every matrix source.
- Benchmarks unchanged within noise (fib 2.35s, loop_sum 0.73s, matmul
  6.6s, tokenize 0.11s, bintree 0.08s; AOT vs VM within a few percent).

## [1.9.0] - 2026-12-12

Phase 3 of the roadmap is now **complete**. The v1.8.0 JIT lowered only
pure-typed numeric functions - any function containing a call, a float
return, a division or a list access silently stayed on the interpreter,
and five of its float code paths had never executed even once. v1.9.0
closes the gap: the JIT compiles every IR function, the ops it does not
lower natively become per-op calls into a shared single-instruction
executor, and the new regression suite enforces byte-identical output
across the evaluator, the VM (opt=0/opt=2) and the JIT on every `make
test` run. On the arithmetic + call-heavy benchmark the JIT moves from
**4.1x to about 6x** the VM.

The work also flushed out and fixed two optimizer bugs of the same family
as the v1.8.0 DCE fix: instruction deletion and insertion without jump
target fixup.

### Added

- **Full-IR JIT coverage** (`compiler/jit/jit.c`). The v1.8.0
  all-or-nothing pre-check is gone; only an internal size cap
  (n_code > 8192) leaves a function wholly on the interpreter. New native
  lowering, each mirroring the interpreter's exact semantics:
  - `DIV_I` (int `/` int -> f64: cvtsi2sd both operands, SSE `divsd`,
    zero divisor escapes to the step helper which raises exactly like the
    VM), `FLOORDIV_I` (`cqo`/`idiv`, truncating like the VM) and `MOD_I`
    (`idiv` + the Python-style sign fixup `r += y` when signs differ).
  - `RET` with f64 (through `sxl_jit_box_f`) and OBJ returns (through a
    retain helper) - v1.8.0 bailed on any function returning a float.
  - `CALL_USER`: the callee pointer is resolved from the registry at
    compile time and the call goes straight into `sxl_vm_call`, so a
    JIT'd caller runs its loop natively and the callee (JIT'd or
    interpreted) is one C call away. Recursion works unchanged.
  - `MOV`/`LDC_OBJ`/`BOX`/`BOX_RELEASE` on OBJ registers through small C
    helpers that replicate the interpreter's retain/release discipline,
    so the VM's frame teardown stays exact.
- **Per-op step fallback** (`sxl_jit_step` in `compiler/ir/vm.c`). The
  interpreter's switch was extracted into a `vm_step()` function that
  executes exactly one instruction; the interpreter loop and the JIT's
  fallback both call it, so there is one semantics implementation, not
  two. The JIT emits a call to `sxl_jit_step` for every op it does not
  lower (builtins, dynamic calls, indexing, globals, print, ...); on
  error the step reports through `ok` and the JIT'd code returns
  immediately, giving interpreter-identical behaviour.
- **Helper-op counter** in the `[jit]` stats line
  (`compiled / fell back / code bytes / helper ops`) showing how many
  instructions were executed via the fallback while running.
- **`benchmarks/v190_jit.sx`** (the v1.8 methodology workload, checked in
  so numbers are reproducible), **`tests/test_v190.sx`** (float math,
  int div/floordiv/mod incl. negative operands, float comparisons,
  calls/recursion, list/string/len mixes inside JIT'd functions,
  wrap-around), **`tests/test_v190_zero.sx`** (divide-by-zero must still
  raise - the Makefile asserts failure on both the interpreter and
  `--jit`), and **`examples/v1.9_jit.sx`**. `make test` now diffs the
  v1.9 test's output across the evaluator, VM opt=0, VM opt=2 and JIT:
  all four must agree byte-for-byte.

### Fixed

- **SSE arithmetic computed into the wrong register (v1.8.0, latent).**
  `ADDSD/SUBSD/MULSD` were assembled with destination = xmm1 but the
  result was stored from xmm0, so a JIT'd float `a + b` produced just
  `b`. Every float op now computes into xmm0 and stores xmm0.
- **`NEG_F` stored the wrong register** (same family): `0 - a` was left
  in xmm1, xmm0 (holding `a`) was stored.
- **Float comparisons used signed SETcc after UCOMISD (v1.8.0, latent).**
  UCOMISD clears SF/OF, so `setl/setg/setle/setge` never fire - every
  JIT'd float comparison silently returned 0 for every input. The
  comparisons now use `SETA`/`SETAE` (CF/ZF based, unordered-excluding)
  with the operand order chosen per direction.
- **`EQ_F`/`NE_F` branch offsets were mis-assembled (v1.8.0, latent)**:
  the rel8 displacements landed inside the middle of instructions.
  Rewritten with verified offsets.
- **JIT entry ABI: `SxlLoc` was passed by value (v1.8.0, latent).** A
  16-byte struct consumes two argument registers, so the prologue's
  `ok`/`loc` slots held the wrong data - harmless in v1.8.0 only because
  the fallback path was never executed. `SxlJitEntry` now takes
  `SxlLoc *` and the prologue is rewritten accordingly (frame in r12,
  `ok`/`&loc` as the two prologue stack slots).
- **Emitted calls ran with a misaligned stack (v1.8.0, latent).** rsp was
  8 mod 16 at every emitted `call`; the SysV ABI requires 0. All calls
  now go through a `sub rsp,8`/`add rsp,8` wrapper (and the v1.8.0
  boxing helpers were silently relying on GCC not to spill aligned SSE
  in the callee).
- **DCE deleted instructions without remapping jump targets (since
  v1.6.0, severity: correctness).** Compaction shifts every later pc, so
  when a dead instruction sat between a loop header and its exit jump,
  `JMPIFNOT` landed one instruction off - e.g. `len()` executed on an
  uninitialized register instead of the list MOV it was meant to skip
  to, failing at opt>=2 on any function with a dead boxed literal before
  a loop. DCE now builds an old-pc -> new-pc map and rewrites every
  `JMP`/`JMPIF`/`JMPIFNOT`; a deleted target remaps to the next kept
  instruction, which is safe because only pure ops are removable.
- **The inliner had the same bug (opt=3):** inserting an inlined body
  shifted every later instruction without fixing up later jumps. Jumps
  with targets past the insertion point now shift by the inserted size.
- **`--ir-dump` opcode name table was shifted by three** after
  `CALL_METHOD` (it predated `APPEND`/`INDEX_DYN`/`SET_INDEX_DYN` being
  inserted before `OP_RET`), printing `RET` for `APPEND` and so on -
  which actively misled debugging of the bugs above. Table fixed.
- `SXL_VERSION_MAJOR/MINOR/PATCH` were left at `1.7.0` while the string
  said `1.8.0`; both now agree at `1.9.0`.

### Performance

`benchmarks/v190_jit.sx` (mix-hash 20M iterations + 100k-iteration call
loop + fib_iter(90), mean of 5 runs, Linux x86-64, gcc -O2, same
methodology as the v1.8.0 table):

| Backend             | Time (mean of 5) | vs VM  |
| ------------------- | ---------------: | -----: |
| Register VM opt=3   |           1.046s |   1.0x |
| Register VM opt=0   |           1.043s |   1.0x |
| JIT x86-64          |           0.172s |   6.1x |
| AOT native (cc -O2) |           0.029s |  36.5x |

All backends produced byte-identical output on the benchmark workload
(asserted by the benchmark script). The v1.8.0 JIT scored 4.1x on the
same methodology; the delta is the natively-compiled call loop (the
caller's loop body runs native, the call itself is one C call into
`sxl_vm_call`, which enters the JIT'd callee directly) plus the natively
compiled `mix_hash` (which already was native) seeing fewer interpreter
round trips around it.

## [1.8.0] - 2026-12-12

Phase 3 of the roadmap landed: a **real x86-64 JIT backend**. SXL no longer
chooses between "interpreted" and "compiled with a C toolchain" - there is
now a third mode that lowers typed functions straight to machine code at
load time and executes them from `mmap`'d executable memory, with no
interpreter loop and no C compiler in the loop. On the arithmetic-heavy
benchmark suite the JIT runs the hot path **4.1x faster** than the register
VM (`0.196s` vs `0.811s`, mix-hash 20M iterations + call-heavy loop,
mean of 5 runs), while the AOT path remains the ceiling at **27.4x**.

This release also fixes the two most serious correctness bugs found since
1.6.0: an IR dead-code-elimination bug that silently deleted loop-counter
initialization (miscompiling every `+=` loop at `--opt>=2` into an
infinite loop), and an AOT integer-overflow mismatch where GCC -O2 was
allowed to assume signed overflow never happens.

### Added

- **x86-64 JIT backend** (`compiler/jit/jit.{h,c}`, Phase 3 / the v2.0
  roadmap item). Compiles an `IrFunc` to native machine code into a
  private RW mapping, then flips it to R-X with `mprotect` (W^X: never
  writable and executable at the same time). The emitted code uses the
  same register-file frame as the interpreter (`SxlVmFrame` with
  `ri[]/rf[]/ro[]`), so frames are allocated from the interpreter's free
  list and calls recurse through `sxl_vm_call` unchanged. Coverage is
  all-or-nothing per function: LDC/MOV (i64/f64), full i64 integer
  arithmetic (ADD/SUB/MUL/AND/OR/XOR/SHL/SHR/NEG/BITNOT), f64 SSE2
  arithmetic (ADD/SUB/MUL/NEG), all int/float comparisons with IEEE-754
  NaN semantics, I2F/F2I, jumps and returns. Anything else (OBJ registers,
  calls, indexing) makes the function fall back to the interpreter - the
  program keeps its exact semantics. Results returned through C box
  helpers (`sxl_jit_box_i` and friends) so the SysV struct-return ABI is
  reproduced by the compiler, not hand-coded.

- **`--jit` CLI flag** (`sxl run --jit`). Enables the backend and turns on
  `[ir]/[jit]` stats reporting; `compiled / fell back / code bytes` shows
  exactly which functions went native. Functions the JIT cannot lower
  print nothing special - they just run on the VM as before.

- **`SXL_JIT_DUMP` env var** for hex-dumping the emitted machine code per
  function (useful with `objdump -D -b binary -m i386:x86-64`).

- **Regression tests** `tests/test_v180.sx` (loop-counter DCE bug,
  wrap-around semantics, JIT-eligible shapes) and `examples/v1.8_jit.sx`;
  `make test` additionally runs the v1.8 test under `--opt=2` and `--jit`
  so every execution path must agree byte-for-byte.

### Fixed

- **IR DCE miscompiled `+=` loops into infinite loops (since 1.6.0,
  severity: critical).** Both `ir_uses(OP_MOV)` and `dst_gid(OP_MOV)` in
  `opt.c` unconditionally treated MOV operands as OBJ-file registers.
  For `MOV k=RK_I64`, DCE therefore believed i64 MOV destinations were
  never read and deleted the instructions that wrote them - the `ADD_I`
  feeding `s += i` disappeared and the loop counter stayed at its
  initialization value forever. Concretely: `sum_to(100)` returned
  `10`-shaped garbage at `--opt=0/1` and hung at `--opt=2/3`; any
  function with a loop + `+=` + a `List` return hit the same bug. Both
  sites now dispatch on `in->k` (the register kind), which is what the
  dump/deduce path already did. Found by running `--opt=0..3` over the
  same program and diffing the IR dumps.

- **AOT native output differed from the interpreter on integer overflow
  (Phase 4, severity: correctness).** The emitted C performed i64
  arithmetic with plain `*`/`+`, which is UB on signed overflow; GCC -O2
  exploited the UB and produced a different hash value than the
  interpreter for the FNV-style `mix` benchmark. The build command now
  compiles emitted C with `-fwrapv`, which defines two's-complement
  wrapping - exactly SXL's documented integer semantics - so
  `sxl build` output is once again byte-identical to `sxl run` (verified
  on the v1.8 benchmark across JIT/interp/AOT).

- **AOT printed floats as integers when the value came from a function
  call** (`print(area(2.0))` printed `12` instead of `12.5664`).
  `expr_is_float_typed` had no `AST_CALL` case, so a call to a function
  annotated `-> f64` fell through to the integer printf format. It now
  resolves the callee's return type via `func_ret_lookup`.

- **AOT float formatting no longer dropped the trailing `.0`**
  (`212.0` printed as `212`). The emitted preamble now carries a
  `sxl_print_float` helper that mirrors the interpreter's
  `str_append_float` (integer-valued floats get `%.1f`, everything else
  `%g`), and `print()` emits one call per argument instead of a single
  multi-arg printf, so native output is byte-identical to `sxl run` for
  mixed `print(1, 2.5, "three", True)` argument lists.

- A copy-propagation pass was prototyped for `--opt=2` during this
  release and deliberately **not shipped**: within-loop-region alias
  tracking broke straight-line programs and its payoff after DCE/CSE was
  negligible. The pass exists in git history; the shipped optimizer is
  unchanged from 1.6.0 apart from the DCE fix.

### Performance

Benchmarked on the v1.8 suite (mix-hash 20M iterations + 100k-iteration
call loop + fib_iter(90), mean of 5 runs, Linux x86-64, gcc -O2):

| Backend            | Time (mean) | vs VM |
| ------------------ | ----------: | ----: |
| AOT native (cc -O2) |     0.030s | 27.4x |
| JIT x86-64         |     0.196s |  4.1x |
| Register VM opt=3  |     0.811s |  1.0x |
| Register VM opt=0  |     0.800s |  1.0x |

All four backends produced byte-identical output on the same program -
that invariant is what the new tests enforce.

## [1.13.0] - 2026-12-12

### Phase B — the AOT coverage gap closed for the common language

`sxl build` now compiles the constructs that previously forced a
compile-time rejection, with semantics proven byte-identical to the
tree-walking evaluator on every affected test and benchmark:

- **Module-level globals**: module-statement assignments lower to
  OP_SET_GLOBAL and reads to OP_GET_GLOBAL (exact evaluator semantics -
  in-function assignment still creates a new local, so nothing diverges).
  A module-global name set is collected by the program scan; references
  to anything outside it keep bailing (closure captures must never
  silently compile to a wrong global read).
- **Attribute access**: OP_GET_ATTR / OP_SET_ATTR (instances, classes,
  modules, dict attribute-style access) and OP_CALL_METHOD for
  `recv.name(args)` - instance callables route through the same dynamic
  call machinery as the evaluator, core-type builtin methods (str
  split/join/upper/lower/strip/replace/find/contains/startswith/endswith,
  list len/pop/extend/index/count/contains/reverse, dict keys/values/get)
  dispatch through sxl_rt_core_method, a value-args twin of the
  evaluator's inline branches.
- **List/tuple/string iteration**: `for v in xs:` lowers to
  OP_LEN + OP_INDEX_DYN (dict/set iteration still rejects rather than
  diverge).

Every new op is implemented in vm_step (exact interpreter semantics) and
the JIT's compile_instr default routes it through sxl_jit_step, so run
and AOT share one implementation by construction.

### Fixed — three real bugs the new coverage + sweeps exposed

- **DCE dropped list-literal elements past the fourth** (latent since
  the v1.9.0 use[4] fix): ir_uses marks only 4 slots, so a 20-element
  literal lost elements 4.. to dead-code elimination under opt>=2.
  pass_dce now marks the full BUILD_LIST window.
- **Liveness for OP_CALL_METHOD**: its imm packs (name_idx<<20|argbase);
  reading it raw marked a register far beyond the frame and DCE deleted
  the argument setup ("split separator must be string"). Decoded now.
- **Saved-R15 clobber on user calls** (latent since v1.12.0): the
  call_user stack-arg write at [rsp+8] overlapped the last pushed
  register slot under the 6-push prologue, corrupting the caller's r15
  and with it sxl_vm_call's locals. The arg window is now 16 bytes with
  8 bytes of alignment padding (sub/add rsp,24; rsp%%16==0 at the call).
- LICM/CSE purity: OP_GET_ATTR/OP_SET_ATTR added to op_impure - attribute
  ops are never hoisted out of loops or merged across.

### Phase D — tiering built, measured, honestly reverted

A tiered execution mode (interpret first, promote to native after
SXL_JIT_HOT_CALLS=48 calls or loop back-edges at weight 8) was fully
implemented and verified, then **reverted**: without on-stack replacement
a once-called function with a hot loop (sum(n): 50M iterations inside one
call) stays interpreted for the whole loop - 6.4x on benchmarks/loop_sum.
The ~10ms startup win on script-shaped workloads does not justify that.
The plumbing (fn->hot_calls, back-edge counting in vm_step) remains;
on-stack replacement is the follow-up that would make tiering safe.
Startup latency work continues under the same constraint.

### Phase C — codegen

- **Peephole**: constants fitting a sign-extended int32 take the 7-byte
  MOV r/m64,imm32 form instead of the 10-byte movabs (LDC_I-heavy code
  shrinks ~30%%); same-register MOVs are eliminated.
- **Encoding unit tests** (tests/encoding_test.c): exact byte assertions
  against hand-verified references for every encoding added by the
  backend work - C7/0 forms, the frame SIB+disp32 loads, mov_rr
  elimination (objdump-decoded REX bytes).
- Register allocation, instruction scheduling and SIMD auto-vectorization
  remain open (the codegen keeps the IR's register files with fixed
  scratch registers); recorded below.

### Verification

- `make test`: 36 checks including the encoding tests.
- Every test file and benchmark the AOT backend compiles (now 9 of 14
  sources; tokenize newly covered) runs byte-identical to the evaluator.
- ASan/UBSan clean on all 9 AOT binaries and the --jit run path.
- Debug aids kept and documented: SXL_SKIP_PASS, SXL_OPT_TRACE,
  SXL_NO_OPT, SXL_AOT_VERBOSE, SXL_AOT_CODEDump, SXL_AOT_IRDump.

### Benchmarks (mean of 3; parity with v1.12.0, AOT coverage extended)

| benchmark  | run    | AOT    | note                                  |
|----------- |-------:|-------:|---------------------------------------|
| fib(35)    | ~1.7s  | ~1.7s  | machine band; run == AOT              |
| loop_sum   | 0.730s | 0.722s | parity                                |
| matmul 512 | 7.02s  | 7.05s  | parity                                |
| tokenize   | 0.111s | 0.112s | NEW: AOT now compiles it (was reject) |
| bintree    | 0.088s | 0.088s | parity                                |

### Open (next release)

- C1/C2/C4/C5: register allocation, scheduling, codegen-boundary
  inlining, SIMD auto-vectorization.
- D: on-stack replacement (makes tiering safe), JIT disk cache.
- AOT rejects remain: closures, classes, borrow/move expressions,
  dict/set iteration.

## [1.12.0] - 2026-12-12

### Phase A — one native codegen core; the C transpilation path is gone

`sxl build` no longer emits C and never invokes gcc/clang. It runs the
same pipeline as `sxl run` (parse -> typecheck -> IR -> full Phase-2
optimizer) and feeds the SHARED hand-encoded x86-64 backend in
object-file mode. The generated code, its relocation records and a
serialized IR program image are appended to the prebuilt `sxlrt` template
executable; at startup the template detects the payload, rebuilds the IR
registry, applies relocations (map RW -> patch -> mprotect RX) and calls
the entry function. One instruction selector, one encoder, one patch
mechanism - a codegen bug is fixed once for both `run` and `build`.

- `compiler/jit/jit.c`: every pointer site flows through `emit_ptr` /
  `emit_call_ptr` (JIT resolves immediately, AOT records a relocation).
  `sxl_jit_compile` split into a shared `jit_compile_core`; the AOT
  driver + image serializer live beside it (`sxl_aot_emit_program`).
- `compiler/core/aot_boot.c` + `compiler/core/sxlrt.c` (`make sxlrt`):
  the boot loader and template binary - the prebuilt toolchain runtime
  (evaluator, VM, JIT helpers, arena) statically containing everything an
  AOT binary needs. NO per-program generated code exists anywhere: the
  hand-written, prebuilt runtime is toolchain code, exactly as Phase B
  allows; the eliminated thing is per-program C generation.
- `compiler/ir/ir_build.c`: `sxl_ir_build_top` lowers top-level
  statements into a synthetic `__top__` function; bail reasons exported
  for diagnostics.
- Calling convention: `SxlLoc*`/`ok` moved INTO `SxlVmFrame` - the
  generated code reads them at `[frame+24]/[frame+32]`, eliminating the
  prologue stack slots (and the entire class of slot misreads) while
  making JIT and AOT emissions identical.
- `tools/sxl/main.c`: `cmd_build` rewritten; constructs the IR cannot
  express (closures, classes, borrow/move, list iteration, non-append
  method calls) are compile-time REJECTIONS with per-function
  diagnostics - never a silent fallback, never emitted C. `main()`
  detects and runs appended payloads.
- The C-transpilation emitter (`compiler/codegen/c_emit.c`) is no longer
  referenced by any command.

### Fixed

- CALL_GNAME released the BORROWED global binding (a latent v1.9.0 bug
  in `vm_step`, copied into the v1.11.0 helper): scope-owned builtin
  objects were freed on first dynamic-name call. Both sites retain now.
- `ir_uses` BUILD_LIST element-register gap (v1.11.0 fix) hardened with
  the same shape at top level.

### Verification

- `make test`: 35 checks. The agreement harness now compares the
  evaluator against `sxl build`'s native output (byte-identical) on
  every buildable test file, asserts clean compile-time rejection with
  diagnostics for the six files using un-IR'd constructs, and validates
  the payload structure (trailer/image header/offset table).
- The byte-diff harness proved the AOT payload equals the JIT emission
  everywhere except exactly the 8-byte relocation sites.
- ASan clean on AOT binaries (payload parse, registry rebuild,
  relocation, value runtime). `sxl_vm_call` runs uninstrumented under
  ASan: ASan's stack instrumentation around hand-encoded call sites
  corrupts its own frame setup when generated code recurses back into
  the runtime (documented in source).

### Benchmarks (mean of 3, vs v1.11.0)

| benchmark  | v1.11.0 (run) | v1.12.0 run | v1.12.0 AOT | note                     |
|----------- |--------------:|------------:|------------:|--------------------------|
| fib(35)    |       1.143s  |    ~1.2s    |    ~1.2s    | machine-noise band       |
| loop_sum   |       0.729s  |    0.719s   |    0.729s   | parity                   |
| matmul 512 |       6.728s  |    6.664s   |    6.639s   | AOT slightly fastest     |
| tokenize   |       0.114s  |    0.114s   |  rejected   | method-call gap (diag.)  |
| bintree    |       0.078s  |    0.079s   |    0.077s   | parity                   |

Full rows: `benchmarks/results.csv`.

### Honest coverage gaps (Phase B/C/D follow-ups)

- AOT rejects (with diagnostics): closures, classes, borrow/move
  expressions, list/tuple iteration, method calls other than
  `list.append`, dynamic `import`. These keep working under `sxl run`.
- Phase C (register allocation, scheduling, peephole, SIMD) and Phase D
  (tiered compilation, on-disk JIT cache) are NOT implemented in this
  release; the codegen still uses the IR's register files with fixed
  scratch registers. Recorded as the next roadmap items.

## [1.11.0] - 2026-12-12

The performance release. The JIT's container and dynamic-arithmetic paths
went native, the interpreter's dispatch moved inline, dict lookups became
O(1), and the JIT is now **on by default** (`--no-jit` opts out). Every
change is guarded by the byte-identical backend-agreement harness
(24 checks, all running under the default JIT) and an ASan sweep.

### Changed

- **JIT on by default** (`--no-jit` opts out). With the container ops
  native (below) the JIT is strictly faster than the VM on every
  benchmark workload, and the agreement harness proves byte-identical
  output, so the fast path is now what everyone runs.
- **Native JIT container ops** (`compiler/jit/jit.c`). A shared
  `sxl_jit_op` C helper replaces the per-op `vm_step` fallback for
  GET/SET_LIST (I/F/O), APPEND, LEN, BUILD_LIST, TRUTHY, UNBOX,
  GET_STRCHAR, CALL_BUILTIN, CALL_GNAME and INDEX_DYN - one
  register-only C call instead of a call plus the full interpreter
  switch. Static call-site accounting for the matmul inner loop went
  from 403,440,641 vm_step invocations to 20.
- **Fully-native typed list reads**: GET_LIST_I/F run as inline machine
  code - container kind check, negative-index fixup, bounds and unbox,
  zero C calls on the fast path; every error shape escapes to the shared
  helper, which raises the VM's exact diagnostics. GET_LIST_O adds the
  refcount dance inline (retain the element first, then release the dst's
  old value with dec-then-call-free), with the element pinned in
  callee-saved registers across the possible free call.
- **Native BIN_DYN fast path**: dynamic arithmetic where BOTH operands
  are ints and the op is ADD/SUB/MUL collapses to two kind checks and one
  instruction; every other shape falls back to sxl_rt_arith.
- **Flattened interpreter**: `sxl_vm_call` is `__attribute__((flatten))`,
  inlining the vm_step switch into the call so the (non-JIT) VM path
  dispatches without a C call per instruction.
- **O(1) dict lookups** (`compiler/semantic/eval.c`): a chained FNV-1a
  hash index over the insertion-ordered keys array; iteration order is
  exactly insertion order, updates are O(1) slot writes, the index is
  rebuilt lazily on growth/removal/handoff.
- **Small-string optimisation**: strings up to 23 bytes live inline in
  the object (`in_str[24]`, `str` points at it) - short strings dominate
  dynamic workloads (string chars, small keys, tokens).

### Fixed

- **`return [10, 20, 30]` returned `[None, None, None]` at opt>=2**
  (since v1.6.0): `ir_uses` never accounted for OP_BUILD_LIST's element
  registers, so DCE deleted the element BOX instructions of every list
  literal built from typed constants - the tokenize and bintree
  benchmarks were silently running on corrupted data. Fixed and
  regression-covered in tests/test_v1100.sx (backend agreement).
- Borrow-checker hardening from the same sweep (see v1.10.0 notes for
  the pre-existing ASan findings; the ir_build AST_WHILE patcher
  overflow under ASan remains open and is documented below).

### Performance (this machine, mean of 3, vs v1.10.0 / CPython 3.x)

| benchmark  | v1.10.0 (VM) | v1.11.0 (JIT default) | vs v1.10.0 | vs CPython      |
|----------- |-------------:|----------------------:|-----------:|----------------:|
| fib(35)    |       1.99s  |               1.143s  |      1.7x  | 1.2x faster     |
| loop_sum   |       4.75s  |               0.729s  |      6.5x  | 36x faster      |
| matmul 512 |      12.65s  |               6.728s  |      1.9x  | 3.9x faster     |
| tokenize   |       0.21s  |               0.114s  |      1.8x  | 2.0x faster     |
| bintree    |       0.10s  |               0.078s  |      1.3x  | 0.85x (still behind CPython) |
| dict workload (100k insert+lookup) | 90.3s | 0.048s | ~1900x  | -               |

(bintree remains the honest laggard: refcount churn on every OBJ register
still costs ~15% vs CPython there. Full rows in `benchmarks/results.csv`.)

### Verification

- `make test`: 24 checks, all green, with the JIT as the default backend
  (the agreement diffs compare evaluator, VM opt=0/opt=2 and JIT).
- ASan clean on the container/dict/string stress suite, the aliasing
  cases (`x = x[0]`, dying temporaries, shared rows) and the benchmark
  workloads; leak profile unchanged from v1.10.0.
- The INDEX_DYN read path is implemented in C (inside `sxl_jit_op`) after
  a hand-encoded inline version failed bring-up with heap corruption - it
  was replaced by the helper, which is correct by construction; the
  inline attempt's failure modes (REX.R/B bit bugs, inverted kind checks,
  a stale old-kind read after the element store) are documented in the
  source comments so the next attempt starts from the full list.

## [1.10.0] - 2026-12-12

Phases 2 and 4 of the compiler roadmap are now **complete**. Phase 2
(IR optimisation) gains general constant propagation, copy propagation,
real loop-invariant code motion, a wider CSE and a wider inliner. Phase 4
(ownership and memory) gains interprocedural ownership contracts and
element move-out in the borrow checker, arena-backed list/dict/set
backing arrays, and native ownership transfer at object returns. Together
with the Phase 3 JIT (complete since v1.9.0), every compiler phase of the
v1.6.0 plan has shipped.

### Added (Phase 2 - IR optimisation)

- **General constant propagation + folding** (`compiler/ir/opt.c`).
  Beyond the v1.6.0 prologue-only folder, a region-based pass now tracks
  i64/f64 constants and copy relationships and folds integer arithmetic,
  shifts (guarded to [0, 63]), comparisons (int and float), negation,
  bitwise ops and conversions in place. Trapping operations fold only
  when the trap case is provably impossible: DIV/MOD by a non-zero
  constant, F2I of a float that fits in s64. Regions are entered only
  through a single predecessor - the map is cleared at every jump target,
  every unconditional jump and every impure op, so loop-carried values
  can never reach a fold across a back-edge.
- **Copy propagation**: MOV chains are resolved and later uses rewritten
  to the ultimate source, letting DCE delete the feeding MOVs (refcount-
  neutral for OBJ copies).
- **LICM (loop-invariant code motion)**: pure, non-trapping instructions
  (LDC/MOV/BOX, + - * & | ^ neg, comparisons, I2F, TRUTHY) hoisted from
  the straight spine of a loop body into a pre-header before the loop
  header. Guards: invariance fixpoint, single-writer destination, loop-
  header-untouched destination, no mid-body entry from outside. Hoisting
  an OBJ write is refcount-neutral (the per-iteration retain/release
  around the overwritten register collapses into the frame's one pair).
  Jump fixups use an old-pc -> compacted-pc map plus the insertion shift.
  On an invariant-heavy loop benchmark (300k iterations of `i * (a*b+7)`)
  opt=3 runs ~1.5x faster than opt=1.
- **CSE extension**: comparisons and float arithmetic are now commoned
  alongside the existing integer ops.
- **Inliner extension**: f64 parameters (UNBOX per kind), zero-parameter
  callees, 48-instruction bodies, and trapping ops inside callees (the
  body is moved, never duplicated). None-returning callees are rejected
  (no None box in the caller's const pool).
- **DCE to fixpoint**: constant propagation and DCE iterate until no
  further change (two rounds), then LICM/CSE/strength-reduction, then a
  final DCE.

### Fixed (Phase 2)

- `ir_uses` never accounted for the register reads of `DIV_I`,
  `FLOORDIV_I`, `MOD_I`, `POW_I`, `DIV_F` and `BOX_RELEASE` - latent
  since v1.6.0 and harmless while DCE was single-pass, but the new
  fixpoint deleted producers that fed divisions (first caught by the
  backend-agreement harness returning different sums at opt=2).
- dst_gid now classifies `DIV_I` (f64 destination - int/int division
  produces a float), `FLOORDIV_I`/`MOD_I`/`POW_I`/`CMP_OBJ` (i64), and
  the dynamic/call/global ops (OBJ).

### Added (Phase 4 - ownership, borrowing, refcounting)

- **Interprocedural ownership contracts** (`compiler/semantic/borrow.c`).
  The checker builds a per-function summary: a named function *consumes*
  parameter i when its body explicitly transfers that parameter's
  ownership (`move p` anywhere, or `del p`). Passing a parameter on
  without `move` does not consume it - the callee owns its own reference,
  exactly like the refcounted runtime. New diagnostic: `move x` into a
  parameter the callee does not consume is an error ("unnecessary move -
  the value would be released when the call returns"). Consuming
  parameters accept `move` args silently.
- **Element move-out**: `move xs[i]` with a literal index moves the SLOT,
  not the container. Later reads of `xs[i]` are use-after-move, a second
  move of the same slot is a double-move, and `xs[i] = v` re-owns the
  slot. Soundness: the tracked set is cleared on re-binding, on any
  method call on the container, and whenever the container escapes into a
  call (insert/pop/sort can reorder). Dynamic indices are skipped
  (documented under-approximation).
- **Arena-backed list/dict/set backing arrays**
  (`compiler/core/sxl_arena.{h,c}`, `compiler/semantic/eval.c`),
  completing the item v1.7.0 deferred: "the evaluator does not yet route
  list/dict backing arrays through it". With `--arena`, every
  user-function call (the VM's `sxl_vm_call` and the evaluator's call
  sites, including `__init__`) pushes a scratch-arena scope. Containers
  created inside are arena-backed: growth goes through bump-alloc + copy
  instead of realloc, bounded by a 64 KiB policy threshold after which
  the object is evacuated to the heap once. Each scope keeps an intrusive
  registry of backed objects; at scope leave, objects still alive are
  evacuated to the refcounted heap BEFORE the bump pointer rolls back,
  and dead ones were already unlinked by the refcounted free path (which
  skips `free()` for arena-backed arrays).
- **Native refcounting - ownership transfer at returns** (`vm.c`, `jit.c`).
  `OP_RET` with an OBJ register (and the JIT's `sxl_jit_ret_obj`) moves
  the frame's own reference into the result and clears the register
  instead of retain-then-release-at-teardown: one retain + one release
  saved per object return, refcounts unchanged.

### Fixed (Phase 4)

- **Parser**: `move xs[i]` parsed as `(move xs)[i]` - the whole container
  was moved and then indexed - because `move` bound only to the atom.
  `move` now binds to the full postfix chain; arithmetic still binds
  looser (`move x + 1` is `(move x) + 1`). The v1.7.0 claim that
  "`move xs[i]` works" is now actually true.

### Verification

- `make test` grows from 18 to 24 checks: a new `tests/test_v1100.sx`
  agreement target (evaluator, VM opt=0/opt=2 and JIT byte-identical),
  a `--arena` output-identity check (Phase 4a must not change behaviour),
  a borrow-checker acceptance file and two must-be-rejected files
  (element use-after-move, move into a non-consuming parameter).
- AddressSanitizer (ASan + UBSan) clean on the full arena stress suite
  (ephemeral containers, escaping containers, sets, nested loops); the
  leak profile is byte-identical to v1.9.0.
- Zero borrow-checker false positives on all 16 regression files.

### Notes (honest list)

- Arena routing is **output-identical and parity-level on wall-clock**:
  glibc's small-chunk malloc/free was already fast, and containers that
  escape their call pay one evacuation copy at scope leave. The value is
  reclamation structure (one-shot scope reclaim instead of per-object
  frees) and the completed Phase-4 foundation, not a benchmark win.
- String backing arrays remain heap-allocated (strings are the most
  pervasive allocation and need their own pass); the roadmap item
  covered list/dict backing arrays, which now route through the arena.
- The borrow checker's element tracking handles literal indices only;
  dynamic-index element moves are not tracked (no false negatives are
  introduced - the checks simply do not fire).
- Pre-existing issues found by the ASan sweep, **not** fixed in this
  release and worth tracking: `ir_build.c` has a heap-buffer-overflow in
  the AST_WHILE jump patcher under ASan (present in v1.9.0 as well), and
  `return [literal]` from an IR-compiled function yields None in some
  shapes (present in v1.9.0 as well). Both reproduce on a pristine
  v1.9.0 checkout.

## [1.9.0] - 2026-12-12

Phase 3 of the roadmap is now **complete**. The v1.8.0 JIT lowered only
pure-typed numeric functions - any function containing a call, a float
return, a division or a list access silently stayed on the interpreter.
v1.9.0 closes the gap: the JIT compiles every IR function, the ops it
does not lower natively become per-op calls into a shared
single-instruction executor, and `make test` enforces byte-identical
output across the evaluator, the VM (opt=0/opt=2) and the JIT. On the
arithmetic + call-heavy benchmark the JIT moves from 4.1x to ~6x the VM.

### Added

- **Full-IR JIT coverage** (`compiler/jit/jit.c`). The all-or-nothing
  precheck is gone; new native lowering for `DIV_I` (int/int -> f64 via
  SSE), `FLOORDIV_I`, `MOD_I` (idiv + Python-style sign fixup), f64/OBJ
  returns, `MOV`/`LDC_OBJ`/`BOX` on OBJ registers, and `CALL_USER`
  straight into `sxl_vm_call`.
- **Per-op step fallback** (`sxl_jit_step` in `compiler/ir/vm.c`) - one
  semantics implementation shared by the interpreter loop and the JIT.
- **Helper-op counter** in the `[jit]` stats line.
- New `tests/test_v190.sx`, `tests/test_v190_zero.sx`,
  `examples/v1.9_jit.sx`, `benchmarks/v190_jit.sx`. `make test` diffs 5
  backends byte-for-byte and asserts zero-div still raises under `--jit`.

### Fixed

- 5 latent v1.8.0 JIT codegen bugs (SSE dest register, NEG_F store,
  UCOMISD + signed SETcc never firing, EQ_F/NE_F jump offsets, SxlLoc
  passed by value eating two argument registers) plus call-site stack
  alignment.
- DCE deleting instructions without remapping jump targets (since
  v1.6.0); the inliner had the same bug at opt=3.
- `--ir-dump` opcode name table shifted by 3 after `CALL_METHOD`.
- Version major/minor/patch now consistent with the version string.

### Performance

| Backend             | Time (mean of 5) | vs VM  |
| ------------------- | ---------------: | -----: |
| Register VM opt=3   |           1.046s |   1.0x |
| Register VM opt=0   |           1.043s |   1.0x |
| JIT x86-64          |           0.172s |   6.1x |
| AOT native (cc -O2) |           0.029s |  36.5x |

All backends produced byte-identical output on the benchmark workload.

## [1.8.0] - 2026-12-11

Phase 3 of the compiler roadmap began: **an x86-64 JIT backend**, built
on the Phase 1 register IR. Functions that lower to typed IR are
compiled to native machine code at startup (a lazy per-function mmap'd
code cache) and execute without the interpreter dispatch loop. Two
correctness fixes landed for the Phase 2 passes and the Phase 4 borrow
checker on the way.

### Added

- **x86-64 JIT** (`compiler/jit/jit.c`, `--jit`). Emits SSE-scalar
  machine code for typed arithmetic, comparisons, unconditional and
  conditional branches (short forward jumps, inverted condition), typed
  list element access, integer/float returns and direct calls. Falls
  back per-op to the shared interpreter step for anything not lowered,
  so coverage can grow without all-or-nothing bail-outs.
- **`[jit]` stats line** with `--ir-stats`: functions compiled, bytes
  emitted, ops lowered natively vs via the step fallback.
- `tests/test_v180.sx`, `examples/v1.8_jit.sx`, a `--jit` and `--opt=2`
  line in `make test`, and `benchmarks/v180_jit.sx`.

### Performance

On the arithmetic + call-heavy benchmark workload: register VM ~1.05s,
JIT ~0.25s (about 4.1x), AOT native ~0.03s.

### Fixed

- IR opt passes: `OP_MOV` source/destination register kinds were assumed
  OBJ in `ir_uses`/`dst_gid`, so DCE deleted i64/f64 MOVs (the root
  cause of an infinite loop at opt>=2 when a loop counter's
  initialisation was removed).
- Borrow checker: a `move` inside an `if` branch leaked into the
  post-join state; branch snapshots now restore correctly.

## [1.7.0] - 2026-12-11

Phase 5 of the roadmap landed: **ownership, borrowing, and an arena
allocator**. SXL can now catch use-after-move, double-move, use-after-free,
and double-free at compile time, before any code runs - the same class of
guarantees Rust gives, in an opt-in pass that leaves the dynamic language
untouched when the flag is off.

This is the memory-safety piece of the "built for systems, performance and
security" tagline. The dynamic evaluator was already reference-counted, so
runtime memory safety was already free; the borrow checker adds *static*
safety, catching the bug at the line that causes it rather than the line
that crashes.

### Added

- **`del` keyword** (lexer `T_DEL`, AST_DELETE, parser, evaluator). `del x`
  unbinds `x` from the nearest enclosing scope, mirroring Python. A
  reference to a deleted name is now a runtime NameError
  (`cannot delete name 'x' that is not bound`), and the borrow checker
  flags any later read of `x` as a use-after-free at compile time. Multiple
  names are supported: `del a, b, c`.

- **`move` keyword** (lexer `T_MOVE`, AST_MOVE, parser, evaluator). `move x`
  is an expression that marks an explicit ownership transfer. Dynamically it
  evaluates to the value of `x` (the evaluator is refcounted, so a move is
  observationally a copy); the borrow checker transitions `x` to the MOVED
  state and flags any later read as use-after-move. Works on arbitrary inner
  expressions (`move xs[i]`, `move f()`) so it composes with the rest of the
  language.

- **Borrow checker** (`compiler/semantic/borrow.{h,c}`). Opt-in analysis
  pass that walks the AST per function and tracks four ownership states per
  binding: OWNED, MOVED, FREED, BORROWED_MUT. Reports:
    - **use-after-move**: reading a name after `move x` or `move x` was
      evaluated.
    - **double-move**: `move x` when `x` is already MOVED.
    - **use-after-free**: reading a name after `del x`.
    - **double-free**: `del x` when `x` is already FREED.
  Control-flow join: a move on one branch of an `if` does NOT leak into the
  post-join state (control might have taken the other branch), implemented
  via state snapshots taken before each branch body and restored after. A
  move inside a loop body is conservatively not propagated to the post-loop
  state (the body may execute zero times). All existing tests pass with
  `--borrow-check` on; no false positives on the regression suite.

- **`--borrow-check` CLI flag** on `sxl run` and `sxl check`. Runs the
  checker before evaluation; on error, prints one diagnostic per violation
  and exits with code 2. Independent of `--strict-types`: a program can be
  dynamically typed yet still borrow-checked.

- **Arena allocator** (`compiler/core/sxl_arena.{h,c}`). A bump-pointer
  region allocator with 16-byte alignment, fixed-size 64 KiB chunks, and
  oversized-allocation handling. Provides `sxl_arena_alloc` / `calloc` /
  `reset` / `destroy` plus a thread-local scope stack
  (`sxl_arena_enter` / `sxl_arena_leave` / `sxl_arena_current`) so a
  function call can push a scratch scope and pop it on return. The runtime
  activates a process-wide scratch arena when `--arena` is passed and
  reports its statistics alongside the IR stats.

- **`--arena` CLI flag** on `sxl run`. Activates the runtime arena and
  enables `--ir-stats` so the `[arena]` report line is printed. The arena
  is infrastructure for the future native backend (Phase 3, LLVM/Cranelift)
  and for arena-backed bulk allocation in hot loops; long-lived values
  still live on the refcounted heap.

- **`arena_info()` builtin**. Returns a dict describing the arena state:
  `{"enabled": bool, "total_bytes": int, "chunks": int}`. Programs can
  inspect it to decide whether to use arena-backed allocation patterns.

- **`examples/v1.7_features.sx`** exercising `del`, `move`, re-ownership
  after move, and `arena_info()`. Added to the `make test` suite.

### Notes (honest list)

- **No Windows binary in this release**: no cross-compiler available in the
  build environment. Build from `SXLSRC-1.7.0.zip` on Windows with MSYS2
  (`mingw32-make`).
- The borrow checker is a **flow-insensitive approximation** in places: it
  can produce false positives on unusual move patterns inside loops, but
  never false negatives (every reported error is a real bug). The
  regression suite has zero false positives.
- The arena allocator is **infrastructure**: it is wired into the runtime
  and inspectable via `arena_info()`, but the evaluator does not yet route
  list/dict backing arrays through it (that requires careful lifetime
  coordination with the refcounted free path, and is planned for 1.8).
  Today the arena is available to builtins, the IR VM, and user programs
  via the `arena_info()` introspection hook.
- Not yet done (tracked for next releases): LLVM/Cranelift backend + JIT
  (Phase 3), arena-backed list/dict allocation (Phase 5 continuation),
  lifetimes / `&'a T` across function boundaries, move-out of `xs[i]`,
  concurrency, ADTs/traits, package manager, LSP (Phases 5-7).

## [1.5.0] - 2026-12-11

Phase 4 of the roadmap landed: **ahead-of-time compilation to a native
executable**. A typed subset of SXL is now lowered directly to C and handed
to the system C compiler (gcc/clang/tcc), producing a real native binary.
There is no interpreter in the path - the user's program runs as machine
code. This is the realistic route to 'like Rust' performance without writing
an LLVM backend from scratch; it is the path Vala, Nim, and (originally) C++
took.

### Added

- **`sxl build <file> [-o exe]`** compiles an SXL program to a standalone
  native executable. The pipeline is: lex -> parse -> emit C -> invoke the
  system C compiler (`cc`/`gcc`/`clang`/`tcc`, auto-detected) with `-O2`.
  The emitted C is standalone and portable: it needs only `<stdio.h>`,
  `<stdint.h>`, and `<math.h>`.

- **`--emit-c`** flag prints the generated C source to stdout without
  compiling, for inspection and debugging. **`--keep-c`** keeps the temp C
  file after compilation.

- **`compiler/codegen/c_emit.{h,c}`**: the transpiler. Walks the typed AST
  and emits a complete C translation unit. Two passes: forward declarations
  for all user functions (so call-before-def and mutual recursion work), then
  function bodies, then `main()` containing the program's top-level
  statements. Reuses the Phase 1 type system to map SXL annotations to C
  types (`i32` -> `sxl_i32` etc.) and to pick correct `printf` format strings.

- **Symbol table in the emitter** tracks each binding's declared type, so
  `print(x)` formats a float variable as `%g` and a bool as `"True"/"False"`,
  matching the dynamic interpreter's output exactly.

### Supported native subset

  - scalar annotations: i8..i64, u8..u64, f32, f64, bool
  - integer and float literals
  - binary arithmetic / bitwise / shift on numerics (incl. ** via pow())
  - comparisons (==, !=, <, >, <=, >=)
  - logical and / or (short-circuit), unary not / neg / bitnot
  - ternary expressions
  - variable declarations with annotation (`x: i32 = 100`)
  - plain and compound assignment (a += b, a -= b, ...)
  - if / elif / else, while, for-in over range(a, b)
  - typed function definitions with recursion and mutual recursion
  - return / break / continue / pass
  - print() for scalars (bool, integers, floats, strings)

Anything outside this subset falls back to a clean compile error pointing at
the offending line - never silent miscompilation. The full dynamic language
still runs unchanged via `sxl run`.

### Phase 2: List[T] lowered to native (added within this same release)

The native AOT path now lowers `List[T]` with a scalar T - the first
compound type. This is what makes native mode useful for real numeric
kernels, not just pure scalar arithmetic:

- `compiler/codegen/c_emit.c` grew a per-kind list runtime: for each scalar
  element kind the program actually uses, a silent pre-scan marks the kind
  and the emitter writes a `sxl_list_<kind>` C struct plus
  new/push/get/set/len helpers before first use.

- Lowered operations: bindings from literals (`xs: List[i64] = [1, 2, 3]`),
  Python-style aliases (`ys = xs` shares the same list), factory calls
  (`xs: List[i64] = make_range(n)` via a function return-type table),
  element read/write with Python-style negative indexing, compound assign
  on elements (`xs[i] += v`), `append()`/`push()`, `len()`, for-in
  iteration over lists, lists as function parameters and return values.

- **Memory safety**: element access is bounds-checked. An out-of-range
  index aborts with a clear message
  (`SXL runtime: list index 5 out of bounds (length 3)`) instead of
  corrupting memory - native SXL is safe where the equivalent hand-written
  C would not be. This is a deliberate advantage over C, aligned with the
  Rust-like goal.

- Memory model of this cut: list structs are malloc'd and freed at process
  exit (deliberately leaked, documented in the generated C). Keeps the
  lowering simple and semantics Python-like; refcounting is future work.

### Phase 2b: Dict[K, V] lowered to native (added within this same release)

The second compound type is native too - and this cut also fixed the
language itself: dict literals `{k: v, ...}` and multi-parameter generic
annotations `Dict[K, V]` were accepted by the evaluator but **not by the
parser** (it rejected the comma inside the subscript). The subscript
parser now groups comma-separated expressions as a tuple, which unlocks
`Dict[K, V]` / `Array[T, N]` annotations (and multi-dim indexing later).

- `compiler/codegen/c_emit.c` emits, per used (key, value) kind pair, a
  CPython-style **insertion-ordered** hash table: entries are appended in
  insertion order (so `for k in d` iterates exactly like Python), with a
  power-of-two index table (open addressing, 0.7 load factor) mapping
  hash slots to entry indices. Keys: all integer kinds, bool, f32/f64
  (bit-pattern hash), and strings (FNV-1a + strcmp).

- Lowered operations: bindings from dict literals (`d: Dict[i64, i64] =
  {1: 10}`), aliases, factory calls; `d[k]` read (missing key aborts with
  a clear message - the native KeyError, never uninitialized memory);
  `d[k] = v` insert-or-update; `d[k] += v` (get + op + put, key must
  exist, like Python); `k in d` / `k not in d` (hash probe); `len(d)`;
  `for k in d` in insertion order; dicts as function params and returns.

- Also new: `x in xs` / `x not in xs` membership for annotated lists
  (linear scan; string elements compare by content).

### Benchmarks (this machine, cc -O2 vs the tree-walking interpreter)

  | benchmark            | interpreter | native  | speedup |
  |---------------------|------------:|--------:|--------:|
  | fib(35) recursive   |    8,193 ms |   14 ms |   ~585x |
  | fib(40) recursive   |   ~100 s*   |  134 ms |   ~750x |
  | sum of squares 0..10M |     621 ms |    3 ms |   ~200x |
  | sieve of primes < 2M (List[bool]) |    757 ms |   21 ms |   ~36x |
  | counter map, 2M updates (Dict[i64, i64]) |  2,565 ms |   19 ms |  ~135x |

  *interpreter time for fib(40) extrapolated; the interpreter cannot
  complete it in a useful timeframe.

Both modes produce byte-identical output, so the speedup is real speedup,
not approximation.

### What this does NOT do yet (roadmap)

  - Tuple/Set/Array values are not lowered yet; they run on the dynamic
    interpreter. List[T] and Dict[K, V] ARE lowered - see above.
  - No string operations beyond printing literals.
  - No classes/instances, comprehensions, try/except, imports, async.
  - No borrow-checking/ownership yet (Phase 5).

### Phase 1: static type system (shipped in this same release)

The first phase of the long road toward a native, CPU-close language:
**static typing**. This is the foundation every later capability (native
codegen, stack allocation, SIMD, FFI) depends on - you cannot emit `add eax`
unless you know both operands are integers.

#### Added

- **`SxlType` lattice** (`compiler/semantic/type.{h,c}`): a compile-time type
  representation covering fixed-width integers (i8..i64, u8..u64), floats
  (f32, f64), bool, none, string, and parameterised compound types
  `List[T]`, `Array[T, N]`, `Dict[K, V]`, `Tuple[...]`, `fn(...) -> R`, and
  `Ptr[T]`. Primitives mirror the `sxl_iN`/`sxl_fN` typedefs in common.h, so a
  future native backend can ask `sxl_type_sizeof(t)` and lay out a stack slot.

- **Static type checker** (`compiler/semantic/typecheck.{h,c}`): an opt-in
  pass that walks the AST, maintains a compile-time symbol table, and reports
  type mismatches. The initial cut enforces:

  - `x: T = expr` - the inferred type of `expr` must be assignable to `T`.
    `x: i32 = "hello"` is now a **compile error**, not a silent runtime
    surprise. Integer literals narrow: `x: i32 = 100` is accepted, `x: i8 = 300`
    is rejected. List literals fit element-wise: `xs: List[i32] = [1,2,3]` is
    accepted.
  - `def f(a: T, ...) -> R: ...` - parameter and return annotations are
    resolved, parameters are bound in a child scope, and each `return expr`
    is checked against `R`. `return a + "foo"` is caught at compile time.
  - Numeric widening is allowed (i32 -> i64, i32 -> f64) where lossless;
  lossy narrowing (float -> int, i64 -> i8) is rejected.
  - Mixed-type binops like `i32 + string` are reported as compile errors.

- **`--strict-types` flag** on `sxl run` and `sxl check`. When set, the
  checker runs **before** evaluation, so type errors are caught before any
  code executes. Without the flag, SXL keeps its dynamic behaviour exactly
  as before - the checker is dead code at runtime until the user opts in.
  This makes the feature safe to land: existing programs and CI are
  unaffected.

- **Parser now captures type annotations** instead of discarding them. The
  AST_FUNC node gained `param_types[]` and `return_type` fields; AST_ASSIGN
  gained an `annotation` field. The dynamic evaluator still ignores them -
  they are advisory unless `--strict-types` is set. The vestigial
  `AST_ANNOTATED_NAME` node is now produced by the parser and consumed by
  the checker (previously declared but never built).

#### What this does NOT do yet (roadmap)

This is the **first** phase of a multi-phase effort to bring SXL to
Rust-level performance and CPU closeness. Deliberately out of scope for
this phase:

- **No native codegen yet.** Programs still run on the tree-walking
  interpreter. The type system is the *prerequisite* for native codegen, not
  the codegen itself.
- **No full type inference.** Only annotated bindings are checked; unannotated
  bindings are recorded as `UNKNOWN` and never cause false positives. Full
  inference is a later phase.
- **No class/instance attribute types.** Instances stay `any` for now.
- **No generics/templates.**
- **No borrow-checking / ownership.** That is a much later phase, after a
  real IR exists.
- **No flow typing** (narrowing inside if-branches).

See the roadmap discussion in the v1.4.0 commit message for the full plan.

## [1.3.1] - 2026-12-11

A usability fix for Windows users who download `sxl.exe` and run it by
double-clicking.

### Added

- **Interactive welcome menu when launched with no arguments.** Double-
  clicking `sxl.exe` in Explorer opens a console, runs the program with no
  arguments, and - until now - the program printed its help text and exited,
  so the window closed before the user could read anything. SXL now detects
  that it was launched interactively (an interactive console / TTY on stdin)
  and shows a friendly numbered menu instead:
  ```
  1) Install SXL onto this system (add to PATH)
  2) Check what is currently installed
  3) Open an interactive REPL
  4) Create a new SXL project in this folder
  5) Show version and system info
  6) Show full help (all commands)
  7) Exit
  ```
  After each action the menu reappears, so the window stays open and the user
  can read the result and pick another option. Option 1 runs the installer
  with `--yes` (auto-confirm a fresh install or update), which is what a
  first-time Windows user almost always wants.
- **Console-window keep-open on Windows.** When SXL itself owns the console
  window (the double-click case), it now waits for Enter before closing, so
  output is never lost. Console windows the user opened themselves (cmd,
  PowerShell, Windows Terminal) are left alone.

### Fixed

- **No behaviour change for scripts and CI.** The menu is shown only when
  stdin is an interactive terminal; when stdin is piped or redirected
  (`sxl < input`, `echo ... | sxl`, `sxl > log.txt`) the classic help text and
  usage exit code are preserved, so automation keeps working exactly as
  before.

## [1.3.0] - 2026-12-08

A release focused on making SXL feel installed like Python: the new
self-installer puts the `sxl` command on the system PATH, detects existing
installations and offers a version-aware update flow. Fully bilingual-platform
- the same installer logic ships in the Windows `.exe` and the Linux binary.

### Added

- **`sxl install` - self-installer onto the system PATH.** Copies the running
  binary to a PATH directory and makes `sxl` callable from any location, like
  `python`. Target selection: `/usr/local/bin` when writable, otherwise
  `~/.local/bin` on Linux; `%LOCALAPPDATA%\Programs\SXL` on Windows. Non-
  interactive automation is covered by flags: `--status`, `--replace` /
  `--update`, `--keep`, `--yes`, `--dir <path>`, `--help`.
- **Existing-installation detection with version awareness.** Before touching
  anything the installer searches the PATH and the target directory, probes
  the found binary with `--version` and parses its `SXL x.y.z` version:
  - No existing installation -> fresh install.
  - Same version -> *Reinstall/replace* or *Keep* prompt.
  - Older version installed -> **Update to SXL x.y.z (recommended)** or *Keep*
    prompt.
  - Newer version installed -> warns, offers *Keep the newer* or explicit
    *downgrade*.
  - A non-SXL file squatting on the name is detected and can be replaced.
- **PATH integration per platform.** Linux: `~/.bashrc` and `~/.profile` get an
  idempotent `export PATH` block when the target is not already on the PATH.
  Windows: the user PATH value in `HKCU\Environment` is extended via
  `advapi32.dll` and a `WM_SETTINGCHANGE` broadcast tells running processes to
  reload the environment - no admin rights required anywhere.
- **`sxl uninstall`.** Removes the installed binary (refuses to delete the
  copy it is running from, prompts unless `--yes`) and strips the installer
  directory from the Windows user PATH.
- **CI parity gate.** The GitHub Actions workflow now builds and runs the full
  test suite on `ubuntu-latest` and `windows-latest` (UCRT64 MinGW) on every
  push to a release branch and every `v*` tag, and exercises the installer in
  `--status` mode on both platforms.

### Fixed

- **CRLF sources are now lexed.** Checkouts with `core.autocrlf=true` (the
  default on Windows runners and in most Windows editors) turned blank lines
  into bare CR and were rejected with `Unexpected character`. Raw CR is now
  skipped as whitespace everywhere (tokens, line starts, string and f-string
  literals) and `\` line continuations accept a CR before the LF. `\r`
  escape sequences still decode to a real carriage return. Verified: all 10
  test targets pass on CRLF copies of the suite on both the Linux build and
  the Windows build.
- **`sxl system` printed `Platform: linux` on Windows** (hardcoded string);
  it now reports the actual platform.
- **Makefile platform detection.** The Linux branch lost its `BIN` when the
  installer-target logic was introduced, producing `Error 127` recipes on
  Linux; native Windows toolchains (MSYS2 `MSYS_NT`/`MINGW64_NT`/`UCRT64_NT`
  and `OS=Windows_NT` for cmd.exe) were never matched so `-lws2_32` was not
  linked. Both are fixed; `BIN` becomes `sxl.exe` on Windows.
- **`vasprintf` collision.** The static fallback in `eval.c` conflicted with
  the declaration MinGW-w64 emits under `_GNU_SOURCE` (ucrt). The prototype
  plus a non-static definition now compiles under both llvm-mingw and
  MSYS2/ucrt gcc.

## [1.2.0] - 2026-12-08

A medium-sized release centred on data-model expressiveness (sets, tuple
unpacking, step slicing, f-strings), a batch of higher-order builtins, two
new standard-library modules, and a correction of the closure scoping model
so `nonlocal` and Python-style late binding work as expected.

### Added

- **Set literals and set algebra.** `{1, 2, 3}` builds a set (deduplicated,
  unordered), `{}` stays an empty dict, and `set(iterable)` converts any
  iterable. The operators `|` (union), `&` (intersection), `-` (difference)
  and `^` (symmetric difference) work between sets, `in` / `not in` test
  membership, and sets iterate in `for` loops and comprehensions. Set
  methods: `add`, `remove`, `discard`, `clear`, `copy`, `contains`, `union`,
  `intersection`, `difference`, `symmetric_difference`, `issubset` and
  `issuperset`.
- **Set comprehensions.** `{expr for target in iter if cond}` produces a
  set, mirroring list comprehensions.
- **Tuple unpacking assignments.** `a, b = 1, 2`, nested forms such as
  `x, (y, z) = 1, (2, 3)`, unpacking from any list/tuple on the right-hand
  side (`a, b = pair`), bare tuple expressions (`a, b = b, a` swaps), and
  multi-target `for` loops over sequences of pairs (already supported in
  v1.1, now also usable with the new dict `items()` output).
- **Step slicing.** Full `seq[start:stop:step]` support on strings, lists
  and tuples, including negative steps: `s[::-1]` reverses, `xs[::2]`
  takes every second element.
- **f-strings.** `f"value: {expr}"` interpolates any expression (calls,
  arithmetic, attribute access) into a string. `{{` and `}}` escape to
  literal braces, and the usual backslash escapes work in the literal
  parts.
- **Dict merge operator.** `d1 | d2` returns a new dict with `d2`'s values
  winning on key conflicts. Dict equality now compares by content (same
  keys with equal values), matching Python.
- **New builtins.** `set`, `any`, `all`, `map` (returns a list),
  `filter` (returns a list; accepts `None` as a truthiness filter),
  `reversed` (returns a reversed list), `isinstance` (works with builtin
  constructors like `int`, classes, type-name strings, or tuples of those)
  and `dir` (method/attribute names for every core type, module, class or
  instance).
- **String methods.** `startswith` / `endswith` (canonical names; the old
  `starts_with` / `ends_with` remain as aliases), `title`, `capitalize`,
  `isdigit`, `isalpha`, `isalnum`, `isspace`, `splitlines`, `center` and
  `zfill`.
- **`re` module.** A compact backtracking regex engine: `findall`, `search`,
  `match`, `fullmatch`, `sub` (with optional count) and `split`, plus
  `escape`. Supported syntax: literals, `.`, character classes with ranges
  and negation, the shorthands `\d \D \w \W \s \S`, anchors `^` and
  `$`, greedy and lazy quantifiers `* + ?` and counted `{m}` `{m,}` `{m,n}`
  (on single-character atoms and on groups), and groups for grouping with
  top-level alternation via `|`. `search`/`match`/`fullmatch` return a dict
  with `match`, `start` and `end` keys (accessible as attributes), or
  `None`. Capture-group extraction is not supported in v1.2; `findall`
  returns whole matches.
- **`statistics` module.** `mean`, `median`, `mode`, `variance`, `stdev`,
  `pvariance`, `pstdev`, `harmonic_mean` and `geometric_mean`.
- **`v1.2_features.sx` example** and **`tests/test_v120.sx`** with 89
  assertions covering every item above.
- **Windows build (x86-64).** The source now compiles for Windows with any
  MinGW-w64 / LLVM-MinGW C17 toolchain: the `network` module runs on
  winsock2 (with `WSAStartup`), and portable replacements replace the glibc
  extensions (`memmem`, `vasprintf`, `getline`), `_popen`,
  `GetSystemInfo` and `_mkdir` are shimmed under `_WIN32`. The release
  ships `sxl-1.2.0-windows-x64.exe` built from this source (UCRT runtime,
  no extra DLL dependencies). The Linux build and all tests are unchanged.

### Fixed

- **`nonlocal` assignments now reach the enclosing function.** In v1.1 the
  keyword parsed but writes created a local binding, so closure counters
  never incremented. Scopes are now reference-counted and closures capture
  the defining scope chain by reference instead of copying it, which also
  gives closures Python-style late binding: they observe mutations of the
  captured variables made after the function definition.
- **`global x` assignments** write to the global scope even when the name
  does not exist yet, and plain assignments inside functions no longer
  accidentally update globals; local names shadow global ones as in Python.
- **`s[::-1]` and all slices with a step** failed to parse in v1.1 because
  `::` was lexed as a single token; colons are now always single tokens.
- **Bare `::` regression risk** removed: the unused `::` token kind is no
  longer produced by the lexer.
- Invalid regex patterns (unbalanced groups or brackets) now raise a clear
  runtime error instead of silently returning no matches.

## [1.1.0] - 2026-12-08

A medium-sized release that adds functional-programming features, expands the
collection method APIs, and introduces five new standard-library modules.

### Added

- **Lambda functions.** Anonymous one-expression functions with the syntax
  `lambda params: body`. They capture their defining environment like named
  functions and can be passed as arguments or stored in variables.
- **List comprehensions.** The syntax `[expr for target in iter if cond]`
  produces a new list, with optional `if` filters. Tuple unpacking in the
  target is supported (`[a + b for a, b in pairs]`).
- **List methods.** `extend`, `insert`, `remove`, `reverse`, `sort`, `copy`,
  `index` and `count` join the existing `append` and `pop`.
- **Dict methods.** `items` (returns a list of `(key, value)` tuples),
  `pop` (with optional default), `update`, `copy` and `contains` join the
  existing `keys`, `values` and `get`.
- **String methods.** `join`, `find`, `rfind`, `count`, `lstrip`, `rstrip`,
  `repeat` and `format` (with `{}` and `{N}` positional placeholders) join
  the existing `upper`, `lower`, `split`, `strip`, `replace`, `contains`,
  `starts_with` and `ends_with`.
- **`base64` module.** `encode` and `decode` for standard Base64.
- **`hashlib` module.** `md5`, `sha1`, `sha256` and `sha512` self-contained
  reference implementations (no external crypto dependency).
- **`subprocess` module.** `run` (capture stdout of a shell command) and
  `getenv`.
- **`datetime` module.** `now` (returns a dict of date parts) and `format`
  with `%Y %m %d %H %M %S` specifiers.
- **`csv` module.** `parse` and `stringify` with quoting support.
- **`v1.1_features.sx` example** demonstrating the new functionality.
- **31 new tests** in `tests/test_basic.sx` (53 → 84 total).

### Fixed

- String slicing with an omitted start (`s[:n]`) now returns the first `n`
  characters instead of an empty string.
- `dict.get` and `dict.pop` now correctly retain the returned value, fixing
  a use-after-free when the dict was mutated after the call.

## [1.0.0] - 2026-12-08

The first official release of SX Lang. This version delivers a complete,
working programming language with a Python-inspired syntax, a tree-walking
interpreter implemented in portable C17, and a standard library covering the
core use cases.

### Added

- **Lexer.** Hand-written, indentation-significant, with full support for
  numeric literals (decimal, hex, binary, octal, floats with exponents),
  string literals with escape decoding, line/column tracking and
  bracket-based implicit line continuation.
- **Parser.** Recursive-descent with a Pratt-style expression precedence
  ladder. Produces an arena-allocated AST. Supports the full v1 syntax:
  variables, type annotations, functions with defaults, classes with
  inheritance, if/elif/else, for, while, break, continue, pass, return,
  import, try/except/finally, raise, global, nonlocal, ternary, list/tuple/
  dict literals, indexing, slicing, attribute access and calls.
- **Evaluator.** Tree-walking interpreter with reference-counted heap
  values, scope-chain environments, closures, bound methods, class
  instantiation and method dispatch.
- **Command-line interface.** `run`, `build`, `check`, `format`, `init`,
  `test`, `benchmark`, `repl`, `clean`, `doctor`, `system`, `--version`
  and `--help` subcommands with consistent exit codes.
- **Standard library.** Built-in functions (`print`, `input`, `len`,
  `range`, `type`, `str`, `int`, `float`, `bool`, `abs`, `sum`, `min`,
  `max`, `sorted`, `enumerate`, `zip`, `list`, `dict`, `tuple`, `ord`,
  `chr`, `hex`, `open`, `exit`) plus modules: `math`, `fs`, `string`,
  `json`, `crypto` (self-contained SHA-256), `network` (HTTP/1.0 client),
  `os`, `time`, `random`, `system`, `security`.
- **Examples.** `hello`, `variables`, `functions`, `loops`, `classes` and
  `stdlib` example programs demonstrating every feature.
- **Test suite.** `tests/test_basic.sx` covering arithmetic, comparisons,
  strings, lists, dicts, tuples, control flow, functions, closures,
  classes, inheritance, builtins and standard-library modules.
- **Documentation.** Architecture overview, language reference, standard
  library reference and roadmap.

### Known limitations

- The interpreter is tree-walking; native JIT/AOT execution is on the
  roadmap for v2.0.
- Type annotations are parsed but not statically enforced.
- Closures capture by value; `global`/`nonlocal` mutation is informational.
- `network.get` supports `http://` only; HTTPS is roadmap.
- `crypto.random_bytes` uses a non-cryptographic PRNG.
- `try`/`except` catches all errors; typed exception matching is roadmap.

## [1.6.0] - 2026-12-11

### Phase 0 - measurement first

- `benchmarks/`: five workloads (fib, loop_sum, matmul, tokenize, bintree)
  with identical algorithms in SXL/C/Rust/Python, wall-clock + peak RSS +
  binary size, CSV + markdown reporting, cross-language checksums.
- Baseline committed before any optimization work.
- Fixed a real heap-corruption bug the harness exposed: list/dict index
  reads returned borrowed references while callers released them
  (use-after-free, premature frees). Both paths now retain.

### Phase 1 - typed register IR + bytecode VM

- `compiler/ir/`: register IR, HM-lite type inference, register VM.
  Unboxed i64/f64 registers; typed `List[i64]` element access; frame pool
  (zero steady-state mallocs); build-time callee resolution with registry
  patching; literal registers initialized from a prologue table.
- Transparent bail-out: functions using unsupported constructs run on the
  tree-walking evaluator unchanged. All existing tests pass unmodified.
- New flags: `--no-vm`, `--opt=N`, `--ir-stats`, `--ir-dump`.
- Speedups vs the tree-walker: fib 5.9x, loop_sum 2.7x, matmul 2.5x,
  tokenize 2.8x, bintree 2.0x. Beats CPython on loop_sum (5.6x), matmul
  (2.2x), tokenize (1.1x); parity on fib. fib peak RSS 925 MB -> 12.6 MB.

### Phase 2 - IR optimization passes

- `compiler/ir/opt.c`: constant folding (prologue constants only), DCE
  (file-aware global register ids), CSE in straight-line regions,
  strength reduction (x * 2^k -> x << k), inlining of small straight-line
  functions with i64 params. Toggleable via `--opt=0..3`, default 3.
- LICM: intentionally not implemented as a general pass (see opt.c) -
  the prologue literal table covers the dominant case.

### Not yet done (honest list, tracked for 1.6.1+)

- Phase 3 (LLVM/Cranelift backend, JIT): not started - decision doc pending.
- Phase 4 (ownership/borrow checker, arena primitives, native refcounting):
  not started in this iteration.
- Phases 5-7 (concurrency, ADTs/traits, package manager, LSP): not started.

## v1.41.0 — OOP completion + Terminal UI system (2026-12-26)

### OOP
- class data attributes readable through instances (the v1.40 gate bound
  every class-env value as a method; `a.legs` printed `<bound method>`)
- `__str__` support: `print`/`str` render instances via the class's
  `__str__` on every backend (evaluator, VM, JIT, AOT); non-string
  results fall back to the structural form; recursion-guarded
- `__eq__` override: `==`/`!=`/`in` honor a class-defined `__eq__`
- `hasattr`/`getattr(obj, name[, default])` builtins (duck typing)
- `isinstance` walks the base chain (Python semantics)
- `type(instance)` reports the real class name on the IR path too
  (synthetic class node in `sxl_rt_new_class`)
- `super()` resolves inside methods called through the VM/JIT fallback:
  `__class__` is now injected in `sxl_rt_call_value`, and IR-built
  classes carry the defining class on their methods
- fix: `__init__` was borrowed-then-released in `sxl_rt_call_value` —
  the second instantiation of a class could read freed memory
  (ASan-confirmed use-after-free)
- fix (pre-existing, exposed by ui_kit): the generator/bigint-literal
  scanners read the wrong union member for `AST_UNARY` — the opcode enum
  was dereferenced as a node pointer, so any `not x` inside a def could
  segfault

### Terminal UI
- new `tui` builtin module: double-buffered cell renderer with diff
  flush (only changed cells hit the terminal), 16+256 colors, text
  attributes, 4 border styles, raw-mode key decoding (arrows, F-keys,
  ctrl/alt, UTF-8), and a headless driver (`SXL_TUI_HEADLESS=1` or no
  tty: deterministic 80x24 grid + injectable key queue + `screen_text()`)
- new `ui_kit` widget library (pure SXL, classes + super + polymorphic
  dispatch): Label, Panel, Button, Input, List, ProgressBar, App with a
  focus ring that sees through nested containers
- `tui` is marked I/O-impure in the lowering gate: defs calling it stay
  on the evaluator (like `fs`), so deopt replays never repeat UI calls
- the side-effect gate is now class-aware: pure module namespaces
  (string/math/re/statistics) lower again, `fs`/`tui` never do
- AOT policy flag: `sxl build` lowers global-state writes (its deopt
  replay is a fresh evaluator), `run`/`--jit` stay strict — restores
  AOT builds of test_v119/test_v120 while keeping run-mode exactness

### Tests
- tests/test_v147_oop.sx (34) and tests/test_v147_tui.sx (49) added to
  `make test`; the UI suite is CI-safe headless; full `make test` green

## v1.42.0 — Windows live TUI + mouse events + new widgets (2026-12-27)

### Terminal UI
- **Windows 10+ live console**: tui now runs the same ANSI/VT code path
  on Windows via ENABLE_VIRTUAL_TERMINAL_PROCESSING +
  ENABLE_VIRTUAL_TERMINAL_INPUT (raw keys, UTF-8 output code page,
  GetConsoleScreenBufferInfo resize tracking, Sleep-based waits); any
  failed capability check unwinds into the headless driver. Fixes the
  v1.41.0 gap where Windows was headless-only.
- **Mouse events (POSIX)**: `tui.mouse(True/False)` toggles SGR mouse
  tracking (?1000/?1006); poll_key returns
  {type:"mouse", action:"click"/"release"/"scroll", button, x, y}
  with 0-based cell coordinates (buttons 0-2, wheel = scroll 0/1).
- **App mouse dispatch**: clicks route to the topmost widget containing
  the point (reverse draw order), focus it when focusable, then handle;
  scroll events are ignored by default.
- **New widgets**: Checkbox (space/Enter/click toggles, draws [x]/[ ])
  and RadioGroup (Up/Down/Home/End, Enter/click fires on_select, draws
  (o)/( )).
- shared key decoder un-gated from the Unix build so the Windows VT
  input path uses the identical grammar; 0x08 = Backspace (Windows)
- widget handlers read event type via getattr default (tolerates
  hand-built key dicts without a type field)

### Build
- build_win script now extracts the source list from the Makefile SRC
  block dynamically (the v1.41.0 tui.c insertion had pushed main.c out
  of its hardcoded 45-62 line window; WinMain link errors)
- re-lands the v1.41.0 mingw fix (unistd.h outside the _WIN32 guard)
  in the repo - it was in the released exe but missed the source archive

### Tests
- tests/test_v148.sx (38 checks): mouse handling for Button/List/
  Checkbox/RadioGroup, App dispatch through nested panels, draw forms.
  Full make test green (92 PASS suites).

## v1.43.0 — Table/Modal/MenuBar widgets + render row-skip (2026-12-27)

### Terminal UI
- render: a whole unchanged row now costs one vector-friendly memcmp
  instead of a per-cell scan; output verified byte-identical on a live
  pty run (first end-to-end live-path verification, 80x24)
- Table widget: even column split, bold header over a box separator,
  keyboard scrolling (Up/Down/PageUp/PageDown/Home/End) + row click,
  on_select via Enter/click, current_row()
- Modal: centered overlay Panel with show/hide/center
- MenuBar: REVERSE bar, dropdown per title, keyboard + mouse handling,
  on_select exposing .cur/.item
- App: overlay draw pass — is_overlay widgets (MenuBar, Modal) paint
  after everything else so dropdowns and dialogs sit on top

### Tests
- tests/test_v149.sx (46 checks): the new widgets' draw forms, scroll
  clamping, clip truncation, modal centering/overlay order, the menu
  open/select/close flows via keys and mouse. make test green (93 PASS).

## v1.44.0 — Windows console mouse/keyboard rework + ScrollBar (2026-12-27)

### Terminal UI
- Windows input rework: ReadConsoleInputW records (KEY_EVENT +
  MOUSE_EVENT) replace the VT input mode - the classic console gets
  mouse support (press/wheel mapped to the SGR conventions) and the
  keyboard works without the Windows 10 VT input; navigation and
  F1-F12 via the virtual key codes, alt+letter encoded like Unix
  (MOD_ALT<<21), alt/ctrl/shift-free chars via UnicodeChar; raw mode
  disables QUICK_EDIT so the console does not swallow clicks
- ScrollBar widget: bound to a Table (trough + proportional thumb);
  click paging above/below the thumb via the App mouse dispatch
  without stealing focus

### Tests
- tests/test_v150.sx (25 checks): the thumb geometry/movement, click
  paging, no-op cases, everything-visible full thumb, the App dispatch
  integration. make test green (94 PASS).

## v1.45.0 — mouse drag + wheel routing + resize hook (2026-12-27)

### Terminal UI
- decode: SGR 1002 button-event tracking enabled (POSIX) and the
  Windows MOUSE_MOVED records mapped - motion with a held button is
  now the "drag" action (3); the stale "ReadConsoleInputW not wired"
  comment fixed
- App._mouse: drag and wheel events route to the topmost widget over
  the pointer without stealing focus; widgets ignore what they do not
  handle
- ScrollBar: thumb drag centers the thumb on the pointer and maps to
  src.top with the selection kept in view
- Table: wheel up/down moves the selection one row; pointer events now
  require visibility only, keyboard still requires focus
- App.on_resize hook + overlay re-center on resize; tui.set_size(w, h)
  overrides the headless grid size for layout tests (live size always
  comes from the tty)

### Tests
- tests/test_v151.sx (21 checks): the wheel routing and selection,
  the scrollbar thumb drag/clamping, the drag no-ops, the resize hook
  firing/re-center/no-spurious-fire, the grid resize. make test green
  (95 PASS).
