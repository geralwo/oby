# Large inline structs

Run from the repository root:

```sh
build/oby examples/large-structs/main.oby
```

This 512-byte struct passes through a function by value. Its copy stays
independent, while `ref<Samples>` updates the original storage. No implicit
heap boxing or ownership tracking is added. See `docs/migration-0.15.md` for
bytecode-format changes and the remaining register-frame limits.

The independent large C fixture and generated bindings are exercised by
`python3 tests/large_struct_package_test.py` (libclang required for that part).
