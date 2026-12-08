# Tests

The SXL test suite is written in SX Lang itself and run by the `sxl test`
command.

## Running

```bash
sxl test tests/test_basic.sx   # v1.0/v1.1 core + stdlib tests (84 assertions)
sxl test tests/test_v120.sx    # v1.2 features: sets, unpacking, slicing,
                               # f-strings, builtins, re, statistics, closures
```

Or run all tests via the Makefile target:

```bash
make test
```

## Adding tests

Tests are plain `.sx` files. A test passes if it exits with code 0. The
convention is to use a small `expect(name, actual, expected)` helper that
counts passes and failures and prints a summary at the end.

```python
results = [0, 0]  # [passes, failures]

def expect(name, actual, expected):
    if actual == expected:
        results[0] = results[0] + 1
    else:
        print("FAIL:", name, "expected", expected, "got", actual)
        results[1] = results[1] + 1

expect("add", 1 + 1, 2)

print("Passed:", results[0], "Failed:", results[1])
```
