# SX Lang Changelog

All notable changes to SX Lang are documented in this file. The format is
based on [Keep a Changelog](https://keepachangelog.com/) and the project
adheres to [Semantic Versioning](https://semver.org/).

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
