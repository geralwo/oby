# Types with an unknown layout

Declare a type without defining its storage:

```oby
type TranslationUnitImpl
type TranslationUnit = ref<TranslationUnitImpl>
```

This introduces a distinct type identity. A reference to it has ordinary pointer
storage and can be copied, compared with null, stored in fields, passed to C or
used in cfunc/Callback signatures. Different declared types have different
identities, so their references cannot be substituted implicitly.

The declared value has no known size, alignment or fields. Constructing it,
storing it by value, reading its contents, using it as an array element or
passing/returning it by value is rejected. Use the foreign library's actual
creation/access/release functions and keep its upstream lifetime obligations.

Declarations follow the existing top-level type rules, including named extern
C namespaces, and are preserved through imports, aliases and source emission.
Names follow existing redefinition rules. No hidden storage is invented for
native imports, images or bundled applications.

For example, C's `typedef struct TranslationUnitImpl *TranslationUnit` maps to
the declarations above. An actual `typedef void *Index` remains `ref<void>`;
it does not acquire a distinct pointee identity merely because it has an alias.

Image format 40 records the native metadata capability; rebuild older images and
bundles with the matching compiler/runner.
