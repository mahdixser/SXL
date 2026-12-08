# SX Lang Changelog

All notable changes to SX Lang are documented in this file. The format is
based on [Keep a Changelog](https://keepachangelog.com/) and the project
adheres to [Semantic Versioning](https://semver.org/).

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
