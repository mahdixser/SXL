# SX Lang Architecture

This document describes the internal architecture of the SX Lang (SXL)
toolchain. It is intended for contributors who want to understand how the
compiler pipeline is organised, how the runtime represents values, and how
the standard library is wired in.

## Design goals

1. **Correctness first.** A native JIT is the long-term goal, but a broken
   interpreter is worse than a slow one. v1.0.0 ships a complete, tested
   tree-walking interpreter that runs the full language surface.
2. **Portability.** The whole toolchain is portable C17 with no external
   dependencies. It builds on Linux and Windows with a single compiler
   invocation.
3. **Readability.** The compiler is structured as a classic pipeline
   (lexer → parser → AST → evaluator) so each stage is a self-contained C
   file that can be read and audited independently.

## Compiler pipeline

```
Source code
    │
    ▼
┌──────────────┐
│   Lexer      │  compiler/lexer/lexer.c
│              │  Source text → token stream
│              │  - indentation-significant (emits INDENT/DEDENT)
│              │  - numbers, strings, operators, keywords
│              │  - line/column tracking for diagnostics
└──────┬───────┘
       │ tokens
       ▼
┌──────────────┐
│   Parser     │  compiler/parser/parser.c
│              │  Token stream → AST
│              │  - recursive descent + Pratt-style precedence ladder
│              │  - one function per grammar rule
│              │  - arena-allocated AST nodes
└──────┬───────┘
       │ AST
       ▼
┌──────────────┐
│  Evaluator   │  compiler/semantic/eval.c
│              │  AST → execution
│              │  - tree-walking interpreter
│              │  - refcounted heap values
│              │  - scope-chain environments
│              │  - builtin functions and stdlib modules
└──────────────┘
```

## Lexer

The lexer (`compiler/lexer/lexer.c`) is a single forward scan over the source
text. It produces a growable array of `SxlToken` values, each carrying its
kind, source location and (for literals) its decoded payload.

Key design points:

- **Indentation handling.** Python-style blocks are supported by tracking a
  stack of indentation levels and emitting `INDENT` and `DEDENT` tokens at
  the start of each logical line. The parser therefore never has to look at
  whitespace again. Tabs are rejected as indentation to avoid the classic
  mixed-tabs-and-spaces ambiguity.
- **Implicit line continuation.** Inside `()`, `[]` and `{}` brackets,
  newlines are skipped rather than emitted, so multi-line expressions parse
  naturally.
- **String escapes.** `\n`, `\t`, `\r`, `\\`, `\"`, `\'`, `\0`, `\xNN` and
  `\uNNNN` are decoded at lex time, so the parser and evaluator only ever
  see the final byte sequence.
- **Numeric literals.** Decimal, hex (`0x`), binary (`0b`) and octal (`0o`)
  integers, plus floats with exponents, are all supported. Underscore
  separators (`1_000_000`) are accepted and ignored.

## AST

The AST (`compiler/ast/ast.c`, `compiler/ast/ast.h`) is a tagged union. Every
node is one `AstNode` struct with a `kind` discriminator and a union of
per-kind payloads. Constructors (`ast_int`, `ast_binop`, `ast_func`, ...)
zero-initialise the node and fill only the relevant fields, so every other
field is predictably `NULL`/`0`.

Memory for AST nodes comes from a bump allocator that owns a linked list of
fixed-size chunks. The arena never reallocates a chunk, which is essential:
the parser stores `AstNode*` and `AstBlock*` pointers inside other nodes
while the arena is still growing, and reallocating the backing buffer would
invalidate those pointers. When the parse result is freed, the whole chunk
list is dropped in one pass.

## Parser

The parser (`compiler/parser/parser.c`) is a recursive-descent parser with a
Pratt-style precedence ladder for expressions. Statement parsing dispatches
on the leading keyword (`if`, `while`, `for`, `def`, `class`, `import`,
`return`, ...); expression parsing climbs a precedence ladder:

```
ternary  →  or  →  and  →  not  →  comparison
        →  bitor  →  bitxor  →  bitand
        →  shift  →  add  →  mul  →  power  →  unary  →  postfix  →  atom
```

Compound statements consume an `INDENT` token, a list of statements, and a
matching `DEDENT`. Errors are sticky: once set, every `parse_*` function
bails out early, so a single bad token produces one diagnostic rather than a
cascade.

## Evaluator

The evaluator (`compiler/semantic/eval.c`) walks the AST and executes it
directly. It is the production runtime for v1.0.0 and also the reference
semantics for the future native code generator.

### Values

Every runtime value is an `SxlValue` tagged with its kind:

| Kind          | Payload                                  |
|---------------|------------------------------------------|
| `VAL_NONE`    | -                                        |
| `VAL_BOOL`    | inline `bool`                            |
| `VAL_INT`     | inline 64-bit signed integer             |
| `VAL_FLOAT`   | inline 64-bit IEEE-754 float             |
| `VAL_STRING`  | pointer to refcounted `SxlObject`        |
| `VAL_LIST`    | pointer to refcounted `SxlObject`        |
| `VAL_TUPLE`   | pointer to refcounted `SxlObject`        |
| `VAL_DICT`    | pointer to refcounted `SxlObject`        |
| `VAL_FUNC`    | pointer to refcounted `SxlObject`        |
| `VAL_BUILTIN` | pointer to refcounted `SxlObject`        |
| `VAL_BOUND`   | pointer to refcounted `SxlObject`        |
| `VAL_CLASS`   | pointer to refcounted `SxlObject`        |
| `VAL_INSTANCE`| pointer to refcounted `SxlObject`        |
| `VAL_RANGE`   | pointer to refcounted `SxlObject`        |
| `VAL_MODULE`  | pointer to refcounted `SxlObject`        |

Scalar values (`bool`, `int`, `float`, `none`) are stored inline and need no
allocation. Heap values live behind a refcounted `SxlObject`. The evaluator
follows a strict convention: **`eval_node` returns a retained value, and the
caller is responsible for releasing it.** This makes ownership easy to audit
and avoids the dangling-pointer class of bugs.

### Scopes and environments

A scope is a name→value binding. Scopes are chained through a `parent`
pointer to form an environment. Each function call pushes a new scope whose
parent is the function's closure environment; module-level names live in the
global scope.

When a function is defined, its closure captures the defining scope chain
**by reference**. Since v1.2.0 scopes are reference-counted: a scope owns a
reference on its parent, and a closure retains the defining frame's scope.
When the defining call frame returns, the frame's scope stays alive until
the last closure referencing it is released. This gives closures
Python-style late binding (they observe later mutations of captured
variables) and makes `nonlocal` writes from a closure body reach the
enclosing frame.

### Control flow

`break`, `continue` and `return` are implemented as a `Flow` discriminant
returned from `eval_block`. This avoids `setjmp`/`longjmp` and keeps the
control-flow path explicit in the code.

### Method dispatch

Method calls on instances (`obj.method(args)`) work as follows:

1. Look up the attribute on the instance's own attribute scope.
2. If not found, look it up on the class environment.
3. If found on the class, bind `self` to the receiver and call the function
   with the user-supplied positional arguments mapped to parameters
   `1..n-1`.

Inheritance is implemented by copying base-class methods into the derived
class environment at class-definition time. Methods the derived class
defines itself take precedence.

## Standard library

Standard library modules are implemented in C and exposed to SXL programs as
`VAL_MODULE` values. Each module is a scope of builtin functions; importing
a module binds the module value to a name in the current environment. See
[STDLIB.md](STDLIB.md) for the per-module API reference.

The cryptography module ships a self-contained SHA-256 implementation so the
language has no external crypto dependency. The network module implements a
minimal HTTP/1.0 client over raw sockets; HTTPS is on the roadmap.

## CLI

The CLI (`tools/sxl/main.c`) is a flat dispatch table mapping subcommand
names to handler functions. Each handler parses its own arguments, reads the
input file, runs the appropriate pipeline stage and returns an exit code.

The run pipeline (`run_source`) is shared by `run`, `test`, `benchmark` and
the default file invocation: it lexes, parses, evaluates and reports any
error with a source location.

## Future work

The roadmap (`documentation/ROADMAP.md`) covers the planned evolution toward
native execution: an intermediate representation, an optimisation pipeline,
a JIT or AOT backend, a package manager, a debugger and a language server.
The v1.0.0 architecture is deliberately structured to make those additions
incremental rather than rewriting the world.
