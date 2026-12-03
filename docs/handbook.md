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
* [8. Generics](#8-generics)
  * [8.1 Generic Types](#81-generic-types)
  * [8.2 Generic Functions](#82-generic-functions)
  * [8.3 Generic Methods](#83-generic-methods)
* [9. Functions, Methods, Closures & Function Types](#9-functions-methods-closures--function-types)
  * [9.1 First-Class Functions](#91-first-class-functions)
  * [9.2 Methods & Receivers](#92-methods--receivers)
  * [9.3 Closures & Ownership](#93-closures--ownership)
  * [9.4 Function Types & Type Aliases](#94-function-types--type-aliases)
* [10. Operator Overloading & Bitwise Operations](#10-operator-overloading--bitwise-operations)
* [11. Enums](#11-enums)
* [12. Control Flow](#12-control-flow)
  * [12.1 Conditionals (if, else)](#121-conditionals-if-else)
  * [12.2 Loops (while, for, break, continue)](#122-loops-while-for-break-continue)
  * [12.3 Pattern Matching & Switch](#123-pattern-matching--switch)
* [13. Standard Prelude & System Libraries](#13-standard-prelude--system-libraries)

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
* **Characters:** Single-byte character literals `'A'`, `'\n'`, `'\x1B'` (type is `byte`).
* **Floats:** `3.14`, `1.0e-3`.
* **Strings & Interpolation:** Escaped strings `"hello\n"` and interpolated strings `"${player} scored ${score}!"`.

### 4.3 Null & Type Conversions
* `null` is assignable to any tagged type (`String`, `Array`, `{}` objects, and function types).
* Crossing signedness is explicit via constructors: `uint(i)`, `int(u)`, `uint64(i64)`, `int64(u64)`.
* Narrowing conversions are explicit: `byte(300)` wraps to `44`.

---

## 5. Structs

Packed types are fixed-width inline byte buffers with named member projections. They are stack-allocated and carry zero heap or pointer overhead.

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

---

## 6. Objects: Nominal & Structural

### 6.1 Nominal Types (type { ... })

Both `Counter := type { value := 0 }` and `type Counter = { value := 0 }`
declare a nominal type. For generics, use `Box := type<T> { ... }` or
`type Box<T> = { ... }`. A type reference on the right, as in
`type Alias = Counter`, continues to declare an alias.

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
p2 := Player()             // Takes declared field defaults (name="Player 1", hp=100)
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

## 8. Generics

OBY has **monomorphized generics**: a generic declaration is a template, and each set of type arguments produces a separate concrete type or function, checked and compiled on its own. There is no boxing, no runtime type erasure, and no virtual dispatch — `Box<int>` and `Box<String>` are as distinct as two hand-written types.

### 8.1 Generic Types

A type body may take **type parameters**, written as single uppercase letters:

```oby
Box := type<T> {
    T[] items = []

    ::new := () -> Box { return {} }
}

Table := type<K, V> { K[] keys = []  V[] values = [] }
```

The parameters are in scope throughout the body. Instantiate with an argument list, then construct as usual:

```oby
Box<int> b = {}
c := Box<int>()          // constructor call, as for any type
Box<String> s = {}
```

A bare `Box` is not a type — it must be given arguments (`'Box' expects type arguments ('Box<...>')`), and each argument must itself be a type.

**Every instantiation is a distinct type.** `Box<int>` and `Box<String>` share nothing: the body is checked once per argument list with each parameter replaced by its argument, then compiled concretely. So:

* A member takes the argument's type — `T[] items` is a real `int[]` inside `Box<int>`, so a packed element stays packed and nothing is boxed or cast.
* Statics and constructors are per instantiation: `Box<int>::count` and `Box<String>::count` are separate globals, and `::new = () -> Box { ... }` builds that instantiation only.
* A body is checked **when it is instantiated**, so a body that holds for one argument and not another is an error only where it is wrong:

```oby
Opt := type<T> { T v = null }    // null fits String (tagged), not int
Opt<String> s = {}
Opt<int> i = {}                 // error: cannot bind 'null' to 'int'
```

**Inside the body**, the type's own name means *this* instantiation (a return type can say `-> Box`), the parameters are ordinary type names, and members behave as in any nominal type — a function member is a method with its receiver implicit:

```oby
Box := type<T> {
    T[] items = []

    push  := (T x) { self.items.push(x) }
    pop   := () -> T { return self.items.pop() }
    count := () -> int { return self.items.length }

    ::new := () -> Box { return {} }
}
```

Notes:

* An argument may be any type: `Box<int[]>`, `Box<Box<int>>`, `Map<String, vec2i>`. `>>` closes two nested lists.
* A body may use whatever its parameters offer (`xs[i] < x`, `k == key`, `x.burn()`); using a type the body does not hold for is an error at that instantiation. There are no bounds to declare yet.
* A member of a parameter type needs a default valid for **every** argument, so container members are arrays (`T[] items = []`), which work for all `T`.
* Instantiation is capped (64 levels of nesting), so a type whose arguments grow (`Foo<T[]> next`) is a diagnostic rather than a hang.
* A **single uppercase letter** is reserved for generic parameters, so it cannot be a type name (`A = type { ... }` is an error), and a parameter cannot reuse an existing type's name. Lowercase single letters (`t`) are not reserved.
* The prelude's `List<T>`, `Map<K, V>`, `Set<T>` and `Pair<A, B>` are ordinary generic types written in OBY — there is no privileged tier.

### 8.2 Generic Functions

A free function may take its own type parameters, written `<T>` before the parameter list:

```oby
identity := <T>(move T x) -> T { return x }

max_of := <T>(move T a, move T b) -> T {
    if a < b { return b }
    return a
}
```

Each call instantiates the function for the argument types, which are **inferred** from the call:

```oby
print("${identity(42)}\n")     // T = int
hi := "hi"
print("${identity(move hi)}\n") // T = String; transfer the owned global slot
print("${max_of(3, 7)}\n")     // T = int
```

The parameters may also be named explicitly at the call with `f<T>(...)`:

```oby
print("${pick<int>(9)}\n")
```

A parameter type may be an instance, so `T` is inferred from its arguments:

```oby
count_of := <T>(List<T> xs) -> int { return xs.length() }

sum_of := <T>(T[] xs) -> T {
    total := xs[0]
    for (i := 1; i < xs.length; i += 1) {
        total += xs[i]
    }
    return total
}
```

Like a generic type, each instantiation is its own function: the body is checked with the parameters replaced, so a body that holds for one argument and not another fails only where it is wrong (`scale = <T>(T x, int n) -> T { return x * n }` works for `int` and is an error for `String`), and a generic function may call itself.

A generic function is a **template, not a value**: naming it without a call is an error, and it cannot share a name with a concrete overload.

### 8.3 Generic Methods

A **function member** may take its own type parameters the same way. The receiver supplies the enclosing type's parameters; the method's own parameters come from the call:

```oby
Box := type<T> {
    T[] items = []

    push := (T x) { self.items.push(x) }

    map_to := <U>((T) -> U f) -> Box<U> {
        out := Box<U>::new()
        for (i := 0; i < self.items.length; i += 1) {
            out.push(f(self.items[i]))
        }
        return out
    }

    ::new := () -> Box { return {} }
}
```

Here `T` is already bound by the receiver, `U` is inferred from `f`, and `Box<U>` names a *new* instantiation of the enclosing type. A concrete member wins when a name has several overloads; a generic member is the fallback.

---

## 9. Functions, Methods, Closures & Function Types

### 9.1 First-Class Functions
```oby
add := (int a, int b) -> int {
    return a + b
}

// Void return (no -> required)
log_msg := (String msg) {
    print("[LOG] ${msg}\n")
}
```

### 9.2 Methods and receivers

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

### 9.3 Closures & Ownership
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

### 9.4 Function Types & Type Aliases

A function type represents a callable signature `(param_types...) -> return_type`.

#### A. Named Function-Type Aliases
Define reusable function type names using standard `=` assignment:

```oby
// Syntax: Name = (param_types...) -> return_type
Predicate  = (int) -> int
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

## 10. Operator Overloading & Bitwise Operations

### 10.1 Operator Overloading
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

### 10.2 Bitwise Operators
`&` (AND), `|` (OR), `^` (XOR), `~` (NOT), `<<` (Left Shift), `>>` (Right Shift).
* Bitwise operators bind tighter than comparisons: `flags & MASK != 0` evaluates as `(flags & MASK) != 0`.

---

## 11. Enums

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

## 12. Control Flow

### 12.1 Conditionals (if, else)
```oby
if score >= 100 {
    print("Victory!\n")
} else if score > 50 {
    print("Close!\n")
} else {
    print("Try again!\n")
}
```

### 12.2 Loops (while, for, break, continue)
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

### 12.3 Pattern Matching & Switch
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

## 13. Standard Prelude & System Libraries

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
