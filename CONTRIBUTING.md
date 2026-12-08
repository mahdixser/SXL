# Contributing to SX Lang

Thank you for your interest in improving SX Lang. This document describes how
to set up a development environment, run the test suite, and submit changes.

## Development environment

You need a C17 compiler (`gcc` or `clang`) and `make`. There are no other
dependencies.

```bash
git clone https://github.com/mahdixser/SXL.git
cd SXL
git checkout v1.0.0      # the source lives on version branches
make
./sxl --version
```

## Running the tests

```bash
make test
```

Or run an individual test file:

```bash
./sxl test tests/test_basic.sx
```

The test runner exits non-zero if any test fails.

## Building with AddressSanitizer

Memory safety is a first-class concern. Before submitting changes that touch
the evaluator, build with ASan and run the test suite:

```bash
cc -std=c17 -D_GNU_SOURCE -g -fsanitize=address -fno-omit-frame-pointer \
   -O0 -Wall -Wno-unused-parameter \
   -Icompiler -Icompiler/lexer -Icompiler/ast -Icompiler/parser \
   -Icompiler/semantic -Itools/sxl \
   -o sxl_asan \
   compiler/lexer/lexer.c compiler/ast/ast.c compiler/parser/parser.c \
   compiler/semantic/eval.c tools/sxl/main.c -lm -lrt
./sxl_asan tests/test_basic.sx
```

The test suite must pass with no ASan errors (leaks are acceptable for the
CLI use case).

## Code style

- C17, four-space indentation, K&R braces.
- Every non-trivial function gets a comment explaining what it does and why.
- File headers summarise the module's purpose and design.
- Match the style of the surrounding code.

## Submitting changes

1. Open an issue describing the change you intend to make.
2. Fork the repository and create a branch from the relevant version branch
   (or `main` for documentation-only changes).
3. Make your changes, including tests for any new functionality.
4. Ensure `make test` passes and the ASan build is clean.
5. Open a pull request referencing the issue.

## Versioning and branches

- `main` carries documentation and release notes only.
- Each release `vX.Y.Z` has a dedicated branch carrying the full source.
- Source code never lands on `main`.

## Security-sensitive contributions

The `crypto` and `security` modules must never introduce proprietary
cryptographic algorithms, malware-generation functionality, credential-theft
systems, stealth mechanisms, unauthorised exploitation automation,
persistence mechanisms, or security-control evasion features. Defensive
security, auditing, secure networking and controlled research environments
only.
