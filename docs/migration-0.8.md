# Migrating to Oby 0.8

Oby 0.8 replaces compiler-enforced borrowing with automatic runtime ownership
and explicit non-owning storage. See [the memory guide](memory.md) for the rules.

- Remove `move` expressions and parameter qualifiers, `readonly` contracts,
  `-> move T`, and `-> borrow(...) T`. Functions use ordinary signatures.
- Inserting a heap value into `T` storage transfers its cleanup automatically.
  Local references remain aliases; they are not invalidated by the compiler.
- Declare non-owning containers/fields/globals with `ref<T>`, for example
  `List<ref<Node>>`, `ref<Node>[]`, or `ref<Node> parent = null`.
- Extract an owned element before putting it in a second owning container.
  Use a programmer-defined `.copy()` when an independent value is required.
- Bare `{}` objects now receive scope cleanup. Wrap a root with
  `object::manual(value)` for explicit manual lifetime control.
- `object::free` releases immediately and cancels cleanup. Other aliases become
  invalid; the programmer is responsible for their subsequent use.
- Closures own ordinary heap captures; declare reference captures with
  `ref<T>`. Bound method receivers remain references.
- Returning a fresh root transfers cleanup to the caller. Returning an argument
  does not change its owner. Returning a reference to a destroyed local is a
  programmer error; no return annotation can make it live longer.
- Existing binaries/images must be rebuilt. Image format 15 rejects earlier
  bytecode layouts. Unrelated 0.7 declaration and `self` syntax stays unchanged.

The old implementation is preserved on `archive/borrow-checker` (`6ecc82c`).
Legacy checker-only negative tests are retained under
`plans/archive/borrow-checker-tests/` and replaced in the active suite by runtime
ownership, reference-storage, manual-memory, and ordinary alias tests.
