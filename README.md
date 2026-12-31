# SX Lang (SXL)

> Python-inspired syntax. Native execution. Built for systems, performance and security.
>
> **Creator: XserGod & SX Team** · License: [SXL-PSL 1.0](LICENSE) ·
> Support: [StarX Development Official on Discord](https://discord.gg/7xFkMg6apF)

SX Lang is a general-purpose programming language with a Python-like surface syntax
and a hand-written compiler toolchain in portable C17 — no LLVM, no external runtime
dependencies. One static binary ships the compiler, the runtime and the standard
library, and runs your code on **four interchangeable backends** (JIT, bytecode VM,
exact evaluator, AOT native executables) that agree byte-for-byte on output.

```python
def greet(name):
    print(f"Hello {name}!")

greet("World")
```

## Features at a glance

- Indentation-based syntax, optional type annotations with full inference
- Exact big integers — overflow promotes, `2**63` and `1 << 100` are exact
- Classes, inheritance, `super()`, enums with payloads, traits, generics
- Closures, lambdas, comprehensions, f-strings, sets, tuple unpacking, slicing
- Generators (`yield`, `.send`), `async def` / `await`, real `threading`
- `try/except/finally` with typed exceptions, `match` expressions
- A 21-module standard library: fs, json, network, crypto, hashlib, re, csv,
  subprocess, threading, asyncio, compression, statistics, and a full TUI framework
- Native executables via `sxl build` — ship programs without the compiler
- Linux and Windows, zero external dependencies

## Install

**From the release page:** download `sxl-1.47.0-setup.tar.gz` (Linux) or
`sxl-1.47.0-win64-portable.zip` (Windows) from
[the v1.47.0-beta release](https://github.com/mahdixser/SXL/releases/tag/v1.47.0-beta),
then:

```sh
tar xzf sxl-1.47.0-setup.tar.gz && cd sxl-1.47.0-linux-x64
sh install.sh                 # installs to ~/.local/bin (pass a prefix for anywhere)
sxl version                   # -> SXL 1.47.0 (SX Lang)
sxl doctor                    # verify the installation
```

On Windows, unzip and run `sxl.exe install`.

**Build from source:**

```sh
make          # builds ./sxl (compiler + runtime) and ./sxlrt (AOT template)
make test     # the full 95-gate verification suite
```

## Quick start

```sh
sxl run hello.sx              # execute (JIT by default)
sxl run app.sx --no-vm        # exact-semantics evaluator path
sxl build -o app app.sx       # AOT-compile a native executable
./app                         # run it - no compiler needed
sxl fmt app.sx -w             # canonical formatting
sxl doc mymodule.sx           # API reference
sxl repl                      # interactive session
```

## Documentation

- **Complete language reference, CLI reference and the full benchmark matrix:**
  the [`release/v1.47.0` branch](https://github.com/mahdixser/SXL/tree/release/v1.47.0)
- `documentation/LANGUAGE.md` — the language, statement by statement
- `documentation/STDLIB.md` — every module and builtin
- `documentation/ARCHITECTURE.md` — how the four backends work
- `CHANGELOG.md` — the annotated release history

## License

SX Lang is released under the **SX Lang Public Source License (SXL-PSL 1.0)**:

- research, study and modification are allowed and encouraged;
- redistribution is allowed with attribution, the same license and honest change notes;
- **publishing the source under your own name is never allowed — no matter how much
  you edit it**, even beyond 80%.

Full text: [LICENSE](LICENSE).

## Support

If you have any problem using the language, reach us on Discord:

**[StarX Development Official](https://discord.gg/7xFkMg6apF)** — https://discord.gg/7xFkMg6apF
