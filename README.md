# SX Lang (SXL)

> Python-inspired syntax. Native execution. Built for systems, performance and security.

**Current release: v1.26.0** (2026-12-22) - changes in [CHANGELOG.md](CHANGELOG.md); each release's exact tree ships as its `src/vX.Y.Z` branch and the `SXLSRC-x.y.z.zip` asset on its GitHub release.

SX Lang is a general-purpose programming language with a Python-like surface
syntax, a tree-walking interpreter implemented in portable C, and a built-in
standard library covering math, filesystem access, JSON, cryptography,
networking, OS introspection and defensive security tooling.

This repository hosts the official SXL toolchain. The `main` branch carries
documentation and release notes only; the full source code for each release
lives on a dedicated version branch (for example `v1.0.0`) and is also
attached to the matching GitHub release as a source archive.

## Highlights

- **Readable syntax.** No semicolons, no header files, no boilerplate. Hello
  World is a single line: `print("Hello World")`.
- **Type inference with optional annotations.** Let the compiler infer, or
  spell out the type when it matters: `age: i32 = 25`.
- **Cross-platform.** Builds and runs on Linux and Windows with a single C17
  compiler. No external runtime dependencies.
- **Comprehensive standard library.** `math`, `fs`, `string`, `json`,
  `crypto`, `network`, `os`, `time`, `random`, `system`, `security`,
  `base64`, `hashlib`, `subprocess`, `datetime`, `csv`, `re` and
  `statistics` ship in the box.
- **Sets, unpacking and f-strings.** Set algebra with `| & - ^`, tuple
  unpacking (`a, b = b, a`), step slicing (`s[::-1]`) and interpolated
  f-strings (`f"hi {name}"`).
- **Classes and inheritance.** Object-oriented programming with constructors,
  methods, attributes and single inheritance.
- **Closures and first-class functions.** Functions capture their defining
  scope by reference (Python-style late binding) and work together with
  `nonlocal` and `global`.
- **Helpful errors.** Source locations, readable messages and clear
  diagnostics for lexical, syntax and runtime errors.

## Quick start

Build the `sxl` binary with any C17 compiler:

```bash
make
```

Install it onto your system PATH (works from any directory afterwards, like
`python`):

```bash
./sxl install
```

The installer detects an existing SXL first: same version offers
reinstall/keep, an **older** version offers **update**, a newer one offers
keep/downgrade. It never needs admin rights (`~/.local/bin` + shell rc files
on Linux, `%LOCALAPPDATA%\Programs\SXL` + the user PATH registry entry on
Windows). Check what is installed without changing anything:

```bash
./sxl install --status
./sxl uninstall --yes
```

Run a program:

```bash
./sxl examples/hello.sx
```

Or use the explicit `run` subcommand:

```bash
./sxl run examples/functions.sx
```

## A taste of the language

```python
# Hello World, no imports required.
print("Hello World")

# Variables with inference and optional annotations.
name = "SX Lang"
version: i32 = 1
speed: f64 = 100.5

# Functions, default arguments and recursion.
def factorial(n):
    if n <= 1:
        return 1
    return n * factorial(n - 1)

print("5! =", factorial(5))

# Classes with inheritance.
class Animal:
    def __init__(self, name):
        self.name = name
    def speak(self):
        print(self.name, "makes a sound")

class Dog(Animal):
    def speak(self):
        print(self.name, "barks")

Dog("Rex").speak()

# Standard library.
import math
import json
import crypto
import hashlib
import datetime

print("sqrt(25) =", math.sqrt(25))
data = json.parse('{"greeting": "hello"}')
print(data["greeting"])
print("sha512:", hashlib.sha512("hello")[:16], "...")

# Lambda functions and list comprehensions (v1.1).
square = lambda x: x * x
evens = [n for n in range(10) if n % 2 == 0]
print("squares of evens:", [square(n) for n in evens])

# Datetime formatting.
print("today:", datetime.format("%Y-%m-%d"))

# Sets, unpacking and f-strings (v1.2).
seen = {1, 2, 3} | {3, 4}
first, second = 2, 1
first, second = second, first
print("unique:", seen, "swapped:", f"{first}>{second}")

# Step slicing and higher-order builtins.
xs = [0, 1, 2, 3, 4, 5]
print("reversed:", xs[::-1], "evens:", filter(lambda n: n % 2 == 0, xs))

# Regular expressions and statistics.
import re
import statistics
print("digits:", re.findall("[0-9]+", "abc 123 def 45"))
print("mean:", statistics.mean([2, 4, 4, 5, 5, 7, 9]))
```

## Command-line interface

```bash
sxl main.sx                       # run a program (default)
sxl run main.sx --release         # run with optimisation hint
sxl run main.sx --jit             # run on the x86-64 JIT (typed numeric
                                  #   functions execute as machine code;
                                  #   unsupported ones stay on the VM)
sxl run main.sx --ir-stats        # show [ir]/[jit] compilation stats
sxl build main.sx                 # ahead-of-time build to a native binary
sxl check main.sx                 # parse and report, no execution
sxl format main.sx                # emit the source (basic formatter)
sxl init my_project               # scaffold a new project
sxl test tests/test_basic.sx      # run the v1.0-1.1 test suite
sxl test tests/test_v120.sx       # run the v1.2 test suite
sxl benchmark main.sx             # time a program
sxl repl                          # interactive read-eval-print loop
sxl clean                         # remove build artifacts
sxl install                       # install the sxl command onto the PATH
sxl install --status              # show installed version, change nothing
sxl install --replace             # non-interactive update/replace
sxl uninstall                     # remove the installed sxl from PATH
sxl --version
sxl --help
```

### Execution paths (v1.9.0)

The same program runs through three backends with byte-identical output:

- **Interpreter / register VM** (default). Typed functions lower to a
  register IR (`--ir-dump` to inspect); everything else tree-walks.
- **x86-64 JIT** (`--jit`). Since v1.9.0 the JIT covers the full IR:
  float math, integer division/modulo, function calls and recursion all
  compile to machine code at load time, and the remaining dynamic ops
  (list building, `len`, print, ...) drop to a per-op helper that runs
  the exact interpreter semantics. About 6x faster than the VM on the
  arithmetic + call-heavy workload.
- **AOT native** (`sxl build`). Emits C and compiles it with
  `cc -O2 -fwrapv`; roughly 27x faster than the VM on the same workload.

## Project layout

```
SX-Lang/
    compiler/
        common.h
        lexer/         lexer.h, lexer.c
        ast/           ast.h, ast.c
        parser/        parser.h, parser.c
        semantic/      eval.h, eval.c, builtins.inc
    tools/
        sxl/           main.c            # CLI entry point
    examples/          hello, variables, functions, loops, classes, stdlib,
                       v1.1_features, v1.2_features
    tests/             test_basic.sx, test_v120.sx
    documentation/     architecture, language reference, roadmap
    Makefile
    README.md
    LICENSE
```

## Documentation

- [Architecture overview](documentation/ARCHITECTURE.md)
- [Language reference](documentation/LANGUAGE.md)
- [Standard library reference](documentation/STDLIB.md)
- [Roadmap](documentation/ROADMAP.md)

## Versioning

SXL follows `MAJOR.MINOR.PATCH`:

- **MAJOR** for very large changes.
- **MINOR** for medium changes.
- **PATCH** for small changes.

Each release gets its own `vX.Y.Z` branch carrying the full source and a
GitHub release with the built binary and a `SXLSRC-X.Y.Z.zip` source archive.

## License

SX Lang is released under the MIT License. See [LICENSE](LICENSE).
