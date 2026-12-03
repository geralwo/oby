#ifndef OBY_STATIC_OWNERSHIP_H
#define OBY_STATIC_OWNERSHIP_H
#include "compiler/sema.h"
enum { VALUE_INLINE, VALUE_REFERENCE, VALUE_OWNED, VALUE_MANUAL, VALUE_SHARED };
void static_ownership_check(Sema *sema);
#endif
