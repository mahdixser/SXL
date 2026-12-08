# SX Lang Language Reference

This document describes the syntax and semantics of SX Lang as implemented by
the v1.0.0 toolchain.

## Lexical structure

### Source files

SX Lang source files use the `.sx` or `.x` extension. Source text is UTF-8.
Lines are terminated by `\n` or `\r\n`.

### Indentation

SX Lang is indentation-significant, like Python. Indentation must be spaces;
tabs are rejected with a clear error. A block is introduced by a colon at the
end of a compound statement and one or more indented lines underneath.

### Comments

`#` begins a single-line comment that runs to the end of the line. There are
no multi-line comments.

### Identifiers

Identifiers start with a letter or underscore and continue with letters,
digits or underscores. Identifiers are case-sensitive. The following are
reserved keywords and cannot be used as identifiers:

```
True False None and or not if elif else for while in def return class
import from as pass break continue async await try except finally raise
with is global nonlocal
```

### Literals

- **Integers:** `42`, `0xff`, `0b1010`, `0o777`, `1_000_000`
- **Floats:** `3.14`, `2.0`, `1e10`, `1.5e-3`
- **Strings:** `"hello"`, `'hello'`, with escapes `\n \t \r \\ \" \' \0 \xNN \uNNNN`
- **Booleans:** `True`, `False`
- **None:** `None`

### Operators

```
+  -  *  /  //  %  **        arithmetic
&  |  ^  ~  <<  >>           bitwise
== != <  >  <=  >=           comparison
and or not                    logical
in is                         membership / identity
=  += -= *= /= //= %= **=    assignment
```

## Statements

### Expression statements

Any expression on a line by itself is evaluated for its side effects.

```python
print("hello")
x + 1
```

### Assignments

```python
name = value
a, b = 1, 2            # tuple unpacking
x += 1                 # augmented assignment
counter: i32 = 0       # type annotation (annotation is accepted and ignored)
```

### `if` / `elif` / `else`

```python
if x > 0:
    print("positive")
elif x == 0:
    print("zero")
else:
    print("negative")
```

### `while`

```python
while condition:
    do_work()
    if tired:
        break
    if skipped:
        continue
```

### `for`

```python
for i in range(10):
    print(i)

for item in collection:
    process(item)

for key, value in pairs:
    print(key, value)
```

`for` iterates over any iterable: lists, tuples, strings, dicts (yielding
keys), and `range` objects.

### `def`

```python
def name(param1, param2: i32, param3 = default):
    body
    return value
```

Parameters may have type annotations (parsed but not yet enforced) and
default values. Functions are first-class values and can be passed as
arguments or returned from other functions.

### `class`

```python
class Name(Base):
    def __init__(self, x):
        self.x = x
    def method(self):
        return self.x
```

Classes support single inheritance, instance attributes via `self`, and
method dispatch. The `__init__` method is called automatically on
construction with the arguments passed to the class.

### `import`

```python
import math
import math as m
from string import upper, lower
```

### `return`, `break`, `continue`, `pass`

Standard semantics. `pass` is a no-op placeholder.

### `try` / `except` / `finally`

```python
try:
    risky()
except:
    recover()
finally:
    cleanup()
```

In v1.0.0, `except` without a type catches any runtime error. Typed
exception matching is on the roadmap.

### `raise`

```python
raise SomeError("message")
```

Raises a runtime error that propagates up to the nearest `try` block.

### `global` / `nonlocal`

Parsed and accepted. In v1.0.0 closures capture by value, so these are
informational; a future release will implement shared-scope mutation.

## Expressions

### Arithmetic

`+ - * / // % **` with the usual precedence. `/` always produces a float;
`//` is floor division; `**` is exponentiation.

### Bitwise

`& | ^ ~ << >>` operate on integers.

### Comparison

`== != < > <= >=` produce booleans. `in` tests membership; `is` tests
identity.

### Logical

`and` and `or` short-circuit and return one of their operands (not
necessarily a boolean). `not` always returns a boolean.

### Indexing and slicing

```python
xs[0]            # index
xs[-1]           # negative index
xs[1:3]          # slice
xs[::2]          # slice with step
xs[1:]           # open-ended slice
```

Slicing works on lists, tuples and strings.

### Attribute access

```python
obj.attr         # read attribute
obj.attr = val   # write attribute (instances only)
obj.method()     # call method
```

Dict values also support attribute-style access to string keys, so
`result.sha256` is equivalent to `result["sha256"]`.

### Calls

```python
f(1, 2, 3)
f(a=1, b=2)      # keyword arguments
obj.method(x)
Class(args)
```

### Ternary

```python
value = a if condition else b
```

### Lambda (v1.1)

Anonymous functions with a single expression body:

```python
square = lambda x: x * x
add = lambda x, y: x + y
apply_fn(lambda n: n * 10, 5)
```

Lambdas capture their defining environment like named functions.

### List comprehensions (v1.1)

```python
[x * 2 for x in range(5)]                # [0, 2, 4, 6, 8]
[n for n in range(10) if n % 2 == 0]     # even numbers
[a + b for a, b in pairs]                # tuple unpacking
[c for c in "hello"]                     # iterate a string
```

### List, tuple, dict literals

```python
[1, 2, 3]                # list
(1, 2, 3)                # tuple
{"key": "value"}         # dict
```

## Built-in functions

Available without import:

```
print, input, len, range, type, str, repr, int, float, bool, abs,
sum, min, max, sorted, enumerate, zip, list, dict, tuple, ord, chr,
hex, open, exit
```

See [STDLIB.md](STDLIB.md) for the full reference.

## Type system

SX Lang is statically typed in spirit but dynamically checked at runtime in
v1.0.0. Type annotations are parsed and stored on the AST but not enforced.
The built-in type names (`i8`, `i16`, `i32`, `i64`, `u8`, ..., `f32`, `f64`,
`bool`, `string`, `bytes`, `pointer`, `array`, `tuple`, `struct`, `enum`,
`optional`, `result`) are reserved for the future static checker.

## Memory model

Heap values are reference-counted. The evaluator follows a strict retain/
release discipline. There is no garbage collector; cycles are not collected
in v1.0.0 (and the language does not generate them in normal use). Stack
allocation, manual memory management, arenas and custom allocators are
roadmap items for the native execution engine.
