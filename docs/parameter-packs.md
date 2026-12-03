# Typed parameter packs

A parameter pack represents zero or more arguments with individually known
types. The compiler specializes each use into an ordinary concrete function;
there is no runtime pack object, argument array, or dynamic type dispatch.

## Declaration and forwarding

Use a named function type when it makes a signature easier to read:

```oby
type Operation<R, Args...> = (Args...) -> R

invoke := <R, Args...>(
    Args... inputs,
    Operation<R, Args...> operation
) -> R {
    return operation(inputs...)
}

double_number := (int number) -> int { return number * 2 }
answer := invoke(21, double_number) // 42
```

`Args...` in the generic declaration declares a type pack. `Args... inputs`
declares the corresponding value parameters. `(Args...) -> R` describes a
callable accepting those types, and `inputs...` supplies its arguments.

Here R is int and Args is the single type int. Ordinary calls need no spread
punctuation. Passing `double_number` passes the callable; writing
`double_number(21)` executes it immediately and passes its result instead.
Named functions and inline function literals both work.

```oby
calculate_damage := (int strength, float multiplier) -> int {
    return int(float(strength) * multiplier)
}
damage := invoke(20, 1.5f, calculate_damage) // Args is (int, float)

constant := () -> int { return 42 }
answer := invoke(constant) // Args is empty
```

An empty expansion inserts no arguments. A function returning void can be
forwarded with `return operation(inputs...)`; this does not introduce void
variables. A wrapper that stores the result in a local needs a non-void result.

## Composition and explicit types

Packs expand in function-type parameter lists, generic type-argument lists, and
call argument lists. Generic aliases and nominal types may declare a trailing
type pack. A forwarding wrapper can preserve the entire signature:

```oby
forward := <R, Args...>(Operation<R, Args...> operation, Args... inputs) -> R {
    return invoke<R, Args...>(inputs..., operation)
}
answer := forward(double_number, 21)
```

Fixed parameters may precede or follow a value pack. Leading parameters match
from the left, trailing parameters match from the right, and the remaining
arguments determine the pack. Inference verifies that all occurrences agree,
including the callable's input and return types. Arguments are evaluated once,
in source order, before the specialized function is entered.

The same pack may expand more than once in a function type or call, for example
`(Args..., Args...) -> R` and `operation(inputs..., inputs...)`. Inference checks
that each occurrence has the same length and element types. Inferring multiple
independent packs in a single type list is not supported.

An explicit type-argument list supplies fixed type parameters first and the
pack's types afterward. `Name<>` is valid for an empty pack when there are no
required fixed type parameters. Nonvariadic types still require their exact
arity. An unused type pack that cannot be inferred must be specified explicitly.

## Ownership

Ordinary packs follow ordinary parameter borrowing. Use `move` to declare and
forward owning parameters:

```oby
type Consumer<R, Args...> = (move Args...) -> R

consume := <R, Args...>(
    move Args... inputs,
    Consumer<R, Args...> operation
) -> R {
    return operation(move inputs...)
}
```

The modifier applies to each expanded parameter. Existing ownership rules still
check each concrete argument and callable; expansion does not extend borrowed
lifetimes or make an unsafe ownership transfer valid. Nested closures capture
the individual expanded parameters using ordinary capture semantics.

Concrete generic instances participate in the same ownership checks as ordinary
functions. Returning an owned heap T from a borrowed T parameter is invalid;
declare `move T input` to transfer ownership, or return `ref<T>` for a borrow.
Move modes on inline numeric arguments have no ownership effect.

## Restrictions

- One type pack per generic declaration, placed last.
- One value pack per function declaration; fixed parameters may follow it.
- A pack or any fixed parameter following it cannot have a default value.
- A pack is not an array or a tuple value. Use `...` in an allowed list position;
  it cannot be indexed, returned by itself, or passed as one ordinary argument.
- Managed array spreading, fold expressions, and runtime pack inspection are not
  supported.
- `...` is a distinct token from the `..` switch-range operator.

Typed packs are separate from C-style varargs. They provide no C default argument
promotions, ABI-specific variadic dispatch, or C callback support by themselves.
