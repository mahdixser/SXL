# SX Lang Standard Library Reference

The SXL standard library ships with the toolchain. Modules are imported with
`import name`. The built-in functions listed first are available without any
import.

## Built-in functions

### `print(*args)`
Prints all arguments separated by spaces, followed by a newline.

### `input(prompt = "")`
Prints the prompt (if given) and reads one line from stdin, without the
trailing newline.

### `len(x)`
Returns the length of a string, list, tuple, dict or range.

### `range(stop)` / `range(start, stop)` / `range(start, stop, step)`
Returns a lazy range object usable in `for` loops and `len`.

### `type(x)`
Returns a string describing the type of `x` (`"int"`, `"string"`, `"list"`,
`"dict"`, `"function"`, `"class"`, `"instance"`, ...).

### `str(x)` / `repr(x)`
Returns the string form of `x`. `repr` produces a debug-style form (strings
are quoted, escapes shown).

### `int(x)` / `float(x)` / `bool(x)`
Converts `x` to the named type.

### `abs(x)`
Returns the absolute value of a number.

### `sum(iterable, start = 0)`
Returns the sum of all elements plus `start`.

### `min(*args)` / `max(*args)`
Returns the smallest/largest argument, or the smallest/largest element of a
single iterable argument.

### `sorted(iterable)`
Returns a new list containing the elements of the iterable in ascending
order.

### `enumerate(iterable, start = 0)`
Returns a list of `(index, item)` tuples.

### `zip(*iterables)`
Returns a list of tuples, the i-th tuple containing the i-th element of each
iterable. Stops when the shortest iterable is exhausted.

### `set(iterable)` (v1.2)

Builds a set (unordered, deduplicated) from any iterable. Sets support the
algebra operators `| & - ^`, membership tests and the methods listed in the
language reference.

### `any(iterable)` / `all(iterable)` (v1.2)

`any` is true when at least one element is truthy; `all` is true when every
element is. Both are false/true respectively on empty iterables.

### `map(fn, iterable)` / `filter(fn, iterable)` / `reversed(iterable)` (v1.2)

`map` applies `fn` to every element and returns a list. `filter` keeps the
elements for which `fn` returns a truthy value (`None` as `fn` keeps the
truthy elements) and returns a list. `reversed` returns a reversed list.

### `isinstance(value, type)` (v1.2)

Type check. `type` may be a builtin constructor (`int`, `str`, `list`, ...),
a class, a type-name string, or a tuple of any of those.

### `dir(value)` (v1.2)

Returns the list of method/attribute names for the value: builtin methods
for core types, and scope names for modules, classes and instances.

### `list(iterable)` / `tuple(iterable)` / `dict(iterable)`
Construct the named collection from an iterable.

### `ord(c)` / `chr(n)`
`ord` returns the code point of a single-character string. `chr` returns a
single-character string for a code point.

### `hex(n)`
Returns the hex string of an integer, e.g. `"0xff"`.

### `exit(code = 0)`
Exits the process with the given code.

## `math`

Mathematical functions. Angles for trig functions are in radians.

| Function      | Description                          |
|---------------|--------------------------------------|
| `math.sqrt(x)`| Square root                          |
| `math.pow(a,b)`| `a` raised to the power `b`         |
| `math.sin(x)` | Sine                                 |
| `math.cos(x)` | Cosine                               |
| `math.tan(x)` | Tangent                              |
| `math.asin(x)`| Arc sine                             |
| `math.acos(x)`| Arc cosine                           |
| `math.atan(x)`| Arc tangent                          |
| `math.log(x)` | Natural logarithm                    |
| `math.log2(x)`| Base-2 logarithm                     |
| `math.log10(x)`| Base-10 logarithm                   |
| `math.exp(x)` | `e` raised to `x`                    |
| `math.floor(x)`| Floor                               |
| `math.ceil(x)`| Ceiling                              |
| `math.abs(x)` | Absolute value                       |
| `math.factorial(n)`| Integer factorial               |
| `math.pi`     | 3.141592653589793...                 |
| `math.e`      | 2.718281828459045...                 |

## `fs` (also importable as `filesystem`)

Filesystem operations.

| Function             | Description                                  |
|----------------------|----------------------------------------------|
| `fs.read(path)`      | Read a file as a string                      |
| `fs.write(path, s)`  | Write a string to a file, replacing contents |
| `fs.append(path, s)` | Append a string to a file                    |
| `fs.exists(path)`    | Return `True` if the path exists             |
| `fs.delete(path)`    | Delete a file; return `True` on success      |
| `fs.mkdir(path)`     | Create a directory                           |
| `fs.list(path)`      | List directory entries as a list of strings  |

## `string`

String utility functions.

| Function                       | Description                          |
|--------------------------------|--------------------------------------|
| `string.upper(s)`              | Uppercase                            |
| `string.lower(s)`              | Lowercase                            |
| `string.split(s, sep)`         | Split `s` on `sep`                   |
| `string.replace(s, a, b)`      | Placeholder; prefer `s.replace(a,b)` |
| `string.contains(s, sub)`      | Membership test                      |
| `string.trim(s)`               | Strip leading/trailing whitespace    |

String methods on values are also available: `s.upper()`, `s.lower()`,
`s.split(sep)`, `s.strip()`, `s.replace(a, b)`, `s.contains(sub)`,
`s.starts_with(sub)`, `s.ends_with(sub)`.

## `json`

JSON parsing and serialisation.

| Function            | Description                              |
|---------------------|------------------------------------------|
| `json.parse(s)`     | Parse a JSON string into SXL values      |
| `json.stringify(v)` | Serialise an SXL value to a JSON string  |

Objects become dicts, arrays become lists, `true`/`false`/`null` become
`True`/`False`/`None`.

## `crypto`

Cryptographic primitives. The SHA-256 implementation is self-contained (no
external crypto dependency).

| Function                  | Description                                    |
|---------------------------|------------------------------------------------|
| `crypto.sha256(s)`        | Hex SHA-256 digest of a string                 |
| `crypto.random_bytes(n)`  | `n` pseudo-random bytes (xorshift; not secure) |

`crypto.random_bytes` uses a non-cryptographic PRNG. It is suitable for
testing, simulations and non-adversarial use. A CSPRNG is on the roadmap.

## `network`

Networking primitives.

| Function             | Description                                       |
|----------------------|---------------------------------------------------|
| `network.get(url)`   | HTTP/1.0 GET; returns `{"status": int, "text": str}` |
| `network.interfaces()`| Returns a list of `{"name": str, "ip": str}` dicts |

`network.get` supports `http://` URLs. HTTPS is on the roadmap.

## `os`

Operating-system interfaces.

| Function             | Description                              |
|----------------------|------------------------------------------|
| `os.platform()`      | `"linux"` or `"windows"`                 |
| `os.cpu_count()`     | Number of online CPUs                    |
| `os.environment(name)`| Value of an environment variable, or None |
| `os.system(cmd)`     | Run a shell command; return exit status  |
| `os.cwd()`           | Current working directory                |
| `os.exit(code)`      | Exit the process                         |

## `time`

Time utilities.

| Function         | Description                                   |
|------------------|-----------------------------------------------|
| `time.now()`     | Unix timestamp as a float                     |
| `time.sleep(s)`  | Sleep for `s` seconds (float accepted)        |

## `random`

Pseudo-random number generation (xorshift128+).

| Function                  | Description                              |
|---------------------------|------------------------------------------|
| `random.int(a, b)`        | Random integer in `[a, b]` inclusive     |
| `random.int(b)`           | Random integer in `[0, b)`               |
| `random.float()`          | Random float in `[0, 1)`                 |
| `random.seed(n)`          | Seed the generator                       |

## `system`

System introspection.

| Function            | Description                                  |
|---------------------|----------------------------------------------|
| `system.arch()`     | `"x86_64"` or `"arm64"`                      |
| `system.features()` | List of detected CPU features (e.g. `sse2`)  |
| `system.platform()` | Same as `os.platform()`                      |
| `system.cpu_count()`| Same as `os.cpu_count()`                     |

## `security`

Defensive security utilities.

| Function                  | Description                                                |
|---------------------------|------------------------------------------------------------|
| `security.hash_file(path)`| Returns `{"sha256": str, "size": int, "path": str}`        |
| `security.inspect_tls(host)`| Stub returning a defensive TLS inspection report         |

`security` is designed for **defensive** use: file integrity verification,
audit automation, and authorised inspection of systems you own or are
explicitly authorised to test. It does not provide offensive capability.

## `base64` (v1.1)

Standard Base64 encoding and decoding.

| Function              | Description                          |
|-----------------------|--------------------------------------|
| `base64.encode(s)`    | Encode a string to Base64            |
| `base64.decode(s)`    | Decode a Base64 string               |

## `hashlib` (v1.1)

Hash functions. All implementations are self-contained (no external crypto
dependency) and return hex digests.

| Function            | Description                              |
|---------------------|------------------------------------------|
| `hashlib.md5(s)`    | MD5 digest (32 hex chars)                |
| `hashlib.sha1(s)`   | SHA-1 digest (40 hex chars)              |
| `hashlib.sha256(s)` | SHA-256 digest (64 hex chars)            |
| `hashlib.sha512(s)` | SHA-512 digest (128 hex chars)           |

## `subprocess` (v1.1)

Run external commands and access the process environment.

| Function                | Description                                          |
|-------------------------|------------------------------------------------------|
| `subprocess.run(cmd)`   | Run a shell command; returns `{"exit": int, "output": str}` |
| `subprocess.getenv(name)`| Return the value of an environment variable, or None |

## `datetime` (v1.1)

Date and time utilities based on the local time zone.

| Function                | Description                                          |
|-------------------------|------------------------------------------------------|
| `datetime.now()`        | Returns a dict with `year`, `month`, `day`, `hour`, `minute`, `second`, `weekday`, `timestamp` |
| `datetime.format(spec)` | Format the current time. Specifiers: `%Y %m %d %H %M %S` |

## `csv` (v1.1)

CSV parsing and serialisation with RFC 4180-style quoting.

| Function                | Description                                          |
|-------------------------|------------------------------------------------------|
| `csv.parse(s, delim=",")` | Parse a CSV string into a list of rows (each a list of strings) |
| `csv.stringify(rows, delim=",")` | Serialise a list of rows to a CSV string     |

## `re` (v1.2)

Regular expressions via a compact backtracking engine. Supported syntax:
literals, `.` (any character except newline), character classes
`[a-z0-9_]` with ranges, negation (`[^...]`) and the shorthands
`\d \D \w \W \s \S`, other backslash escapes as literal characters,
anchors `^` and `$`, greedy and lazy quantifiers (`*`, `+`, `?`, `{m}`,
`{m,}`, `{m,n}`, each optionally followed by `?` for lazy) on
single-character atoms and on groups, and groups `(...)` for grouping with
top-level alternation via `|`. Capture groups are not extracted in v1.2;
`findall` returns whole matches.

Match results are dicts with `match`, `start` and `end` keys, accessible
either as `m["match"]` or `m.match`.

| Function                        | Description                                      |
|---------------------------------|--------------------------------------------------|
| `re.findall(pattern, s)`        | All matches as a list of strings                 |
| `re.search(pattern, s)`         | First match anywhere, or None                    |
| `re.match(pattern, s)`          | Match anchored at the start, or None             |
| `re.fullmatch(pattern, s)`      | The whole string must match, or None             |
| `re.sub(pattern, repl, s, n)`   | Replace matches with `repl`; `n` limits the count (default: all) |
| `re.split(pattern, s)`          | Split at matches                                 |
| `re.escape(s)`                  | Escape all regex metacharacters                  |

## `statistics` (v1.2)

Descriptive statistics over a list of numbers.

| Function                        | Description                                      |
|---------------------------------|--------------------------------------------------|
| `statistics.mean(data)`         | Arithmetic mean                                  |
| `statistics.median(data)`       | Middle value (average of the two middles)        |
| `statistics.mode(data)`         | Most frequent value                              |
| `statistics.variance(data)`     | Sample variance (n-1 denominator)                |
| `statistics.stdev(data)`        | Sample standard deviation                        |
| `statistics.pvariance(data)`    | Population variance (n denominator)              |
| `statistics.pstdev(data)`       | Population standard deviation                    |
| `statistics.harmonic_mean(data)`| Harmonic mean                                    |
| `statistics.geometric_mean(data)` | Geometric mean                                 |

## `threading` (v1.28)

Real OS threads under a global interpreter lock (GIL), the same model as
CPython: the interpreter (evaluator, VM, JIT) holds one process-wide lock
while running SXL code and releases it at blocking points - `time.sleep`,
`thread.join`, `lock.acquire`, subprocess waits and network reads - so
I/O-bound threads overlap while CPU-bound code stays serialized and
memory-safe. Works in `sxl run` and in standalone `sxl build` binaries.

| Function / method              | Description                                      |
|--------------------------------|--------------------------------------------------|
| `threading.spawn(fn, *args)`   | Start `fn(*args)` on a new OS thread; returns a thread handle |
| `threading.start_new_thread(fn, *args)` | Alias of `spawn`                       |
| `threading.Lock()`             | Create a mutual-exclusion lock                   |
| `threading.active_count()`     | Number of threads that have not finished yet     |
| `threading.yield_now()`        | Cooperatively hand the GIL to another thread     |
| `t.join([timeout])`            | Wait for the thread; with a timeout returns `True` when it finished |
| `t.result()`                   | Join, then return the thread's return value (re-raises a thread error) |
| `t.is_alive()`                 | `True` while the thread body is still running    |
| `lk.acquire([blocking])`       | Take the lock (waits); `acquire(False)` tries and returns `True`/`False` |
| `lk.release()`                 | Release the lock                                 |
| `lk.locked()`                  | `True` when the lock is currently held           |

A thread body that raises stores the error; `t.result()` re-raises it at
the join site. Threads still running when the program ends are joined
before exit, like Python's non-daemon threads. The `--arena` scratch
allocation is disabled automatically for runs that use threads or
coroutines (a fiber can suspend inside an arena scope, which a single
process-wide arena cannot represent).

## `asyncio` (v1.28)

Stackful coroutines: calling an `async def` function creates a coroutine
object without running it; `await` suspends the current coroutine until
the awaited child completes; `asyncio.run()` drives the event loop on
real fibers (ucontext on POSIX, Win32 fibers on Windows). Sync code keeps
its full native VM/JIT speed - async function bodies bail IR lowering and
run on the evaluator inside their fibers, and `sxl build` rejects async
functions with a loud diagnostic instead of silently wrong native code.

| Function                       | Description                                      |
|--------------------------------|--------------------------------------------------|
| `asyncio.run(coro)`            | Run the event loop until the coroutine finishes; returns its result |
| `asyncio.sleep(t)`             | Awaitable that suspends the caller for `t` seconds; `sleep(0)` yields |
| `asyncio.gather(*coros)`       | Awaitable completing when all children finish; results in argument order; first child error propagates |
| `asyncio.spawn(coro)` / `asyncio.Task(coro)` | Fire-and-forget: schedule a task now, get the coroutine back |

`await` is only valid inside `async def` bodies. An awaited coroutine
error re-raises at the await site and is catchable with `try/except`.
Coroutines that are created but never awaited produce a warning and fail
their awaiter with `coroutine was never awaited`; a genuine await cycle
fails the loop with `event loop stalled`. `async for` / `async with` are
not part of this release.

## `compression` (v1.30)

Hand-rolled DEFLATE (RFC 1951) + gzip container (RFC 1952), zero
dependencies, byte buffers are strings (binary-safe). Cross-validated
against the system zlib in both directions.

| Function                       | Description                                      |
|--------------------------------|--------------------------------------------------|
| `compression.gzip(data)`       | Compress to a gzip stream (deterministic, MTIME=0) |
| `compression.gunzip(bytes)`    | Decompress gzip; validates CRC32 + ISIZE, raises on corrupt input |
| `compression.deflate(data)`    | Raw DEFLATE stream (fixed-Huffman LZ77, 32 KiB window) |
| `compression.inflate(bytes)`   | Full inflate: stored, fixed and dynamic blocks |
| `compression.crc32(bytes)`     | CRC-32 (polynomial 0xEDB88320)                   |
