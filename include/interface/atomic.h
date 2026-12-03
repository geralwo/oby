#ifndef OBY_ATOMIC_INTERFACE_H
#define OBY_ATOMIC_INTERFACE_H
/* Shared operation encoding for bytecode and the resource runtime. */
typedef enum {
    VM_ATOMIC_LOAD, VM_ATOMIC_STORE, VM_ATOMIC_EXCHANGE,
    VM_ATOMIC_COMPARE_EXCHANGE, VM_ATOMIC_FETCH_ADD, VM_ATOMIC_FETCH_SUB
} VMAtomicOperation;
#endif
