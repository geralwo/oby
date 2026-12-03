# Oby 0.13: CLI native packages

Recompile bytecode and bundles for image format 20. Artifacts now include exact
native package requirements, covered by their import integrity fingerprint.
Language and ownership syntax remain unchanged.

Use `oby.project.json` or `--project <file>` to provide package manifests. See
[native packages](native-packages.md) for the schema and distribution layout.
The SDK callback/descriptor ABI remains version 1. Dynamic adapters must export
`oby_native_package_v1` and `oby_native_package_version_v1`.

Embedding hosts using `NativeImports` positional initializers must initialize
the added `requirements` and `requirement_count` fields. Prefer designated or
zero initialization. Free requirements with `native_imports_free`. The core VM
still receives a host resolver and never discovers or loads libraries itself.
`native_run_image` provides optional standard host orchestration around the
independent image loader and VM; custom embeddings can retain their own policy.
