# Migrating hosts and bundles to Oby 0.10

Oby script syntax and ownership rules are unchanged. Compiler/backend/runtime
boundaries and host APIs changed; see [backends](backends.md).

- Distribute only `oby`: it embeds the runtime-only template used for bundles.
  No runner sidecar is required. `OBY_RUNNER` optionally selects a custom template.
  Bundled applications still contain only the runtime, native host and bytecode.
- Use `oby --run-bytecode app.obc` to execute raw artifacts with the same tool.
- Recompile older raw bytecode to use the 0.10 runner/image format 17.
  Existing self-contained older executables retain their own older runner.
- Include `backend/bytecode.h` and call `bytecode_generate`, returning an owned
  `BytecodeProgram`. Call `bytecode_program_free` after VM cleanup. The old
  `compiler/codegen.h`, `codegen_run` and `CompiledProgram` API was removed.
- Bytecode functions, instructions, images and disassembly moved from `vm/` to
  `bytecode/`. The VM executes this public contract.
- Supply `Frontend.natives` declaration metadata before checking. The standard
  host exposes `native_catalog()`; custom hosts can supply only data. Frontend
  teardown retains this borrowed catalog for reuse; its backing data is the
  caller's responsibility. The generated artifact owns its referenced imports.
- The old process-global `native_fingerprint()` API was removed. Images hash
  their own imports; host compatibility is checked during binding.
- Pass a `NativeHost` to `vm_init` or `image_run`. The standard host exposes
  `native_host()`; the VM itself never consults the global native registry.
- Compiled artifacts survive frontend/source/declaration teardown. Function names
  and schemas are owned copies. Host manual cleanup IDs are looked up with
  `drop_schema_find`, rather than reading target caches out of frontend `Type`.
- Application execution and runtime cleanup now stay on the main/calling thread.

## Struct keyword

Use `struct` in place of the former `packed` declaration keyword:

```oby
Vec := struct float[2] { x := Vec[0]; y := Vec[1] }
Vertex := struct { int id; float weight }
Vertex v = [42, 0.5f]
```

Both homogeneous and mixed inline forms retain their layout, value semantics
and existing size limits. `packed` is no longer a declaration keyword.
