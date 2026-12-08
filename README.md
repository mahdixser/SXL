# SX Lang (SXL)

> Python-inspired syntax. Native execution. Built for systems, performance and security.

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
  `crypto`, `network`, `os`, `time`, `random`, `system`, `security` ship in
  the box.
- **Classes and inheritance.** Object-oriented programming with constructors,
  methods, attributes and single inheritance.
- **Closures and first-class functions.** Functions capture their defining
  environment and can be passed around as values.
- **Helpful errors.** Source locations, readable messages and clear
  diagnostics for lexical, syntax and runtime errors.

## Quick start

Build the `sxl` binary with any C17 compiler:

```bash
make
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
```

## Command-line interface

```bash
sxl main.sx                       # run a program (default)
sxl run main.sx --release         # run with optimisation hint
sxl build main.sx                 # ahead-of-time build (roadmap)
sxl check main.sx                 # parse and report, no execution
sxl format main.sx                # emit the source (basic formatter)
sxl init my_project               # scaffold a new project
sxl test tests/test_basic.sx      # run a test file
sxl benchmark main.sx             # time a program
sxl repl                          # interactive read-eval-print loop
sxl clean                         # remove build artifacts
sxl --version
sxl --help
```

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
    examples/          hello, variables, functions, loops, classes, stdlib
    tests/             test_basic.sx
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
