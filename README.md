# oby

Oby 0.17 adds single inheritance for nominal heap types, generic hierarchies,
and virtual method overrides with `override` and `super`. Base views borrow
concrete owners. See [the language guide](docs/language.md#63-single-inheritance).

Inline structs have automatic positional initializers, including imported C
types: `Raylib::Color(255, 255, 255, 255)`. Matching `::new` constructors take
precedence; `T()` retains zero initialization when no constructor matches.

Regex literals (`/pattern/ims`), substring matching (`text =~ /pattern/`),
and numbered captures use a Pike VM written in Oby. See [regex](docs/regex.md)
for syntax, ownership, and byte/ASCII matching rules.

Named types and structs support `private` members and typed statics
(`private Counter ::instance = null`). See the [language guide](docs/language.md#private-members-and-typed-statics).

Oby 0.16 adds [self-contained C bindings](docs/native-packages.md): import
`bindings.oby`, which declares its shared library with `extern "C"`. No project
or package JSON is required. String conversions use `to_cstr()` and
`String::from_cstr()`. See the [0.16 migration](docs/migration-0.16.md).
A working [raylib window example](examples/raylib/README.md) includes download,
binding generation and Linux/WSLg run instructions.

Oby 0.15 removes the 255-byte struct limit using wide bytecode operations.
See the [0.15 migration](docs/migration-0.15.md) for image-format and target limits.

Oby 0.14 adds [direct C bindings through libffi](docs/native-packages.md):
generate Oby declarations and metadata from a header, then call the existing
shared library without an adapter. See the [0.14 migration](docs/migration-0.14.md).

Oby 0.13 adds [native package discovery and dynamic loading](docs/native-packages.md)
to the CLI and LSP. Compiled programs carry portable package requirements.
See the [0.13 migration](docs/migration-0.13.md).

Oby 0.12 adds the [native package SDK](docs/native-sdk.md) for embedding hosts
and binding authors, with explicit per-instance state and checked call layouts.
See the [0.12 host migration](docs/migration-0.12.md).

Oby 0.11 extends `ref<T>` to inline values, nested references and opaque pointers,
with implicit address-taking in declarations/calls and explicit `ref value`
rebinding. See the [0.11 migration guide](docs/migration-0.11.md).

Oby 0.10 separates the language frontend, bytecode target and VM. The `oby`
development tool combines them; bundled applications ship the compiler-free
runtime-only runner and bytecode. The development tool embeds that runner, so
only `oby` needs to be distributed. See [the architecture](docs/backends.md) and
[0.10 host migration](docs/migration-0.10.md).

Oby combines automatic cleanup, explicit manual memory, and `ref<T>` storage.
See [the memory guide](docs/memory.md) and [0.9 migration guide](docs/migration-0.9.md).
The [0.7 syntax guide](docs/migration-0.7.md) covers declarations and `self`.

oby is a small selfcontained scripting environment with a strong core library.
Its static typing makes errors easy to catch and the lean and concise syntax make it
comfortable to use.

## Hello example
```
str := "Hello World!\n"
print(str)
```

## Versioning

`0.x` semver: a **minor** bump marks a milestone, or a change that can break an
existing script; a **patch** bump is fixes and additions that cannot. `1.0`
waits for the deferred features (sum types and traits, the memory story). The
syntax was revised for 0.7 (2026-11-19): `docs/grammar.md` is its source of truth, a
change to it goes through that file first and is a breaking change.
