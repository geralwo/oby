# Direct C variadic calls

An `extern "C"` declaration may end its parameter list with `...`:

```oby
extern "C" "libexample.so" {
    log_values(ref<byte> format, ...) -> void
}

log_values("%i %.2f %s".to_cstr(), 42, float(1.25), "ready".to_cstr())
```

At least one fixed parameter is required. Fixed arguments use the ordinary
parameter conversions. Tail arguments use C default promotions: bool, int8,
byte and uint16 become int; float becomes double. Other supported integer and
double scalars retain their width. Explicit data pointers and cfunc pointers
retain their types. The complete call has at most 64 arguments.

Strings need explicit `to_cstr()` conversion. Managed values, aggregates,
CVaList and bare null are rejected in the tail; use an explicitly typed null
pointer when required. Keep pointed-to storage alive for the C call and any
longer lifetime the upstream API requires. The format and actual promoted
arguments must agree, just as in C.

Each distinct promoted call signature has its own checked native import. The
runtime uses libffi variadic call preparation; its ABI fingerprint includes the
fixed parameter count. Saved images and relocated bundles recreate their native
imports rather than serializing process pointers.

C variadic declarations must be called directly. To pass an operation as an Oby
callable, define a named Oby wrapper with a concrete signature or typed parameter
pack. Typed packs provide compile-time expansion; they do not represent a C
va_list. Callback formatting of an existing borrowed list uses
[CVaList and CVarArgs::format](c-va-list.md).
