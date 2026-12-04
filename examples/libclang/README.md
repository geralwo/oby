# Libclang from Oby

This example is being implemented under [the libclang-first plan](../../plans/libclang_first.md).
The first checkpoint supplies pinned authoring inputs and a C ABI baseline;
the Oby walker and binding generator follow in the next milestones.

On x86-64 Linux or WSL, from the repository root:

```sh
python3 examples/libclang/prepare.py
```

Preparation verifies LLVM18.1.1 clang-c headers and the Linux libclang wheel by
SHA256. It reuses the repository's matching library cache where available,
otherwise downloads the pinned wheel. Python and GCC are preparation tools.
Use `--offline` to require existing matching cached inputs.

Inputs, provenance, compiler arguments and the compiled C layout/traversal
oracle stay under `build/libclang/`. The oracle parses a fixture header through
real libclang, skips included declarations, visits function arguments, obtains
layout/error values and releases returned strings and native handles.
Its field offsets are in bits. The initial fixture needs no Clang resource
headers; preparation records that fact rather than assuming a system installation.

The library and its license are cached together. Downloaded libraries and
headers are authoring dependencies, not files that generated C binding consumers
need installed.
