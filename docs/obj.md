# Object model in oby

A `{}` object (dynamic or nominal) is a heap block:

```c
typedef struct Object {
    Obj base;   /* kind = OBJ_OBJECT; size = bytes after Obj */
    /* the field bytes follow */
} Object;
```

- **`base.size`** covers the bytes after `Obj`, including the remainder of the
  header and the fixed field storage. The compiler lays out field byte offsets
  from their types.
- The field bytes follow the header **in the same allocation** and are zeroed,
  so every field starts zeroed: a packed field is `0`, a tagged field is
  `null`.

Member access is by byte offset, so `obj.member` compiles to a sized `memcpy`
(`GETFIELD`) or store (`SETFIELD`) rather than a name lookup. `NEWOBJ` allocates
an object with a given byte size.

**Fields are C-aligned.** Each member sits at its natural alignment and the
object is padded to its own, so a `{}` object's fields are readable as a C
struct. A packed member (`vec2i`, `int`, ...) is stored inline with no boxing;
a tagged member (`String`, array, nested object) takes a pointer slot.
`player.pos.x = 9` writes four bytes and leaves `pos.y` alone.

A tagged member holds a pointer. Ordinary heap fields own their stored
allocations; `ref<T>` fields are non-owning. Both nominal objects and bare `{}`
objects receive compiler-generated lexical cleanup. `malloc<T>()` deliberately
creates a manual allocation; `free(value)` destroys it using its concrete type.
The 8-byte header contains no ownership or descriptor pointer. A shared static
destruction schema describes owned fields. See [memory](memory.md).

`String` and `Array` are heap values too — every heap value starts with the
same `Obj` header (`core/object.h`) — but they are not `Object`s: their
intrinsic fields (`buffer`, `length`) are addressed by index and computed by
the VM.

Nominal single inheritance preserves the complete base storage prefix, including
padding and method offsets. Overrides replace inherited function slots; generic
virtual method specializations receive shared slots before layout is finalized.
Instance calls and bound callbacks load these slots. No vtable pointer or runtime
type descriptor is added. Concrete cleanup schemas cover base and child fields;
polymorphic base views are non-owning.

## Not yet

- A runtime **type descriptor** — the layout is static today, but reflection or
  dynamic member lookup would need the object to name its type.
- **Members added after allocation** — `obj.member = v` extends the *type* (the
  byte offset is assigned at compile time), so a value of that type created
  before the addition would not have the field.
