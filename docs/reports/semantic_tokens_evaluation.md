# Semantic Tokens Implementation Evaluation

**Date:** 2026-10-14  
**Plan:** `plans/semantic_tokens.md`  
**Status:** NOT IMPLEMENTED

---

## Summary

The codebase has **zero semantic tokens support**. No capability advertisement, no request handler, no classifier. The feature is entirely absent.

---

## Existing Infrastructure (Ready to Use)

| Component | Location | Purpose |
|-----------|----------|---------|
| `token_span` | `src/lsp/server.c:985` | Gets byte span of a token in current buffer; returns `false` for tokens in other files (imports/prelude) |
| `lsp_position_of` | `src/lsp/query.c:36` | Encoding-aware byte offset → LSP position (line/char) |
| `for_each_child` | `src/lsp/query.c:376` | AST traversal — same shape as `scan`/`collect_binds` |
| `emit_symbol` / `emit_member` | `src/lsp/server.c:1009` | Already finds declaration name tokens for `documentSymbol` |
| `resolve_hit` | `src/lsp/query.c:301` | Resolves path segments & member accesses to symbols |
| Symbol kinds | `include/compiler/type.h:29` | `SYM_TYPE`, `SYM_VALUE`, `SYM_FUNC`, `SYM_MEMBER` |
| Test harness | `tests/lsp_test.c` | Frame replay + byte-for-byte comparison |

---

## Missing Implementation (Per Plan)

| Phase | Task | Status |
|-------|------|--------|
| 1 | `semanticTokensProvider` in `initialize` response | ❌ |
| 1 | `textDocument/semanticTokens/full` handler in `handle_message` | ❌ |
| 1 | Classifier walk for **declarations** (types, functions, params, variables, enum members, properties) | ❌ |
| 1 | Token encoding (5-int groups, utf-16 lengths, sorted, non-overlapping) | ❌ |
| 2 | **References**: path segments via `node->as.path.syms` | ❌ |
| 2 | **References**: member accesses via owner type's members scope | ❌ |
| 2 | **References**: `$name` globals, `::` static form | ❌ |
| 3 | **Modifiers**: `declaration`, `static`, `defaultLibrary` | ❌ |
| — | Tests in `tests/lsp_test.c` (two sessions: basic + prelude `defaultLibrary`) | ❌ |

---

## Key Implementation Details from Plan

### Legend (Fixed)
```json
"tokenTypes": ["type","parameter","variable","property","function","method","enumMember"],
"tokenModifiers": ["declaration","static","readonly","defaultLibrary"]
```

### Declaration Mapping (Mirror `emit_symbol`/`emit_member`)
- `AST_BIND` → `variable` (or `function` if `sym->kind == SYM_FUNC`)
- `AST_PARAM` → `parameter`
- Type/enum/packed/alias defs → `type`
- Enum items → `enumMember`
- Static members → `property`

### Reference Mapping (From `node->as.path.syms`)
| `sym->kind` | Condition | Token Type |
|-------------|-----------|------------|
| `SYM_TYPE` | — | `type` |
| `SYM_FUNC` | — | `function` |
| `SYM_MEMBER` | `is_enum_item` | `enumMember` |
| `SYM_MEMBER` | `type->kind == TYPE_FUNC` | `method` |
| `SYM_MEMBER` | otherwise | `property` |
| `SYM_VALUE` | — | `variable` |

### Modifiers (All Cheap)
- `declaration` — this token *is* the declaration
- `static` — segment used `::`, or member `is_static`
- `defaultLibrary` — `token_span` returns `false` (decl in another buffer)

### Encoding
Lengths in UTF-16 code units — use `lsp_position_of` for start/end, take difference.

### One Token Per Path Segment
`a.b.c` colours each name by what it resolves to.

### Critical Invariants
Tokens must be **sorted** (document order) and **non-overlapping** — both are silent failures in editors.

---

## Suggested Implementation Order

1. **Phase 1**: Add capability + handler skeleton + declaration-only classifier + test
2. **Phase 2**: Add reference classification (paths, member accesses, globals, statics)
3. **Phase 3**: Add modifiers
4. **Tests**: Two sessions in `tests/lsp_test.c` per plan

---

## Notes

The infrastructure is solid — the classifier can lean entirely on existing traversal (`for_each_child`), span resolution (`token_span`), position encoding (`lsp_position_of`), and symbol resolution (`resolve_hit` / `node->as.path.syms`).