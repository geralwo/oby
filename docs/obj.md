# Object model in oby

A `{}` object (dynamic or nominal) is a heap block:

```c
typedef struct Object {
    Obj base;   /* kind = OBJ_OBJECT; size = the field bytes */
    /* the field bytes follow */
} Object;
```

- **`base.size`** is the total bytes of field storage, fixed when the object is
  created. The compiler lays every member out at a byte offset sized from its
  type, so the layout is known statically.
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

A tagged member holds a pointer to its heap value. Objects are freed manually
(`object_free`); there is no GC.

`String` and `Array` are heap values too — every heap value starts with the
same `Obj` header (`core/object.h`) — but they are not `Object`s: their
intrinsic fields (`buffer`, `length`) are addressed by index and computed by
the VM.

## Not yet

- A runtime **type descriptor** — the layout is static today, but reflection or
  dynamic member lookup would need the object to name its type.
- **Members added after allocation** — `obj.member = v` extends the *type* (the
  byte offset is assigned at compile time), so a value of that type created
  before the addition would not have the field.
