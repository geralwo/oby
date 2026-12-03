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
/* Resolved callable effects; unknown/dynamic targets fail closed. These check
   callable behavior, not argument/capture exclusivity or a spawn transaction. */
uint32_t concurrency_callable_effects(const Sema *sema, ASTNode *callable);
bool concurrency_require_callable(Sema *sema, ASTNode *callable, uint32_t forbidden);
uint32_t concurrency_transfer_requirements(const Type *type);
#endif
