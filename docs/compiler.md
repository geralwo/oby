# The OBY compiler

For Oby 0.9 cleanup and `ref<T>` storage semantics, see [memory](memory.md).

The language frontend (`src/compiler/`) lexes, parses and checks source,
producing a typed AST. The separate bytecode target (`src/backend/bytecode.c`)
lowers it to an owned artifact defined in `bytecode/`. The VM consumes that
contract; it has no frontend dependency. See [backends](backends.md).

The combined `oby` CLI coordinates these pieces. Compilation can use a worker
with a larger compiler stack. It frees frontend/source state before running the
VM and native calls on the main thread. `-check` stops after semantic checking;
`-printast` and `-printast-all` print typed trees before frontend teardown.

Sources are looked up in the **embedded table** first (`core/embed.h`) and read
from disk otherwise. The prelude is baked into the binary by `compile.sh`
(`tools/embed_gen.c`), so the compiler finds it from any working directory and
a built binary does not need `src/prelude/` next to it — see `docs/prelude.md`.

Everything the frontend allocates — AST nodes, types, symbols, scopes — lives in
one **arena** (`core/arena.h`): a bump allocator over 64 KiB chunks, freed in a
single call when compilation ends. Nothing in the frontend calls `free`. What
cannot bump-allocate is owned by the arena too: `arena_strndup` for copied
names, `arena_array_new` for the lists (the buffer still grows with `realloc`
and is released by `arena_free`), and `arena_track_free` for raw blocks (a
`use`d file's source). A cycle that keeps its memory would show up as growth in
`tests/frontend_memory_test.c`, which runs `frontend_run`/`frontend_free` in a
loop — the language server runs one cycle per keystroke.

## 1. Lexer

`lexer.c` turns source text into tokens (`TokenKind` in
`include/compiler/lexer.h`). `scan_token` is called on demand; the parser pulls
one token at a time.

- **Newlines are tokens.** `TOKEN_NEWLINE` is emitted, not skipped, because the
  grammar uses it as a statement terminator.
- **Comments** (`// ...`), spaces, tabs and carriage returns are skipped.
- **Numbers** are `digit+ ('.' digit+)? ([eE][+-]? digit+)?`. A `.` joins the
  number only when a digit follows, so `1.method` is `1` `.` `method`.
- **Strings** are scanned to the closing `"`; `\"` does not end them, and a
  `${...}` interpolation is skipped as a whole, so a quote inside it cannot end
  the literal either. Outside interpolations the raw text is kept and the parser
  expands it; inside them the text is code, taken verbatim.
- **Identifiers** must start with a letter. Keywords are not distinguished: the
  parser recognises them contextually.
- A bad character yields `TOKEN_ERROR` carrying a message; the parser reports it.

## 2. Parser

`parser.c` is a hand-written recursive-descent parser. It produces an `ASTNode`
tree (`include/compiler/ast.h`) allocated in the arena.

**Statement termination.** A newline ends a statement. This is implemented in
`advance`: after reading a token, if the next token is a newline *and* the token
just read cannot end a statement, the newline is skipped as whitespace.
`continues_line` lists those tokens — `,` `+` `-` `==` `<` `>` `(` `[` `.` `::`
`->` `=` and the keywords `and` `or` `not`. So `a = 1 b = 2` is two statements,
while `a = 1 +` ⏎ `2` is one.

**Error recovery.** A parse error sets `had_error`; `parse_program` then
`synchronize`s to the next newline and keeps going, so one bad line does not hide
the rest.

**Strings.** `parse_string` expands escapes (`\n`, `\t`, `\r`, `\0`, `\e`, `\\`,
`\"`, `\$`, `\xHH`) and splits `${...}` interpolation into an
`AST_INTERPOLATED_STRING` whose parts are literals and expressions. A body goes
to a **sub-parser** verbatim — it is code, so the enclosing literal's escapes do
not reach inside it — and `interp_body_end` (in `lexer.c`) finds the body's `}`
for the lexer and for this split alike, so the two cannot disagree.

## 3. The AST

Every node has a `kind`, the `token` it started at, and two slots the later
stages fill in:

- `type` — the resolved `Type` (set by sema).
- `sym` — the resolved `Symbol` (set by sema), so codegen does not re-resolve.

`ASTNode.as` is a union of per-kind payloads; `include/compiler/ast.h` lists them
all.

## 4. Sema

`sema.c` is the typechecker. It runs in phases, because OBY allows a definition
to be used before it is written:

1. **`collect_types`** — walks the program and loads `use`d files (pragma-once),
   registering every type name (`NAME = type {...}`, `NAME = struct BASE[N] {...}`,
   enums). Imports resolve relative to the importing file (normalized before
   the pragma-once check).
2. **`collect_defs`** — registers globals, function signatures, members and
   static members, and resolves `extern` names against supplied declaration metadata.
   Signatures are built here so calls can be checked before bodies are.
3. **Check bodies** — walks every statement and expression, resolving paths to
   symbols and annotating each node with its type. Type errors, unknown names and
   arity mismatches are reported here.
4. **`assign_field_offsets` / `assign_global_slots`** — once all types are final,
   lays out each object type's instance members at byte offsets (and records the
   type's total field size), then assigns each global and static member a byte
   offset in the global block (see `docs/vm.md` §4 and `docs/obj.md`).

**Scopes and symbols.** A `Scope` is a name → `Symbol` list with a parent link;
`scope_lookup` walks outward, `scope_lookup_local` looks in one scope. A `Symbol`
carries its `Type`, its kind (`SYM_TYPE`, `SYM_VALUE`, `SYM_FUNC`, `SYM_MEMBER`),
its slot, and — for functions — a `next` link to the next overload.

**Ownership contracts.** After type checking,
`compiler/static_ownership.c` tracks binding capabilities (owned, manual,
reference, shared constant, inline). It validates move parameters, owning
returns, stores, extraction and explicit captures, and joins conditional and
loop states. It does not track allocation identities, loans or reference
lifetimes. An alias cannot perform an owning handoff.

`src/backend/bytecode_ownership.inc` emits typed drops at lexical exits and
full-expression boundaries. Unconditional handoffs close cleanup intervals;
conditional handoffs use local flags. Temporary root spill slots precede call
scratch storage so callees cannot overwrite them. Function cleanup tables
identify roots live at an instruction for VM error unwinding. Shared
`DropSchema` metadata describes concrete field/element/capture destruction;
objects carry no owner records or descriptor pointers.

**Overloads.** Several functions may share a name; `pick_overload` chooses by
exact parameter types first, then by assignability.

**Captures.** Each function body gets a nesting id, and every local remembers
the function that declared it. When a body resolves a name belonging to an
enclosing function, `note_capture` records it on every function literal nested
inside that declaration — so the innermost creation site can copy the value and
each intermediate body can pass it along (`OP_GETUPVAL`).

## 5. Codegen

`src/backend/bytecode.c` walks the typed AST and emits instructions (`docs/vm.md`).

- **Registers are byte offsets.** `reg_alloc(size)` hands out the next free
  offset and `reg_free(size)` gives it back; `frame_size` is the high-water mark.
  A value's size comes from its type (`type_size`).
- **Functions** are compiled on demand: a function literal becomes a `Function`
  with its own code and constant pool, stored as a `CONST_FUNC` constant.
- **Calls** lay out the callee and arguments by size (see `docs/vm.md` §3).
- **Packed vs tagged** is decided by `kind_of`; `gen_expr_as` inserts a `CONV`
  when an expression's kind differs from the target's. A user packed type is
  classified as tagged, so it is byte-copied.
- **Packed member access** is offset arithmetic: `v.x` and `v[0]` fold
  `index × sizeof(element)` into the value's byte offset, and a write to a copy
  (a global, or a packed member of an object) is read-modify-written.
- **Closures** are built at the literal's site: the captured values are
  evaluated into a contiguous register block matching the function's
  `up_off`/`up_size` layout, then `OP_CLOSURE` copies them into a heap `Closure`.
  Inside the body, `gen_symbol_to` falls back to `OP_GETUPVAL` for a symbol that
  is neither a local of the current function (`locals_base` hides enclosing
  ones) nor a global.

The result is a `BytecodeProgram`: the top-level `main` function, every function
it defined, and the global block size.

## 6. Diagnostics

`diag.c` renders every error and warning:

```
tests/type_error.oby:1:9: error: cannot bind 'String' to 'int'
 1 | int x = "hello"
   |         ^^^^^^^
```

The lexer, parser and sema all report through one `Diagnostics`. It holds the
current file and source so it can print the offending line and a caret under the
token. Imports push an **include frame** (`diag_push_include`), so an error inside
a `use`d file also shows how it was reached:

```
  note: imported from tests/script_test.oby:1
```

`diag_summary` prints the final `N errors, M warnings` line.

## 7. The CLI

The command line is parsed by `src/cli.c` (`include/cli.h` states the rules);
`src/main.c` decides what each mode does:

| Invocation | Effect |
|------------|--------|
| `oby <script.oby> [arguments...]` | compile and run |
| `oby -check <script.oby>` | stop after sema (parse + typecheck) |
| `oby -printast <script.oby>` | print the typed AST (when there are no errors) |
| `oby -printast-all <script.oby>` | print the typed AST of every loaded file |
| `oby -emit <script.oby>` | write the parsed script back out as OBY (`ast_emit`) |
| `oby -disasm <script.oby>` | compile and print the bytecode listing (`disasm.c`) |
| `oby --run-bytecode <program.obc>` | execute bytecode without compiling |
| `oby --compile <script.oby> <output.obc>` | write an independent bytecode artifact |
| `oby --bundle <script.oby> <output>` | write a standalone executable |
| `oby --lsp` | speak LSP on stdio |
| `oby -h` / `-v` | help / version |

Everything after the script path belongs to the script, not to `oby`: a flag
written there is not an option. `args()` is the process's command line — how the
binary was invoked, then the script path and its arguments — so
`./build/oby tool.oby -check` runs `tool.oby` with `-check` as `args()[2]`.
`--` ends the options, so `oby -- -dash.oby` runs a script whose name starts
with a dash; the `--` itself stays visible in `args()`, which is the raw command
line.

Help and version answer wherever they appear — `-h` wins over a conflict, but
not over an unknown option (an option that is not an option is reported where it
stands). Two different modes in one line are an error naming both, and `--lsp`
takes no script and no arguments. Diagnostics go to stderr: an error prints its
message and the usage there and exits non-zero, while `-h` prints the usage to
stdout and exits 0.

`-printast` output comes from `ast_printer.c`: an indented tree where each node
shows its kind, its resolved type, and the names involved. `-printast-all` prints
that tree for every loaded unit — the prelude, its imports and the script, each
under a `=== <file> ===` header, in dependency order. `-emit` output comes from
`ast_emit.c`: the source the parser read, conservatively parenthesized. It is not
a formatter — comments are not in the tree — and it stops before checking, so
`i += 1` is written back as itself.

`-disasm` output comes from `src/vm/disasm.c`: one line per instruction, with
the operands decoded per opcode (registers as `R<n>`, globals as `G<n>`,
constants as `K<n>` and their value, natives by name, jumps as their target) and
a header per function. The prelude is compiled like any script, so its functions
are in the listing; the script's own come last. A function literal is named
after the binding it is assigned to (`run`, `vec2i::new`), which is what makes
the listing readable — a literal with no binding stays `anon`. The format is
pinned by `tests/disasm_test.c`, so a codegen change shows up as a diff.

**Standalone artifacts and applications.** `--compile` writes an image using
`bytecode/image.h`; `oby-run` executes it without a compiler. `--bundle` appends
that image to the runtime-only template embedded inside the development tool, or
the optional template selected by `OBY_RUNNER`. The application contains no compiler, LSP
or prelude source and executes on its main thread.

The combined development executable does not serve as the bundle template.
The runtime runner handles embedded payloads before interpreting its own raw-image
arguments. See [backends](backends.md) for ownership, APIs and distribution.

## 8. Tests

`./compile.sh test` builds and runs everything under `tests/`. The build is
incremental — sources compile to `build/obj/` with `-MMD` dependency files, so
only what changed is rebuilt — and parallel (`JOBS=n`, default `nproc`). For
`.oby` files the file name decides how it is run:

| Pattern | Invocation | Expected |
|---------|------------|----------|
| `*_error.oby` | `oby -check <file>` | non-zero exit (compile errors) |
| `*_runtime_error.oby` | `oby <file>` | non-zero exit and a `vm error` line |
| anything else | `oby <file>` | zero exit and output matching `<name>.out` |

So a test that exercises runtime behaviour is simply run; `-check` is what marks
a diagnostics test. `*_runtime_error.oby` is checked before `*_error.oby`,
because the latter is a suffix of the former.

A passing `.oby` test's stdout is compared against a golden file
`tests/<name>.out`, folding CRLF into LF (the repository lives on Windows and
editors can rewrite either side). Apart from line endings the comparison is
exact: a missing or differing golden fails the test, so a wrong value no longer
passes silently — a stray NUL byte or a missing trailing newline is caught.
Behaviour that depends on carriage returns has to be checked inside the test
(see `tests/crlf_test.oby`). After an intended change, `./compile.sh test-update`
rewrites the golden files from the current output.

Each `tests/*.c` is a standalone test of a C primitive (the `Array`, the native
registry). It is compiled against the compiler's objects (`src/`, minus
`main.c`) into its own binary and must exit 0. A test may also drive the built
compiler through the shell (`tests/relocate_test.c` runs `build/oby` from a
foreign working directory to check the embedded prelude).

### Member visibility

Declaration syntax carries `ASTNode.is_private`; typed static declarations use
`AST_MEMBER_ASSIGN.declared_type`. Cloning and source emission preserve both.
Member symbols record visibility and their declaring type. Semantic checking
uses a lexical access owner independently of the receiver/default-initializer
owner, so constructing another type does not grant access to its internals.
Overloads are selected before checking access. Generic instances share their
nominal definition's access rights. Completion filtering uses the same access
predicate and the lexical context recorded on checked expressions.
Visibility does not change layouts, bytecode, or VM access behavior.

### Implicit instance members

Before checking runtime expressions, bare instance members are normalized to
`self.member` paths when a lexical receiver is visible. Parameters and captured
locals shadow members. Non-declaring assignments use the existing member-store
path after normalization, so ownership, reference rebinding, privacy, overloads,
and closure capture use the same checks as explicit access. Type annotations
and declaration targets are not rewritten. Static/unrelated functions cannot
inherit a receiver from the context that happens to check or instantiate them.
Synthetic receiver segments have no source token; tooling still points at the
original member name. Source emission preserves the user's written shorthand.
