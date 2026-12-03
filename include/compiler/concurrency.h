#ifndef OBY_COMPILER_CONCURRENCY_H
#define OBY_COMPILER_CONCURRENCY_H
#include "compiler/sema.h"
#include "interface/concurrency.h"

/* Trusted host review for an exact declaration (name/signature/ownership/ABI).
   Missing or mismatched contracts remain unreviewed. This compiler metadata is
   not yet serialized or an assertion about arbitrary native implementations. */
typedef struct {
    NativeDecl declaration;
    uint32_t effects;
} ConcurrencyNativeContract;

/* Populate concrete function summaries after semantic/ownership checking.
   No ordinary function is rejected because of its effects. Can be rerun with
   reviewed host declarations; previous summaries are replaced, not trusted. */
bool concurrency_analyze(Sema *sema, const ConcurrencyNativeContract *contracts, size_t count);
bool concurrency_check_threads(Sema *sema);
/* Resolved callable effects; unknown/dynamic targets fail closed. These check
   callable behavior, not argument/capture exclusivity or a spawn transaction. */
uint32_t concurrency_callable_effects(const Sema *sema, ASTNode *callable);
ASTNode *concurrency_callable_implementation(const Sema *sema, ASTNode *callable);
uint32_t concurrency_callable_body_effects(const Sema *sema, ASTNode *callable);
/* Parameter-specific loan facts. Move-mode parameters always consume storage.
   Native/dynamic calls and recursive proof cycles remain unknown. */
uint32_t concurrency_parameter_effects(Sema *sema, ASTNode *callable, size_t index);
bool concurrency_parameter_is_scoped(Sema *sema, ASTNode *callable, size_t index);
/* A protected-borrow callback must account for ALL reference operations, not
   only escapes of this parameter. Unrelated references fail closed. */
uint32_t concurrency_scoped_parameter_effects(Sema *sema, ASTNode *callable, size_t index);
/* Scoped region whose managed/reference parameters are all protected inputs. */
uint32_t concurrency_scoped_borrows(Sema *sema, ASTNode *callable);
const Type *concurrency_argument_storage(const Sema *sema, ASTNode *call, size_t index);
bool concurrency_require_callable(Sema *sema, ASTNode *callable, uint32_t forbidden);
uint32_t concurrency_transfer_requirements(const Type *type);
typedef struct {
    ASTNode *value;
    const Type *storage_type; /* concrete stored type after ordinary argument conversion */
} ConcurrencyTransfer;
/* Check proposed ownership handoffs in a concrete function or program region.
   Expressions are borrowed AST identities evaluated at the proposed boundary.
   Checks both preexisting aliases and subsequent parent uses. This proves a
   conservative straight-line/scoped subset; it does not emit a runtime handoff
   or alter ordinary reference semantics. The consumer must implement the moves. */
bool concurrency_require_transfers(Sema *sema, ASTNode *region, const ConcurrencyTransfer *values, size_t count);
#endif
