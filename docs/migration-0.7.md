# Migrating to Oby 0.7

The current language also accepts bare instance member names inside methods:
`value` and `bump()` can mean `self.value` and `self.bump()`. Parameters and
locals shadow members. The mandatory `self.` entries below describe the original
0.7 revision; see the current grammar for the relaxed receiver rule.

This is a breaking source syntax change. Bytecode instructions and native
function signatures are unchanged.

| Before | Oby 0.7 |
|---|---|
| `x = 1` introducing a variable | `x := 1` |
| `local x = 1` | `x := 1` |
| `local int x = 1` | `int x = 1` |
| `x = 2` updating an existing binding | `x = 2` |
| `Bag = type<T> { ... }` | `Bag := type<T> { ... }` |
| `Bag::new = () -> Bag { ... }` | `Bag::new := () -> Bag { ... }` |
| `Fn = (int) -> int` | `Fn := (int) -> int` |
| `type Bytes = byte[]` | unchanged |
| An implicit receiver named after its type | `self` |
| A bare member read or write in a method | `self.member` |
| `String::slice = extern str_slice(String s, int start, int end) -> String` | `String.slice := extern str_slice(int start, int end) -> String` |

`:=` declares in the current scope. An inner declaration can shadow an outer
binding, but a duplicate declaration in the same scope is rejected. Named
functions may overload with distinct parameter signatures. `=` and compound
assignment require an existing binding. Named fields in object initializer
literals keep `field = value`; inferred defaults in type bodies use `:=`.

Global value reads and writes inside functions require `$`. Declare a global
at file scope before updating it; `$missing = value` no longer creates one.
Types and named global functions remain accessible without `$`.

```oby
score := 0
change := () {
    score := 10       // local declaration
    score = 11        // local update
    $score += score   // explicit global update
}
```

An inferred function member in a nominal type body is an instance method.
It receives `self` implicitly; every parameter written in source has a type
and a name. Outside the body, `Type.method := ...` declares an instance method.
Use `self.field` and `self.method()` inside it. Bare type-name receiver
parameters and bare sibling-member access are removed.

Static functions use `Type::function := ...` and are called through `::`.
An owner-typed first parameter does not turn a static function into a method.
If a static helper is still appropriate, give all its parameters names and
call it explicitly. Otherwise move it to `Type.method := ...`, remove the
receiver parameter, and replace its uses with `self`.

A typed function field is a plain callback, even when its first parameter has
the owner's type. Use an inferred method declaration when an implicit receiver
is wanted. Reading an unambiguous method from a value still produces a bound
function, and nested functions can capture `self`.

The prelude's string, file, socket, and vector receiver helpers now use explicit
instance declarations. Numeric formatting helpers such as `int::to_str(value)`
remain static. String indexing remains read-only byte access through `s[i]`.
