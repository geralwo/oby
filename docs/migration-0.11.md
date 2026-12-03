# Oby 0.11: uniform references

Recompile bytecode and bundles: image format 18 records argument byte counts
and addressable-frame alignment. Oby 0.10 images are not accepted by this runner.

`ref<T>` now stays a real pointer for inline/scalar generic arguments. Explicit
`ref<int>`, `ref<Vertex>`, `ref<ref<T>>` and `ref<void>` are supported. Use
`ref value` to take an address explicitly. Reference declarations and reference
parameters take compatible addresses implicitly. Assign a reference to rebind,
a value to write through once, or null to clear the reference. Temporaries are
not implicitly given storage. See [memory](memory.md).

`List.at`, `Set.at` and map accessors now return real inline element references.
`Map.get(key, fallback)` takes its fallback by reference. Replace literal scalar
fallback arguments with addressable variables, such as `int missing = -1`.
Heap null fallbacks remain supported. Existing heap reference aliases preserve
object identity and do not acquire ownership or lifetime extension.

No package loader or header generator is included in this reference milestone;
that work continues under [the C bindings plan](../plans/c_library_bindings.md).
