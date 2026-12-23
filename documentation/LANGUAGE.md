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

### `async def` and `await` (v1.28)

```python
import asyncio

async def worker(name, n):
    await asyncio.sleep(0.05)
    return name * n

async def main():
    one = await worker("ab", 3)
    both = await asyncio.gather(worker("x", 5), worker("y", 2))
    return [one, both]

print(asyncio.run(main()))
```

Calling an `async def` function produces a coroutine object without
running it. `await` runs the coroutine to its next suspension point and
hands control to the event loop; `asyncio.run(coro)` drives the loop
until the top coroutine finishes and returns its result. Awaiting raises
are catchable with `try/except` at the await site. Under the hood each
coroutine is a real fiber, so nested calls, closures and deep recursion
all work; `await` outside an async function is a compile-time syntax
error and async bodies are never natively compiled (sync code keeps the
full VM/JIT speed). OS-level parallelism is available through the
`threading` module (see STDLIB.md); `asyncio.spawn` schedules
fire-and-forget tasks on the loop itself.

### `enum`, `match` and `trait` (v1.29)

```python
enum Option: Some(v), Nothing
enum Shape: Circle(r), Rect(w, h), Point

def area(s):
    match s:
        case Circle(r):
            return 3 * r * r
        case Rect(w, h):
            return w * h
        case Point():
            return 0

print(area(Circle(2)))   # 12
print(Some(1) == Some(1))  # True - structural equality
```

An `enum` declares tagged constructors: calling one binds its fields
positionally, no-field tags are singleton values, and the enum name acts
as a namespace (`Option.Some(3)`). Equality is structural and `type()`
reports the constructor tag. `match` runs the subject once and tries each
`case` in order: literals, wildcard `_`, captures, sequence patterns
(`[a, b]` on lists/tuples), constructor patterns (nestable), alternation
(`case A | B:`) and `if` guards; captures bind in the enclosing scope and
a failed guard rolls them back. A name that is an enum constructor in
scope is a tag pattern and never captures.

```python
trait Drawable:
    def draw(self)          # abstract: required
    def label(self):        # default implementation
        return "drawable"

class Box(Drawable):
    def draw(self):
        return "box"
```

A `trait` lists required methods (defs with no body) and optional
defaults. A class inheriting a trait must implement every required method
- a missing one is a loud error at class definition - and
`isinstance(x, Trait)` reports conformance. `match`, `enum` and `trait`
are soft keywords: code that uses them as identifiers (like `re.match`)
keeps working. These constructs run on the evaluator; sync code keeps its
full VM/JIT speed and `sxl build` rejects them loudly for now.

### generic functions (v1.31)

```python
def first[T](xs: List[T]) -> T:
    return xs[0]

first([1, 2, 3])    # 1 - T binds to int
first([1, "x"])     # runtime error: element 2 violates the List element annotation
```

Functions may declare type parameters in `[...]` after the name. When
they do, their annotations are enforced at every call: `T` binds to the
first checked value and must stay consistent, `List[T]`/`Set[T]`/
`Dict[K, V]`/`Tuple[A, B]` recurse into their elements, `any` accepts
everything, and concrete names check kinds. Checks run on the evaluator
and the VM's dynamic-call fallback; native lowering skips them
consistently (generic functions never lower to IR).

### filesystem imports (v1.31)

```python
import mymod   # resolved from ./sxl_modules/mymod.sx (walking up like node_modules)
```

After the builtin module table, imports resolve from `sxl_modules/` -
that is where `sxl sxp install` puts packages. Imported modules evaluate
in their own globals with `__name__` set, are cached per process, and
work exactly like builtin module namespaces.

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

`global x` routes every following assignment to `x` in a function body to
the global scope. `nonlocal x` updates the nearest enclosing function scope.
Since v1.2.0 scopes are reference-counted and closures capture their defining
scope chain by reference, so both forms mutate the real binding:

```python
def make_counter():
    count = 0
    def inc():
        nonlocal count
        count = count + 1
        return count
    return inc

c = make_counter()
c()  # 1
c()  # 2
```

Closures also see mutations made after the definition (Python-style late
binding): `f = lambda: x; x = 2; f()` returns `2`. A plain assignment inside
a function shadows a global of the same name, as in Python.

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

Slicing works on lists, tuples and strings. A negative `step` walks
backwards: `xs[::-1]` reverses, `xs[4:1:-1]` steps down. An omitted start
or stop is filled in per the step direction.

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

### Set literals and set algebra (v1.2)

```python
{1, 2, 3}                # set (deduplicated; {} is an empty dict)
set([3, 1, 3, 2])        # from any iterable -> {3, 1, 2}
a | b                    # union
a & b                    # intersection
a - b                    # difference
a ^ b                    # symmetric difference
x in s                   # membership; iterate with for / comprehensions
s.add(x)                 # methods: add, remove, discard, clear, copy,
                         # contains, union, intersection, difference,
                         # symmetric_difference, issubset, issuperset
{n % 3 for n in range(9)}   # set comprehension
```

### f-strings (v1.2)

Prefix a string with `f` to interpolate expressions:

```python
name = "SX"
print(f"hello {name}, {1 + 2}, {name.upper()}")
print(f"literal braces: {{like this}}")
```

Any expression is allowed inside the braces. `{{` and `}}` produce literal
braces and the usual backslash escapes work in the literal parts.

### Tuple unpacking assignments (v1.2)

```python
a, b = 1, 2              # multiple assignment
a, b = b, a              # swap
x, (y, z) = 1, (2, 3)    # nested unpacking
p, q = [10, 20]          # unpack any list/tuple
for k, v in [("a", 1)]:  # unpacking in for loops
    print(k, v)
```

### List, tuple, dict literals

```python
[1, 2, 3]                # list
(1, 2, 3)                # tuple
{"key": "value"}         # dict
d1 | d2                  # v1.2: merge dicts (d2 wins on conflicts)
```

## Built-in functions

Available without import:

```
print, input, len, range, type, str, repr, int, float, bool, abs,
sum, min, max, sorted, enumerate, zip, list, dict, tuple, set, any,
all, map, filter, reversed, isinstance, dir, ord, chr, hex, open, exit
```

`map` and `filter` return lists; `reversed` returns a reversed list.
`isinstance` accepts a builtin constructor (`isinstance(x, int)`), a class,
a type-name string or a tuple of those. `dir(v)` lists method and attribute
names for the value.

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
