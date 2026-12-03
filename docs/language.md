# The OBY Language Handbook

Welcome to OBY — a compact, statically typed scripting language engineered for high performance, compact memory, and predictable execution on a register-based virtual machine.

---

## Quick Navigation / Table of Contents

* [1. Philosophy & Core Principles](#1-philosophy--core-principles)
* [2. Lexical Structure & Conventions](#2-lexical-structure--conventions)
  * [2.1 File & Statement Rules](#21-file--statement-rules)
  * [2.2 Naming Conventions](#22-naming-conventions)
* [3. Variables, Scoping & Bindings](#3-variables-scoping--bindings)
  * [3.1 Declarations and updates](#31-declarations-and-updates)
  * [3.2 Explicit global access](#32-explicit-global-access)
* [4. Primitive & Value Types](#4-primitive--value-types)
  * [4.1 Type Reference Table](#41-type-reference-table)
  * [4.2 Literals & Interpolation](#42-literals--interpolation)
  * [4.3 Null & Type Conversions](#43-null--type-conversions)
* [5. Structs](#5-structs)
* [6. Objects: Nominal & Structural](#6-objects-nominal--structural)
  * [6.1 Nominal Types (type { ... })](#61-nominal-types-type----)
  * [6.2 Structural Dynamic Objects ({ ... })](#62-structural-dynamic-objects----)
* [7. Arrays & Collections](#7-arrays--collections)
* [8. Functions, Methods, Closures & Function Types](#8-functions-methods-closures--function-types)
  * [8.1 First-Class Functions](#81-first-class-functions)
  * [8.2 Methods & Receivers](#82-methods--receivers)
  * [8.3 Closures & Ownership](#83-closures--ownership)
  * [8.4 Function Types & Type Aliases](#84-function-types--type-aliases)
* [9. Operator Overloading & Bitwise Operations](#9-operator-overloading--bitwise-operations)
* [10. Enums](#10-enums)
* [11. Control Flow](#11-control-flow)
  * [11.1 Conditionals (if, else)](#111-conditionals-if-else)
  * [11.2 Loops (while, for, break, continue)](#112-loops-while-for-break-continue)
  * [11.3 Pattern Matching & Switch](#113-pattern-matching--switch)
* [12. Standard Prelude & System Libraries](#12-standard-prelude--system-libraries)

---

## 1. Philosophy & Core Principles

1. **Uniform Assignment-Centric Grammar:**
   Almost every declaration in OBY uses the `=` operator:
   ```oby
   x := 42                                         // Variable
   Point := type { x := 0, y = 0 }                  // Nominal type
   vec2i := struct int[2] { x := vec2i[0] }         // Struct
   Color := enum { RED, GREEN, BLUE }              // Enum
   add := (int a, int b) -> int { return a + b }   // Function
   BinOp := (int, int) -> int                      // Function type alias
   Point::translate := ...                         // Method
   ```

2. **Static Typing with Local Type Inference:**
   Every binding and expression has a type known before bytecode generation. Explicit types can be declared (`int x = 5`), but inferred bindings (`x = 5`) keep code clean.

3. **Inline, C-Aligned Storage:**
   Packed types (`vec2i`, `vec3i`, `float`, `int`) and object fields live directly inline on the stack or within an object's heap buffer without boxing overhead, laid out the way a C struct would be — so an object's fields are readable as one.

4. **Register-Based Virtual Machine:**
   OBY compiles to 64-bit 3-address instructions (`ADD_INT a b c`) evaluated against a byte-addressed frame, eliminating stack push/pop dispatch bottlenecks.

5. **Explicit Boundaries & Scoping:**
   - Crossing signedness is explicit (`uint(i)`, `int(u)`).
   - Global variables accessed inside functions must be explicit (`$name`).
   - Narrowing numeric conversions are explicit (`byte(300)`).

---

## 2. Lexical Structure & Conventions

### 2.1 File & Statement Rules
* Statements are terminated by **newlines**. There are no semicolons.
* A newline is ignored if the preceding token cannot end a statement (e.g. `,`, `+`, `-`, `*`, `(`, `[`, `->`, `=`, `.`, `::`, `and`, `or`, `not`).
* Comments start with `//` and extend to the end of the line.

### 2.2 Naming Conventions
* **Nominal Types & Namespaces:** PascalCase (`File`, `Terminal`, `Input`, `String`). *Exception: `io` is lowercase for brevity (`io::read`).*
* **Primitive & Packed Types:** Lowercase (`int`, `uint`, `byte`, `float`, `vec2i`, `vec3`).
* **Variables & Functions:** `snake_case` (`player_name`, `move_to`, `read_line`).
* **Constants & Enum Members:** `SCREAMING_SNAKE_CASE` (`Input::Key::ESCAPE`, `io::Open::READ`).

---

## 3. Variables, Scoping & Bindings

### 3.1 Declarations and updates

```oby
x := 10              // inferred declaration in the current scope
String name = "hero" // typed declaration
x = 20               // update; the name must already exist
```

Inner declarations may shadow outer bindings; duplicate declarations in one
scope are errors. `local` is removed. In object literals, `field = value`
initializes a named field. Type-body defaults use `field := value` or a typed
field declaration.

### 3.2 Explicit global access

Declare globals at file scope. Inside functions, use `$name` for both reads
and writes; an assignment cannot create a global. Types and named global
functions remain accessible without `$`.

```oby
score := 0
add_score := (int points) { $score += points }
get_score := () -> int { return $score }
```

## 4. Primitive & Value Types

### 4.1 Type Reference Table

| Type | Description | Size | Representation |
|---|---|---|---|
| `byte` | Unsigned 8-bit integer ($0 \dots 255$) | 1 B | Inline (packed) |
| `int` | Signed 32-bit integer | 4 B | Inline (packed) |
| `uint` | Unsigned 32-bit integer | 4 B | Inline (packed) |
| `int64` | Signed 64-bit integer | 8 B | Inline (packed) |
| `uint64` | Unsigned 64-bit integer | 8 B | Inline (packed) |
| `float` | 32-bit IEEE 754 float | 4 B | Inline (packed) |
| `double` | 64-bit IEEE 754 float | 8 B | Inline (packed) |
| `String` | UTF-8 / byte-buffer string | 16 B | Tagged reference |
| `object` | Generic dynamic object reference | 16 B | Tagged reference |
| `void` | Absence of a return value | 0 B | None |

### 4.2 Literals & Interpolation
* **Integers:** Decimal (`42`), Hexadecimal (`0x2A`), Binary (`0b101010`), Digit separators (`1_000_000`).
* **Characters:** Single-byte character literals `'A'`, `'\n'`, `'\x1B'` (type is `byte`); `String::from_byte(b)` turns one back into a `String`.
* **Floats:** `3.14`, `1.0e-3`.
* **Strings & Interpolation:** Escaped strings `"hello\n"` and interpolated strings `"${player} scored ${score}!"`.

### 4.3 Null & Type Conversions
* `null` is assignable to any tagged type (`String`, `Array`, `{}` objects, and function types).
* Crossing signedness is explicit via constructors: `uint(i)`, `int(u)`, `uint64(i64)`, `int64(u64)`.
* Narrowing conversions are explicit: `byte(300)` wraps to `44`.

---

## 5. Structs

Structs are fixed-width inline values with named member projections. They are stack-allocated and carry zero heap or pointer overhead.

```oby
vec2i := struct int[2] {
    x := vec2i[0]
    y := vec2i[1]
}

vec2i::new := (int x, int y) -> vec2i {
    return [x, y]
}

// Construction & zero initialization
v := vec2i(10, 20)
v.x += 5             // Modifies 4 bytes in place
zero := vec2i()       // Zero-initialized intrinsic (0, 0)
```

Mixed fields use a named inline layout:

```oby
Vec := struct { float x; float y }
Vertex := struct {
    byte tag
    int id
    double weight
    Vec position
}
Vertex v = [1, 42, 0.5, [2.0f, 3.0f]]
v.position.x = 4.0f
zero := Vertex()
```

Structs also have automatic positional initializers. Supply every field in
declaration order; arguments use the same type checks and literal conversions
as typed struct literals:

```oby
v := Vertex(1, 42, 0.5, Vec(2, 3))
// After importing the Raylib bindings:
tint := Raylib::Color(255, 255, 255, 255)
position := Raylib::Vector2(100, 200)
```

A matching explicit `::new` constructor takes precedence, including its default
arguments. Otherwise `T()` produces the zero value and `T(a, b, ...)` requires
exactly one argument per field. Homogeneous `struct T[N]` values take N arguments.
Private fields require access from their declaring type, as with struct literals.
Arguments evaluate once, from left to right, before the result is assigned.

Fields keep declaration order, natural alignment and trailing padding, matching
ordinary C structs on the current target. `struct` means inline value storage;
it does not request C's `#pragma pack(1)`. Assignments and calls copy values.
Use named access for mixed fields; numeric indexing remains available for
homogeneous `struct T[N]`. Literals list fields in declaration order and work
in typed bindings, returns and calls. Ordinary heap arrays remain homogeneous.

Fields may contain scalar values, enums and nested structs. Heap objects,
arrays and functions are rejected; `ref<T>` fields store non-owning pointers. The total size, including
padding, is computed with checked size arithmetic. Structs can exceed 255 bytes;
the bytecode target reports register-frame or operand-range limits when applicable. Construction initializes
padding to zero; equality compares field bytes and ignores padding, including
padding inside nested values. This retains inline floating-point byte equality.
No allocation header, destruction schema or runtime layout metadata is added.

---

## 6. Objects: Nominal & Structural

### 6.1 Nominal Types (type { ... })

Nominal types may also be declared with `type` before the name:

```oby
type Counter = { value := 0 }
type Box<T> = { T[] items = [] }
```

These are equivalent to `Counter := type { value := 0 }` and
`Box := type<T> { T[] items = [] }`. `type Name = OtherType` remains an alias.

Nominal types have a fixed layout and declared field defaults:

```oby
Player := type {
    name := "Player 1" // Declared default value
    hp := 100
    pos := vec2i(0, 0) // Packed field stored inline (8 bytes)

    ::new := (String name, int hp) -> Player {
        return { name := name, hp = hp }
    }
}

p1 := Player("Aria", 120)
p2 := Player{}             // Takes declared field defaults (name="Player 1", hp=100)
```

### 6.2 Structural Dynamic Objects ({ ... })
Anonymous objects create standalone structural types:
```oby
config := {
    volume := 80
    fullscreen := 1
}
config.volume = 90
```

### 6.3 Single inheritance

Nominal heap types can extend one base type. Fields and instance methods are
inherited transitively; statics, nested type declarations and `::new` factories
stay on their declaring type. Inline structs do not support inheritance.

```oby
type Entity = {
    hp := 100
    update := (int amount) -> int { self.hp += amount; return self.hp }
}
type Player extends Entity = {
    hp = 150
    override update := (int amount) -> int { return super.update(amount * 2) }
}
Player player = {}
ref<Entity> entity = player
assert(entity.update(3) == 156)
```

The alternative declaration is `Player := type extends Entity { ... }`.
Instance methods use virtual dispatch. Replacing a public inherited method requires `override`
and the same explicit parameter types, move modes, return type and visibility.
`super.method(args)` calls the nearest base implementation directly. Ordinary
instance calls, including calls inside base methods and bound callbacks, use
the most derived implementation. Overload selection and default arguments
come from the statically selected declaration.

Assigning an inherited field in a child body changes its default without
adding storage. Redeclaring the field with `:=` or a different type is an
error. Base private members remain accessible only to the base implementation;
children cannot override private methods.
Effective field defaults run in inherited declaration order, followed by new
child fields. All method slots are installed first; a method called during
initialization can therefore reach an override while later fields are still
zeroed. Type-body initializer statements run base-first, then literal statements.

Generic hierarchies use `type Child<T> extends Parent<T> = {...}`. Generic
methods can also be overridden; their type parameters match by position.
`callback := entity.convert<int>` binds an explicitly specialized generic
method and retains virtual dispatch.

Base views are borrowed: keep a concrete owner alive while using `ref<Entity>`
or `List<ref<Entity>>`. Ordinary non-move base parameters also borrow.
Transferring a derived allocation into owning base storage, returns, move
parameters or owning containers is rejected because cleanup needs its concrete
type. Free the concrete owner, never a polymorphic base reference. Mutable
arrays and nested reference storage remain invariant. There are no downcasts
or runtime type tests.

---

## 7. Arrays & Collections

OBY supports fixed-size (`T[n]`) and growable (`T[]`) arrays. Arrays have reference semantics.

```oby
// Growable array literal
nums := [1, 2, 3, 4]
nums.push(5)
last := nums.pop()        // 5
nums.insert(0, 99)       // Inserts at index 0
removed := nums.remove(0) // Removes element at index 0
len := nums.length        // Signed int length

// Fixed-size array
int[3] fixed_nums = [10, 20, 30]

// Repeat literal: [value; count]
grid := [0; 64]           // Array of 64 zeroes
```

---

## 8. Functions, Methods, Closures & Function Types

### 8.1 First-Class Functions
```oby
add := (int a, int b) -> int {
    return a + b
}

// Void return (no -> required)
log_msg := (String msg) {
    print("[LOG] ${msg}\n")
}
```

### 8.2 Methods and receivers

```oby
Player.take_damage := (int damage) {
    self.hp -= damage
}
p.take_damage(25)
```

Instance methods receive `self` implicitly. Optional `self.` can qualify instance
fields and sibling methods. Inside a nominal type body, declare a method with
`method := (params) { ... }`. Outside it, use `Type.method := ...`.
Static functions use `Type::function := ...` and `Type::function(args)`;
their parameter types never make them callable through a dot. All explicit
function parameters need a type and name. A typed function field is a plain
callback and receives only its explicit arguments.

### 8.3 Closures & Ownership
Heap captures are owning by default; `ref<T>` captures are non-owning.
Automatic cleanup follows the allocation owner. Manual lifetime control is
available through `malloc<T>()` and `free(value)`; see [memory](memory.md).

Functions capture enclosing local bindings **by value (read-only)**:

```oby
make_adder := (int n) -> (int) -> int {
    return (int x) -> int { return x + n }
}

add5 := make_adder(5)
result := add5(10)     // 15
```

### 8.4 Function Types & Type Aliases

A function type represents a callable signature `(param_types...) -> return_type`.

#### A. Named Function-Type Aliases
Define reusable function type names with `type Name = ...` or the keyword-free
`Name := ...` form:

```oby
// Syntax: type Name = (param_types...) -> return_type
type Predicate = (int) -> int
Comparator := (int, int) -> int
Callback   := (String) -> void
Supplier   := () -> int

// Used as parameter types:
filter := (int[] arr, Predicate pred) -> int[] { ... }

// Used in explicit variable bindings:
Comparator cmp = (int a, int b) -> int { return a - b }

// Used as return types:
get_comparator := () -> Comparator {
    return cmp
}
```

#### B. Generic Function-Type Aliases
Parameterize function types with generic arguments (`<T>`):

```oby
Comparator<T> := (T, T) -> int
Mapper<T, R>  := (T) -> R

// Concrete usage:
sort_numbers := (int[] list, Comparator<int> cmp) { ... }
sort_strings := (String[] list, Comparator<String> cmp) { ... }
```

Aliases can also name signatures with a typed parameter pack:

```oby
type Operation<R, Args...> = (Args...) -> R
invoke := <R, Args...>(Args... inputs, Operation<R, Args...> operation) -> R {
    return operation(inputs...)
}
```

See [typed parameter packs](parameter-packs.md) for examples with named
functions, empty packs, forwarding, and ownership.

#### C. Inline Anonymous Function Types
Function types can also be written inline directly in parameter lists or return types:

```oby
// Inline parameter: ((params) -> ReturnType name)
apply := ((int, int) -> int fn, int x) -> int {
    return fn(x, x)
}

// Inline explicit variable declaration:
(int) -> int double_fn = (int x) -> int { return x * 2 }

// Function returning a function:
make_multiplier := (int factor) -> (int) -> int {
    return (int x) -> int { return x * factor }
}
```

---

## 9. Operator Overloading & Bitwise Operations

### 9.1 Operator Overloading
Types can overload binary and compound operators:

```oby
vec2i::+ := (vec2i value, vec2i b) -> vec2i {
    value.x += b.x
    value.y += b.y
    return value
}

a := vec2i(1, 2)
b := vec2i(3, 4)
c := a + b             // vec2i(4, 6)
```

Supported overloadable operators:
`+`, `-`, `*`, `/`, `%`, `&`, `|`, `^`, `<<`, `>>`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`.

Read-only indexing can be overloaded with `[]`:

```oby
String.[] := (int i) -> byte {
    return self.buffer[i]
}
c := "hello"[1]       // 'e', a byte
```

Inside a type body, `[] = (K key) -> V { ... }` is an instance method with
an implicit receiver. Keys may have any type supported by an overload. Each
operand is evaluated once, receiver first. Assignment through an overloaded
index is rejected; arrays and packed values keep their intrinsic indexing.

### 9.2 Bitwise Operators
`&` (AND), `|` (OR), `^` (XOR), `~` (NOT), `<<` (Left Shift), `>>` (Right Shift).
* Bitwise operators bind tighter than comparisons: `flags & MASK != 0` evaluates as `(flags & MASK) != 0`.

---

## 10. Enums

Enums declare named constants with an underlying type:

```oby
Direction := enum {
    UP
    DOWN
    LEFT
    RIGHT
}

dir := Direction::UP

// Custom explicit values / bitmasks
Flags := enum {
    NONE = 0
    READ = 1
    WRITE = 2
    EXEC = 4
}
```

---

## 11. Control Flow

### 11.1 Conditionals (if, else)
```oby
if score >= 100 {
    print("Victory!\n")
} else if score > 50 {
    print("Close!\n")
} else {
    print("Try again!\n")
}
```

### 11.2 Loops (while, for, break, continue)
```oby
// While loop
i := 0
while i < 10 {
    i += 1
    if i == 5 { continue }
}

// C-style for loop (local variable scoped to loop)
for (k := 0; k < 10; k += 1) {
    print("${k}\n")
}
```

### 11.3 Pattern Matching & Switch
`switch` matches values without fallthrough:

```oby
switch dir {
case Direction::UP {
    move_up()
}
case Direction::DOWN {
    move_down()
}
default {
    stop()
}
}

// Ranges and guards:
switch val {
case 1 .. 10 {
    print("Small\n")
}
case 11 .. 100 if val % 2 == 0 {
    print("Even medium\n")
}
default {
    print("Other\n")
}
}
```

---

## 12. Standard Prelude & System Libraries

The prelude is automatically imported into every script (`core.oby`):

* **`Terminal`:**
  * `Terminal::raw_mode(1)` / `Terminal::restore()`
  * `Terminal::get_width()` / `Terminal::get_height()`
  * `Terminal::move_to(x, y)`, `Terminal::set_color(fg, bg)`
  * `Terminal::Color` enum (`RED`, `GREEN`, `BLUE`, etc.)
* **`Input`:**
  * `Input::poll()` / `Input::wait(ms)`
  * `Input::is_key_pressed(Input::Key::SPACE)`
  * `Input::mods(key)` (`Input::Mod::CTRL`, `SHIFT`, `ALT`)
  * `Input::text() -> String` (typed characters in arrival order)
  * `Input::mouse_x()`, `Input::mouse_y()`, `Input::mouse_clicked(btn)`
* **`Time`:**
  * `Time::sleep_ms(ms)`
  * `Time::now_ms() -> int64` / `Time::now_us() -> int64` (monotonic clock)
* **`Socket`:**
  * `Socket::listen(host, port)` / `Socket::connect(host, port)` / `srv.accept()`
* **`io` & `File`:**
  * `read_file(path) -> String` / `write_file(path, data) -> int`
  * `File::open_read(path)`, `File::open_write(path)`, `File.read_line()`
  * `io::exists(path)`, `io::mkdir(path)`, `io::read_dir(path)`
* **`Collections`:**
  * `List<T>`, `Map<K, V>`, `Set<T>`, `Pair<A, B>`
* **`Memory`:**
  * `free(heap_val)` (manual deallocation of strings, arrays, objects, closures)

## Uniform reference values

`ref<T>` also supports scalars, structs, nested reference slots and `void`.
Declarations and calls to `ref<T>` parameters implicitly take the address of
existing compatible storage. `ref value` is the explicit spelling. Assign a
reference to rebind; assign a target value to write through once; assign null
to clear the reference. See [memory](memory.md) for examples and lifetime rules.


### Private members and typed statics

Members are public by default. Prefix a field, method, static, or nested
member declaration with `private` to restrict access to its declaring type.
That includes externally declared methods (`private Counter.helper := ...`),
initializers and their lexical closures. Generic instantiations share their
definition's access rights; nested types have independent access rights.
`private` remains a contextual word, so `private := 1` is still valid.

Typed statics inside named type or struct bodies use `T ::name = value`.
For example, a shared instance can retain ownership in a private static:

```oby
Counter := type {
    private Counter ::instance = null
    private value := 0
    ::new := () -> ref<Counter> {
        if Counter::instance == null { Counter::instance = {} }
        return Counter::instance
    }
    increment := () { self.value += 1 }
    get := () -> int { return self.value }
}
a := Counter()
b := Counter()
a.increment()
assert(b.get() == 1)
```

Outside code cannot read, replace, move, call, or explicitly initialize a
private member. Omitted defaults and struct zero construction remain allowed.
`private ::new` also restricts `Type()`; a public factory can call it internally.
A public method may intentionally return a reference or callback to private state.
Privacy does not enforce unique construction, prevent adding methods to a type,
or change ownership, storage layout, or struct value-copy behavior.
Globals and anonymous objects do not support private declarations.
Mixed structs accept private fields as `private int value`; homogeneous struct
alias bodies support private aliases and static declarations.

### Optional `self.`

Inside an instance method, bare field names and sibling method calls resolve
through the lexical receiver: `value += i` and `increment(i)` mean
`self.value += i` and `self.increment(i)`. Parameters and locals, including
captured locals, shadow instance members. Keep `self.value = value` when a
parameter has the same name. `value := ...` declares a local as before.
Externally defined methods and nested closures use the same rule; closures
capture the receiver. Static functions and unrelated generic functions do not
inherit a caller's receiver. Globals retain their explicit `$name` syntax.
