#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "vm/vm.h"
#include "vm/worker_internal.h"
#include "vm/shared.h"
#include "vm/atomic.h"
#include "vm/cancellation.h"
#include "vm/channel.h"
#include "vm/thread.h"
#include "bytecode/program.h"
#include "bytecode/opcode.h"
#include "bytecode/opcode_names.h"
#include "core/alloc_stats.h"
#include "core/array.h"
#include "core/closure.h"
#include "core/object.h"

/* ------------------------------------------------------------------ */
/* Opcode statistics (-DVM_STATS)                                     */
/* ------------------------------------------------------------------ */

/* A profile build: count every dispatch and print the histogram at exit. The
   counts are the stable, machine-independent signal the VM work is measured
   by (wall time corroborates); the `MOVEN` breakdown by size is what tells the
   size-specialized work which sizes matter. Off by default, and the dump goes
   to stderr, so a `-DVM_STATS` build cannot be mistaken for a passing test
   run. */
#ifdef VM_STATS
static _Atomic uint64_t vm_op_counts[OP_COUNT];
static _Atomic uint64_t vm_moven_by_size[256];
static _Atomic bool vm_stats_registered;

static void vm_stats_dump(void) {
    uint64_t total = 0;
    for (int i = 0; i < OP_COUNT; i++) total += vm_op_counts[i];
    if (!total) return;
    fprintf(stderr, "--- opcode counts (total %llu) ---\n",
            (unsigned long long)total);
    for (int i = 0; i < OP_COUNT; i++) {
        if (!vm_op_counts[i]) continue;
        fprintf(stderr, "%6.2f%% %-14s %llu\n",
                100.0 * (double)vm_op_counts[i] / (double)total,
                opcode_name((OpCode)i), (unsigned long long)vm_op_counts[i]);
    }
    fprintf(stderr, "--- MOVEN by size ---\n");
    for (int n = 0; n < 256; n++) {
        if (!vm_moven_by_size[n]) continue;
        fprintf(stderr, "  n=%-3d %llu\n", n,
                (unsigned long long)vm_moven_by_size[n]);
    }
}
#endif

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/* `need` is a byte count. */
static bool stack_ensure(VM *vm, size_t need) {
    if (need <= vm->stack_cap) return true;
    /* Reserve the addressable register range once. malloc leaves untouched
       pages lazy on the supported host; no relocation can invalidate refs. */
    size_t cap = (size_t)VM_FRAMES_MAX * (UINT16_MAX + UINT8_MAX + 16u);
    if (vm->stack || need > cap) return false;
    uint8_t *p = (uint8_t *)malloc(cap);
    if (!p) return false;
    vm->stack = p;
    vm->stack_cap = cap;
    return true;
}

/* Equality of two tagged slots: null equals null, a String compares by
   content, and anything else by identity. Different kinds are never equal. */
static bool values_equal(const void *a, const void *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    const Obj *x = (const Obj *)a, *y = (const Obj *)b;
    if (x->kind != y->kind) return false;
    if (x->kind == OBJ_STRING) return string_equal((const String *)a, (const String *)b);
    return false;
}

/* ------------------------------------------------------------------ */
/* Packed values                                                      */
/* ------------------------------------------------------------------ */

/* Bytes a packed kind occupies. */
static size_t kind_size(int kind) {
    switch (kind) {
        case KIND_BYTE:    return 1;
        case KIND_INT32:
        case KIND_UINT32:
        case KIND_FLOAT32: return 4;
        case KIND_INT64:
        case KIND_UINT64:
        case KIND_FLOAT64: return 8;
        default:           return sizeof(void *);
    }
}

static uint8_t load_byte(const void *slot) { uint8_t value; memcpy(&value, slot, sizeof value); return value; }
static void store_byte(void *slot, uint8_t value) { memcpy(slot, &value, sizeof value); }
static int32_t load_i32(const void *slot) { int32_t value; memcpy(&value, slot, sizeof value); return value; }
static void store_i32(void *slot, int32_t value) { memcpy(slot, &value, sizeof value); }
static uint32_t load_u32(const void *slot) { uint32_t value; memcpy(&value, slot, sizeof value); return value; }
static void store_u32(void *slot, uint32_t value) { memcpy(slot, &value, sizeof value); }
static int64_t load_i64(const void *slot) { int64_t value; memcpy(&value, slot, sizeof value); return value; }
static void store_i64(void *slot, int64_t value) { memcpy(slot, &value, sizeof value); }
static uint64_t load_u64(const void *slot) { uint64_t value; memcpy(&value, slot, sizeof value); return value; }
static void store_u64(void *slot, uint64_t value) { memcpy(slot, &value, sizeof value); }
static float load_f32(const void *slot) { float value; memcpy(&value, slot, sizeof value); return value; }
static void store_f32(void *slot, float value) { memcpy(slot, &value, sizeof value); }
static double load_f64(const void *slot) { double value; memcpy(&value, slot, sizeof value); return value; }
static void store_f64(void *slot, double value) { memcpy(slot, &value, sizeof value); }

/* The integer value of a packed slot, sign- or zero-extended. */
static int64_t read_int(int kind, const uint8_t *p) {
    switch (kind) {
    case KIND_BYTE: { uint8_t value; memcpy(&value, p, sizeof value); return value; }
    case KIND_INT32: { int32_t value; memcpy(&value, p, sizeof value); return value; }
    case KIND_UINT32: { uint32_t value; memcpy(&value, p, sizeof value); return value; }
    case KIND_INT64: { int64_t value; memcpy(&value, p, sizeof value); return value; }
    case KIND_UINT64: { uint64_t value; memcpy(&value, p, sizeof value); return (int64_t)value; }
    default: return 0;
    }
}

/* Write `v` into `p` as a packed value of `kind`. */
static void write_int(int kind, uint8_t *p, int64_t v) {
    switch (kind) {
    case KIND_BYTE: { uint8_t value = (uint8_t)v; memcpy(p, &value, sizeof value); break; }
    case KIND_INT32: { int32_t value = (int32_t)v; memcpy(p, &value, sizeof value); break; }
    case KIND_UINT32: { uint32_t value = (uint32_t)v; memcpy(p, &value, sizeof value); break; }
    case KIND_INT64: memcpy(p, &v, sizeof v); break;
    case KIND_UINT64: { uint64_t value = (uint64_t)v; memcpy(p, &value, sizeof value); break; }
    default: break;
    }
}

static double read_float(int kind, const uint8_t *p) {
    if (kind == KIND_FLOAT64) { double value; memcpy(&value, p, sizeof value); return value; }
    float value; memcpy(&value, p, sizeof value); return value;
}

static void write_float(int kind, uint8_t *p, double v) {
    if (kind == KIND_FLOAT64) memcpy(p, &v, sizeof v);
    else { float value = (float)v; memcpy(p, &value, sizeof value); }
}

static void *read_pointer(const void *slot) {
    void *value; memcpy(&value, slot, sizeof value); return value;
}
static void write_pointer(void *slot, void *value) { memcpy(slot, &value, sizeof value); }

/* Load constant `c` into `dst` as kind `kind`: a tagged constant's payload is
   the pointer itself, a numeric one is written at the slot's width. */
static void load_const(int kind, uint8_t *dst, const Const *c) {
    if (kind == KIND_FLOAT32 || kind == KIND_FLOAT64) write_float(kind, dst, c->as.f);
    else if (kind == KIND_TAGGED) write_pointer(dst,
        c->kind == CONST_STRING ? (void *)c->as.str : (void *)c->as.fn);
    else write_int(kind, dst, c->as.i);
}

/* Convert a packed value at `src` (kind `from`) to kind `to` at `dst`. */
static void convert_value(int from, int to, uint8_t *dst, const uint8_t *src) {
    if (from == to) {
        memmove(dst, src, kind_size(from));
        return;
    }
    bool from_f = (from == KIND_FLOAT32 || from == KIND_FLOAT64);
    bool to_f = (to == KIND_FLOAT32 || to == KIND_FLOAT64);
    if (from_f || to_f) {
        double d = from_f ? read_float(from, src) : (double)read_int(from, src);
        if (to_f) write_float(to, dst, d);
        else write_int(to, dst, (int64_t)d);
    } else {
        write_int(to, dst, read_int(from, src));
    }
}

/* Truthiness of a raw packed value (or a tagged slot when kind is TAGGED). */
static bool raw_truthy(int kind, const uint8_t *p) {
    if (kind == KIND_TAGGED) return read_pointer(p) != NULL;
    if (kind == KIND_FLOAT32 || kind == KIND_FLOAT64) return read_float(kind, p) != 0.0;
    return read_int(kind, p) != 0;
}

/* The result of a comparison opcode on two raw operands. */
static bool cmp_int(OpCode op, int64_t x, int64_t y) {
    switch (op) {
        case OP_EQ: return x == y;
        case OP_NE: return x != y;
        case OP_LT: return x < y;
        case OP_GT: return x > y;
        case OP_LE: return x <= y;
        default:    return x >= y;
    }
}

/* Unsigned comparison, for the unsigned kinds. */
static bool cmp_uint(OpCode op, uint64_t x, uint64_t y) {
    switch (op) {
        case OP_EQ: return x == y;
        case OP_NE: return x != y;
        case OP_LT: return x < y;
        case OP_GT: return x > y;
        case OP_LE: return x <= y;
        default:    return x >= y;
    }
}

static bool cmp_float(OpCode op, double x, double y) {
    switch (op) {
        case OP_EQ: return x == y;
        case OP_NE: return x != y;
        case OP_LT: return x < y;
        case OP_GT: return x > y;
        case OP_LE: return x <= y;
        default:    return x >= y;
    }
}

/* ------------------------------------------------------------------ */
/* The frame pool                                                     */
/* ------------------------------------------------------------------ */

static void vm_error(VM *vm, const char *format, ...) {
    VMError *error = vm->active_error ? vm->active_error : &vm->error;
    if (error->message[0]) return; /* preserve the first failing instruction */
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(error->message, sizeof error->message, format, arguments);
    va_end(arguments);
    size_t length = strlen(error->message);
    if (length && error->message[length - 1] == '\n') error->message[length - 1] = 0;
    size_t used = 0;
    for (int i = vm->frame_count; i > 0 && used + 1 < sizeof error->trace; i--) {
        Frame *frame = &vm->frames[i - 1];
        int n = snprintf(error->trace + used, sizeof error->trace - used, "%s%s:%u",
                         used ? "\n" : "", frame->fn->name ? frame->fn->name : "<anonymous>",
                         frame->ip ? frame->ip - 1 : 0);
        if (n < 0 || (size_t)n >= sizeof error->trace - used) break;
        used += (size_t)n;
    }
}

static void unwind_frames_to(VM *vm, int stop) {
    for (int index = vm->frame_count; index > stop; index--) {
        Frame *frame = &vm->frames[index - 1];
        Function *function = frame->fn;
        size_t pc = frame->ip ? frame->ip - 1 : 0;
        for (size_t i = function->cleanup_count; i > 0; i--) {
            CleanupEntry entry = function->cleanups[i - 1];
            if (pc < entry.begin || pc >= entry.end) continue;
            if (entry.flag != SIZE_MAX && !vm->stack[frame->base + entry.flag]) continue;
            Obj *value;
            void *slot = vm->stack + frame->base + entry.offset;
            memcpy(&value, slot, sizeof value);
            memset(slot, 0, sizeof value);
            if (entry.flag != SIZE_MAX) vm->stack[frame->base + entry.flag] = 0;
            ob_destroy(function->schema, entry.type, value);
        }
    }
    vm->frame_count = stop;
}

static void drop_call_arguments(VM *vm, const Function *function, size_t base) {
    for (size_t i = 0; i < function->cleanup_count; i++) {
        CleanupEntry entry = function->cleanups[i];
        if (!entry.parameter) continue;
        Obj *value;
        void *slot = vm->stack + base + entry.offset;
        memcpy(&value, slot, sizeof value);
        memset(slot, 0, sizeof value);
        ob_destroy(function->schema, entry.type, value);
    }
}

static void replace_typed(VM *vm, Frame *frame, void *slot, const void *source) {
    if (frame->ip >= frame->fn->code_len) return;
    Instruction next = frame->fn->code[frame->ip];
    if (OP_GET(next) != OP_STORE_DROP) return;
    frame->ip++;
    Obj *old, *value;
    memcpy(&old, slot, sizeof old);
    memcpy(&value, source, sizeof value);
    if (old != value) ob_destroy(frame->fn->schema, (uint32_t)OP_C(next), old);
    (void)vm;
}

void vm_init(VM *vm, size_t global_size, const NativeHost *host) {
    memset(vm, 0, sizeof *vm);
    vm->global_size = global_size;
    vm->globals = calloc(1, global_size ? global_size : 1);
    vm->host = host ? *host : (NativeHost){0};
    vm->bindings = NULL;
    vm->binding_count = 0;
    arena_init(&vm->arena);
    runtime_context_init(&vm->runtime);
    atomic_init(&vm->owner, 0);
}

static _Thread_local char thread_identity;

static bool enter_vm(VM *vm, bool reentrant) {
    uintptr_t token = (uintptr_t)&thread_identity, expected = 0;
    if (atomic_compare_exchange_strong_explicit(&vm->owner, &expected, token,
                                               memory_order_acquire, memory_order_relaxed)) return true;
    return reentrant && expected == token;
}

static void leave_vm(VM *vm) {
    if (!vm->entry_depth) atomic_store_explicit(&vm->owner, 0, memory_order_release);
}

static void drop_globals(VM *vm) {
    if (vm->schema && vm->globals) for (size_t i = vm->schema->global_count; i > 0; i--) {
        GlobalDrop entry = vm->schema->globals[i - 1];
        Obj *value;
        memcpy(&value, vm->globals + entry.offset, sizeof value);
        memset(vm->globals + entry.offset, 0, sizeof value);
        ob_destroy(vm->schema, entry.type, value);
    }
    if (vm->globals) memset(vm->globals, 0, vm->global_size);
}

bool vm_close(VM *vm) {
    if (!enter_vm(vm, false)) return false;
    RuntimeContext *previous = runtime_context_exchange(&vm->runtime);
    unwind_frames_to(vm, 0);
    drop_globals(vm);
    drop_schema_release(vm->schema);
    vm->schema = NULL;
    arena_free(&vm->arena);
    runtime_context_dispose(&vm->runtime);
    free(vm->bindings); vm->bindings = NULL; vm->binding_count = 0;
    free(vm->globals);
    free(vm->stack);
    vm->globals = vm->stack = NULL;
    vm->stack_cap = 0;
    bytecode_storage_release(vm->storage);
    vm->storage = NULL;
    vm->program = NULL;
    vm->worker = NULL;
    vm->worker_handoff = false;
    vm->root_ran = false;
    runtime_context_dispose(&vm->runtime); /* release any storage debug poison */
    runtime_context_exchange(previous);
    leave_vm(vm);
    return true;
}

void vm_free(VM *vm) {
    if (!vm_close(vm)) fprintf(stderr, "vm error: cannot free an active VM\n");
}

typedef struct {
    int stop;
    void *result;
    size_t capacity;
    bool capture;
} ExecutionBoundary;

/* Return 2 at the current host boundary, 1 on error, 0 to resume its caller. */
static int return_frame(VM *vm, Frame *frame, size_t offset, size_t bytes, const ExecutionBoundary *boundary) {
    if (vm->frame_count == boundary->stop + 1) {
        if (boundary->capture) {
            if (bytes != frame->fn->result_bytes || bytes > boundary->capacity) {
                vm_error(vm, "callable returned an incompatible result size");
                return 1;
            }
            if (bytes) memmove(boundary->result, vm->stack + frame->base + offset, bytes);
        }
        vm->frame_count--;
        return 2;
    }
    if (bytes) memmove(vm->stack + frame->ret_base, vm->stack + frame->base + offset, bytes);
    vm->frame_count--;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Execution                                                          */
/* ------------------------------------------------------------------ */

#define R(i) read_pointer(vm->stack + f->base + (i))
#define SET_R(i, value) write_pointer(vm->stack + f->base + (i), (value))
/* Keep uncommon wide-value work outside the compact dispatch loop. */
#if defined(__GNUC__)
__attribute__((cold,noinline))
#endif
static int vm_execute_wide(VM *vm, Frame *f, Instruction ins, const ExecutionBoundary *boundary) {
    switch (OP_GET(ins)) {
            case OP_SETGLOBAL_TAGGED_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                size_t offset = WIDE_OFFSET(payload);
                if (offset > vm->global_size || vm->global_size - offset < sizeof(Obj *)) return 1;
                Obj *value = R(OP_A(ins)), *old;
                memcpy(&old, vm->globals + offset, sizeof old);
                if (old != value && OP_N(ins)) ob_destroy(f->fn->schema, (uint32_t)WIDE_SIZE(payload), old);
                memcpy(vm->globals + offset, &value, sizeof value);
                break;

            }
            case OP_TEST_WIDE_SKIP: {
                size_t a = OP_A(ins);
                int kind = (int)OP_N(ins);
                if (raw_truthy(kind, vm->stack + f->base + a)) f->ip += 2;
                break;
            }
            case OP_MOVEN_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t n = (size_t)WIDE_SIZE(payload);
                /* `memmove`: a value whose static type is unknown is copied at
                   the tagged width, which can overlap the destination. */
                if (n) memmove(vm->stack + f->base + a, vm->stack + f->base + b, n);
                break;

            }
            case OP_GETGLOBAL_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t bx = (size_t)OP_BX(ins);
                size_t n = (size_t)WIDE_SIZE(payload);
                if (n) memcpy(vm->stack + f->base + a, vm->globals + bx, n);
                break;

            }
            case OP_SETGLOBAL_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t bx = (size_t)OP_BX(ins);
                size_t n = (size_t)WIDE_SIZE(payload);
                if (n) memcpy(vm->globals + bx, vm->stack + f->base + a, n);
                break;

            }
            case OP_GETFIELD_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)WIDE_OFFSET(payload);
                size_t n = (size_t)WIDE_SIZE(payload);
                uint8_t *dst = vm->stack + f->base + a;
                Obj *obj = (Obj *)read_pointer(vm->stack + f->base + b);
                if (!obj) {
                    vm_error(vm, "member access on null\n");
                    return 1;
                }
                if (obj->kind == OBJ_STRING) {
                    /* String's intrinsic fields, by index. `buffer` is the
                       embedded view, so handing it out allocates nothing. */
                    String *s = (String *)obj;
                    if (c == 0) {
                        /* The view aliases the string's bytes. It is handed
                           out freely: a store of it promotes the parent
                           (`OP_PROMOTE`), so the pool cannot free the bytes
                           while the view is live. */
                        write_pointer(dst, &s->view);
                    } else if (c == 1) {
                        int64_t len = (int64_t)s->length;
                        memcpy(dst, &len, n < sizeof(len) ? n : sizeof(len));
                    } else {
                        memset(dst, 0, n);
                    }
                } else if (obj->kind == OBJ_ARRAY) {
                    if (c == 0) {
                        int64_t len = (int64_t)((Array *)obj)->length;
                        memcpy(dst, &len, n < sizeof(len) ? n : sizeof(len));
                    } else {
                        memset(dst, 0, n);
                    }
                } else if (obj->kind == OBJ_OBJECT) {
                    Object *o = (Object *)obj;
                    size_t size = object_field_size(o);
                    if (c + n > size) {
                        vm_error(vm,
                                "member access out of range (offset %zu, size %zu, object %zu)\n",
                                c, n, size);
                        return 1;
                    }
                    memcpy(dst, object_data(o) + c, n);
                } else {
                    /* Silence here would leave R[A] holding stale bytes. */
                    vm_error(vm, "member access on a non-object\n");
                    return 1;
                }
                break;

            }
            case OP_SETFIELD_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)WIDE_OFFSET(payload);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)WIDE_SIZE(payload);
                Obj *obj = (Obj *)read_pointer(vm->stack + f->base + a);
                if (obj && obj->kind == OBJ_OBJECT) {
                    Object *o = (Object *)obj;
                    size_t size = object_field_size(o);
                    if (b + n > size) {
                        vm_error(vm,
                                "member store out of range (offset %zu, size %zu, object %zu)\n",
                                b, n, size);
                        return 1;
                    }

                    replace_typed(vm, f, object_data(o) + b, vm->stack + f->base + c);
                    object_set_field(o, b, vm->stack + f->base + c, n);
                } else {
                    /* Silence here would silently discard the write. */
                    vm_error(vm, "cannot set a member on %s\n",
                            obj ? "a non-object" : "null");
                    return 1;
                }
                break;

            }
            case OP_APPEND_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                Array *arr = (Array *)read_pointer(vm->stack + f->base + a);
                if (!arr) {
                    vm_error(vm, "append to a non-array\n");
                    return 1;
                }

                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    vm_error(vm, "cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    vm_error(vm, "cannot resize a fixed-size array\n");
                    return 1;
                }
                if (array_push(arr, vm->stack + f->base + b) != 0) {
                    vm_error(vm, "array append failed\n");
                    return 1;
                }
                break;

            }
            case OP_ZERO_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                memset(vm->stack + f->base + OP_A(ins), 0, (size_t)WIDE_SIZE(payload));
                break;

            }
            case OP_RETURN_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = OP_A(ins), b = WIDE_SIZE(payload);
                int status = return_frame(vm, f, a, b, boundary);
                if (status) return status;
                f = &vm->frames[vm->frame_count - 1];
                break;

            }
            case OP_GETUPVAL_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)WIDE_SIZE(payload);
                if (!f->closure || b >= f->fn->up_count) {
                    vm_error(vm, "no such upvalue\n");
                    return 1;
                }
                memcpy(vm->stack + f->base + a,
                       closure_up(f->closure) + f->fn->up_off[b], c);
                break;

            }
            case OP_NEWARRAY_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                (void)payload;
                size_t a = (size_t)OP_A(ins);
                size_t esize = (size_t)WIDE_SIZE(payload);
                size_t cap = (size_t)OP_C(ins);
                int own = (int)OP_N(ins);
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                Array *arr = array_new(esize);
                if (arr && cap && array_reserve(arr, cap) != 0) {
                    array_free(arr);
                    ob_set_arena(NULL);
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                if (own == OWN_ARENA) ob_set_arena(NULL);
                if (!arr) {
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                SET_R(a, arr);
                break;

            }
            case OP_EQPACKED_WIDE:
            case OP_NEPACKED_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)WIDE_SIZE(payload);
                bool eq = memcmp(vm->stack + f->base + b,
                                 vm->stack + f->base + c, n) == 0;
                if (OP_GET(ins) == OP_NEPACKED_WIDE) eq = !eq;
                write_int(KIND_INT32, vm->stack + f->base + a, eq ? 1 : 0);
                break;

            }
            case OP_ADDRFIELD_WIDE: case OP_PTROFFSET_WIDE:
            case OP_LOADREF_WIDE: case OP_STOREREF_WIDE: {
                if (f->ip >= f->fn->code_len) return 1;
                Instruction payload = f->fn->code[f->ip++];
                size_t a = OP_A(ins), b = OP_B(ins), c = WIDE_OFFSET(payload);
                unsigned char *pointer;
                size_t source = opcode_base(OP_GET(ins)) == OP_STOREREF ? a : b;
                memcpy(&pointer, vm->stack + f->base + source, sizeof pointer);
                if (!pointer) { vm_error(vm, "null reference\n"); return 1; }
                if (opcode_base(OP_GET(ins)) == OP_LOADREF)
                    memmove(vm->stack + f->base + a, pointer + c, WIDE_SIZE(payload));
                else if (opcode_base(OP_GET(ins)) == OP_STOREREF)
                    memmove(pointer + c, vm->stack + f->base + b, WIDE_SIZE(payload));
                else {
                    if (opcode_base(OP_GET(ins)) == OP_ADDRFIELD) pointer = (unsigned char *)object_data((Object *)pointer) + c;
                    else if (opcode_base(OP_GET(ins)) == OP_ADDRINDEX) {
                        Array *array = (Array *)pointer;
                        if (array->base.flags & OBJ_F_READONLY) {
                            vm_error(vm, "cannot reference read-only array storage\n"); return 1;
                        }
                        int32_t index; memcpy(&index, vm->stack + f->base + c, sizeof index);
                        if (index < 0 || (size_t)index >= array->length) {
                            vm_error(vm, "array index out of bounds\n"); return 1;
                        }
                        pointer = (unsigned char *)array->buffer + (size_t)index * array->size_of_element;
                    } else pointer += c;
                    memcpy(vm->stack + f->base + a, &pointer, sizeof pointer);
                }
                break;

            }
    default: return 1;
    }
    return 0;
}

/* Keep the dispatch loop independent of cold host/import setup. Inlining
   this single-use function into vm_run regressed the unchanged workloads. */
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static int vm_execute(VM *vm, const ExecutionBoundary *boundary) {
#ifdef VM_STATS
    if (!atomic_exchange_explicit(&vm_stats_registered, true, memory_order_relaxed)) {
        atexit(vm_stats_dump);
    }
#endif
    Frame *f = &vm->frames[vm->frame_count - 1];

/* Registers are byte offsets from the frame base. A tagged register holds a
   pointer to its `Obj` (null is NULL); a packed one holds its bytes. */

    for (;;) {
        if (f->ip >= f->fn->code_len) {
            vm_error(vm, "instruction pointer out of range");
            return 1;
        }
        Instruction ins = f->fn->code[f->ip++];
        switch (OP_GET(ins)) {
            case OP_CHANNEL_NEW: {
                if (OP_B(ins) > f->fn->frame_size || sizeof(int32_t) > f->fn->frame_size - OP_B(ins) ||
                    OP_A(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_A(ins) ||
                    !f->fn->schema || f->fn->result_drop >= f->fn->schema->count) return 1;
                const DropType *type = &f->fn->schema->types[f->fn->result_drop];
                if (type->kind != OBJ_CHANNEL) { vm_error(vm, "invalid Channel constructor layout"); return 1; }
                int32_t capacity;
                memcpy(&capacity, vm->stack + f->base + OP_B(ins), sizeof capacity);
                VMError error;
                Obj *value = vm_channel_create(f->fn, capacity, type->stride,
                    type->element == DROP_NONE ? CONCURRENCY_TRANSFER_INLINE : CONCURRENCY_TRANSFER_OWNED, type->element, &error);
                if (!value) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), value);
                break;
            }
            case OP_CHANNEL_SEND: case OP_CHANNEL_RECEIVE: {
                size_t block = OP_B(ins);
                if (block > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - block ||
                    OP_A(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_A(ins) || OP_C(ins) > 1) return 1;
                bool send = OP_GET(ins) == OP_CHANNEL_SEND;
                size_t size;
                VMError error;
                if (vm_channel_layout(R(block), vm->storage, &size, NULL, &error)) { vm_error(vm, "%s", error.message); return 1; }
                size_t bytes = 2 * sizeof(Obj *) + (send ? size : 0);
                if (bytes > f->fn->frame_size - block) { vm_error(vm, "invalid Channel argument block"); return 1; }
                Obj *token;
                memcpy(&token, vm->stack + f->base + block + sizeof(Obj *) + (send ? size : 0), sizeof token);
                Obj *result = send ? vm_channel_send(R(block), vm->storage, vm->stack + f->base + block + sizeof(Obj *), token, OP_C(ins) != 0, &error) :
                    vm_channel_receive(R(block), vm->storage, token, OP_C(ins) != 0, &error);
                if (!result) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), result);
                break;
            }
            case OP_CHANNEL_CLONE: case OP_CHANNEL_CLOSE: case OP_CHANNEL_STATUS: case OP_CHANNEL_TAKE: {
                size_t output = OP_GET(ins) == OP_CHANNEL_CLOSE ? 0 : OP_GET(ins) == OP_CHANNEL_STATUS ? sizeof(int32_t) :
                    OP_GET(ins) == OP_CHANNEL_TAKE ? OP_C(ins) : sizeof(Obj *);
                if (OP_B(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_B(ins) ||
                    OP_A(ins) > f->fn->frame_size || output > f->fn->frame_size - OP_A(ins)) return 1;
                VMError error;
                if (OP_GET(ins) == OP_CHANNEL_CLOSE) {
                    if (vm_channel_close(R(OP_B(ins)), vm->storage, &error)) { vm_error(vm, "%s", error.message); return 1; }
                } else if (OP_GET(ins) == OP_CHANNEL_STATUS) {
                    VMChannelStatus status;
                    if (vm_channel_result_status(R(OP_B(ins)), vm->storage, &status, &error)) { vm_error(vm, "%s", error.message); return 1; }
                    int32_t answer = (int32_t)status;
                    memcpy(vm->stack + f->base + OP_A(ins), &answer, sizeof answer);
                } else if (OP_GET(ins) == OP_CHANNEL_TAKE) {
                    if (OP_N(ins) > 1) { vm_error(vm, "invalid Channel extraction mode"); return 1; }
                    if (vm_channel_result_take(R(OP_B(ins)), vm->storage, OP_N(ins) != 0,
                        vm->stack + f->base + OP_A(ins), output, f->fn->result_drop, &error)) { vm_error(vm, "%s", error.message); return 1; }
                } else {
                    Obj *value = vm_channel_clone(R(OP_B(ins)), vm->storage, &error);
                    if (!value) { vm_error(vm, "%s", error.message); return 1; }
                    SET_R(OP_A(ins), value);
                }
                break;
            }
            case OP_CANCELLATION_SOURCE: {
                if (OP_A(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_A(ins)) return 1;
                VMError error;
                Obj *value = vm_cancellation_source(f->fn, &error);
                if (!value) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), value);
                break;
            }
            case OP_CANCELLATION_CLONE: case OP_CANCELLATION_TOKEN:
            case OP_CANCELLATION_REQUEST: case OP_CANCELLATION_QUERY: {
                size_t result_size = OP_GET(ins) == OP_CANCELLATION_QUERY ? sizeof(int32_t) :
                    OP_GET(ins) == OP_CANCELLATION_REQUEST ? 0 : sizeof(Obj *);
                if (OP_B(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_B(ins) ||
                    OP_A(ins) > f->fn->frame_size || result_size > f->fn->frame_size - OP_A(ins)) return 1;
                VMError error;
                if (OP_GET(ins) == OP_CANCELLATION_REQUEST) {
                    if (vm_cancellation_request(R(OP_B(ins)), vm->storage, &error)) { vm_error(vm, "%s", error.message); return 1; }
                } else if (OP_GET(ins) == OP_CANCELLATION_QUERY) {
                    bool cancelled;
                    if (vm_cancellation_query(R(OP_B(ins)), vm->storage, &cancelled, &error)) { vm_error(vm, "%s", error.message); return 1; }
                    int32_t answer = cancelled ? 1 : 0;
                    memcpy(vm->stack + f->base + OP_A(ins), &answer, sizeof answer);
                } else {
                    Obj *value = OP_GET(ins) == OP_CANCELLATION_CLONE ? vm_cancellation_clone(R(OP_B(ins)), vm->storage, &error) :
                        vm_cancellation_token(R(OP_B(ins)), vm->storage, &error);
                    if (!value) { vm_error(vm, "%s", error.message); return 1; }
                    SET_R(OP_A(ins), value);
                }
                break;
            }
            case OP_ATOMIC_NEW: {
                size_t width = OP_C(ins), slot = OP_B(ins);
                if ((width != 1 && width != 2 && width != 4 && width != 8) || slot > f->fn->frame_size ||
                    width > f->fn->frame_size - slot || OP_A(ins) > f->fn->frame_size ||
                    sizeof(Obj *) > f->fn->frame_size - OP_A(ins)) { vm_error(vm, "invalid Atomic initial layout"); return 1; }
                uint64_t initial = 0;
                memcpy(&initial, vm->stack + f->base + slot, width);
                VMError error;
                Obj *value = vm_atomic_create(f->fn, width, initial, &error);
                if (!value) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), value);
                break;
            }
            case OP_ATOMIC_CLONE: {
                if (OP_A(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_A(ins) ||
                    OP_B(ins) > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - OP_B(ins)) {
                    vm_error(vm, "invalid Atomic clone layout"); return 1;
                }
                VMError error;
                Obj *value = vm_atomic_clone(R(OP_B(ins)), vm->storage, &error);
                if (!value) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), value);
                break;
            }
            case OP_ATOMIC_VALUE: {
                size_t width = OP_C(ins), block = OP_B(ins), operation = OP_N(ins);
                if ((width != 1 && width != 2 && width != 4 && width != 8) || operation > VM_ATOMIC_FETCH_SUB) {
                    vm_error(vm, "invalid Atomic operation layout"); return 1;
                }
                size_t arguments = sizeof(Obj *) + (operation == VM_ATOMIC_LOAD ? 0 :
                    operation == VM_ATOMIC_COMPARE_EXCHANGE ? width * 2 : width);
                size_t output = operation == VM_ATOMIC_STORE ? 0 : width;
                if (block > f->fn->frame_size || arguments > f->fn->frame_size - block ||
                    OP_A(ins) > f->fn->frame_size || output > f->fn->frame_size - OP_A(ins)) {
                    vm_error(vm, "invalid Atomic argument/result block"); return 1;
                }
                uint64_t operand = 0, expected = 0, observed = 0;
                if (operation != VM_ATOMIC_LOAD) memcpy(&operand, vm->stack + f->base + block + sizeof(Obj *), width);
                if (operation == VM_ATOMIC_COMPARE_EXCHANGE) {
                    expected = operand;
                    memcpy(&operand, vm->stack + f->base + block + sizeof(Obj *) + width, width);
                }
                VMError error;
                if (vm_atomic_apply(R(block), vm->storage, width, (VMAtomicOperation)operation, operand, expected, &observed, NULL, &error)) {
                    vm_error(vm, "%s", error.message); return 1;
                }
                if (output) memcpy(vm->stack + f->base + OP_A(ins), &observed, output);
                break;
            }
            case OP_SHARED_NEW: {
                uint64_t layout;
                memcpy(&layout, vm->stack + f->base + OP_C(ins), sizeof layout);
                size_t size = (uint32_t)layout;
                uint32_t drop = (uint32_t)(layout >> 32);
                if (OP_B(ins) > f->fn->frame_size || size > f->fn->frame_size - OP_B(ins)) return 1;
                VMError error;
                Obj *shared = vm_shared_create(f->fn, vm->stack + f->base + OP_B(ins), size,
                    drop == DROP_NONE ? CONCURRENCY_TRANSFER_INLINE : CONCURRENCY_TRANSFER_OWNED, drop, &error);
                if (!shared) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), shared);
                break;
            }
            case OP_SHARED_CLONE: {
                VMError error;
                Obj *shared = vm_shared_clone(R(OP_B(ins)), vm->storage, &error);
                if (!shared) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), shared);
                break;
            }
            case OP_SHARED_WITH_LOCK: {
                size_t block = OP_B(ins), size = OP_C(ins);
                if (block > f->fn->frame_size || 2 * sizeof(Obj *) > f->fn->frame_size - block ||
                    OP_A(ins) > f->fn->frame_size || size > f->fn->frame_size - OP_A(ins)) return 1;
                Obj *operation;
                memcpy(&operation, vm->stack + f->base + block + sizeof(Obj *), sizeof operation);
                VMError error;
                if (vm_shared_with_lock(vm, R(block), operation, vm->stack + f->base + OP_A(ins), size, &error)) {
                    vm_error(vm, "%s", error.message);
                    if (vm->active_error && error.trace[0]) {
                        size_t length = strlen(vm->active_error->trace);
                        snprintf(vm->active_error->trace + length, sizeof vm->active_error->trace - length, "\ncallback: %s", error.trace);
                    }
                    return 1;
                }
                break;
            }
            case OP_SHARED_WITH_LOCKS: {
                size_t block = OP_B(ins), count = OP_C(ins);
                if (!count || block > f->fn->frame_size ||
                    (count + 1) * sizeof(Obj *) > f->fn->frame_size - block) return 1;
                Obj *operation = R(block);
                Function *callback = operation && operation->kind == OBJ_FUNC ? (Function *)operation :
                    operation && operation->kind == OBJ_CLOSURE ? ((Closure *)operation)->fn : NULL;
                if (!callback || OP_A(ins) > f->fn->frame_size || callback->result_bytes > f->fn->frame_size - OP_A(ins)) {
                    vm_error(vm, "invalid with_locks callback/result layout"); return 1;
                }
                Obj **values = malloc(count * sizeof *values);
                if (!values) { vm_error(vm, "out of memory staging Shared handles"); return 1; }
                memcpy(values, vm->stack + f->base + block + sizeof(Obj *), count * sizeof *values);
                VMError error;
                int status = vm_shared_with_locks(vm, values, count, operation, vm->stack + f->base + OP_A(ins), callback->result_bytes, &error);
                free(values);
                if (status) {
                    vm_error(vm, "%s", error.message);
                    if (vm->active_error && error.trace[0]) {
                        size_t length = strlen(vm->active_error->trace);
                        snprintf(vm->active_error->trace + length, sizeof vm->active_error->trace - length, "\ncallback: %s", error.trace);
                    }
                    return 1;
                }
                break;
            }
            case OP_THREAD_SPAWN: {
                size_t block = OP_B(ins), count = OP_C(ins);
                if (block > f->fn->frame_size || sizeof(Obj *) > f->fn->frame_size - block) return 1;
                Obj *callable; memcpy(&callable, vm->stack + f->base + block, sizeof callable);
                Function *operation = callable && callable->kind == OBJ_FUNC ? (Function *)callable :
                    callable && callable->kind == OBJ_CLOSURE ? ((Closure *)callable)->fn : NULL;
                if (!operation || operation->param_count < 0 || count != (size_t)operation->param_count ||
                    !operation->concurrency.checked || operation->parameter_bytes > f->fn->frame_size - block - sizeof(Obj *)) {
                    vm_error(vm, "invalid thread worker/argument block"); return 1;
                }
                void **inputs = count ? calloc(count, sizeof *inputs) : NULL;
                if (count && !inputs) { vm_error(vm, "out of memory staging thread arguments"); return 1; }
                for (size_t i = 0; i < count; i++) inputs[i] = vm->stack + f->base + block + sizeof(Obj *) + operation->concurrency.parameters[i].offset;
                VMError error;
                Obj *thread = vm_thread_start(vm->program, &callable, inputs, count, &error);
                memcpy(vm->stack + f->base + block, &callable, sizeof callable);
                free(inputs);
                if (!thread) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), thread);
                break;
            }
            case OP_THREAD_JOIN: {
                Obj *thread = R(OP_B(ins));
                VMError error;
                if (vm_thread_join(thread, vm->storage, vm->stack + f->base + OP_A(ins), OP_C(ins), f->fn->result_drop, &error)) {
                    vm_error(vm, "%s", error.message);
                    if (vm->active_error && error.trace[0]) {
                        size_t length = strlen(vm->active_error->trace);
                        snprintf(vm->active_error->trace + length, sizeof vm->active_error->trace - length, "\nworker: %s", error.trace);
                    }
                    return 1;
                }
                break;
            }
            case OP_THREAD_JOIN_RESULT: {
                uint64_t layout;
                memcpy(&layout, vm->stack + f->base + OP_C(ins), sizeof layout);
                VMError error;
                Obj *outcome = vm_thread_join_result(R(OP_B(ins)), vm->storage, (uint32_t)layout, (uint32_t)(layout >> 32), &error);
                if (!outcome) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), outcome);
                break;
            }
            case OP_THREAD_OUTCOME_OK: {
                VMError error;
                int32_t ok;
                if (vm_thread_outcome_ok(R(OP_B(ins)), &ok, &error)) { vm_error(vm, "%s", error.message); return 1; }
                memcpy(vm->stack + f->base + OP_A(ins), &ok, sizeof ok);
                break;
            }
            case OP_THREAD_OUTCOME_ERROR:
            case OP_THREAD_OUTCOME_TRACE: {
                VMError error;
                String *message = vm_thread_outcome_text(R(OP_B(ins)), OP_GET(ins) == OP_THREAD_OUTCOME_TRACE, &error);
                if (!message) { vm_error(vm, "%s", error.message); return 1; }
                SET_R(OP_A(ins), message);
                break;
            }
            case OP_THREAD_OUTCOME_VALUE: {
                VMError error;
                if (vm_thread_outcome_value(R(OP_B(ins)), vm->storage, vm->stack + f->base + OP_A(ins),
                        OP_C(ins), f->fn->result_drop, &error)) {
                    vm_error(vm, "%s", error.message);
                    if (vm->active_error && error.trace[0]) {
                        size_t length = strlen(vm->active_error->trace);
                        snprintf(vm->active_error->trace + length, sizeof vm->active_error->trace - length, "\nworker: %s", error.trace);
                    }
                    return 1;
                }
                break;
            }
            case OP_HALT:
                if (boundary->capture) {
                    vm_error(vm, "callable executed a program halt");
                    return 1;
                }
                unwind_frames_to(vm, boundary->stop);
                return 0;

            case OP_ADDRLOCAL: {
                void *pointer = vm->stack + f->base + OP_B(ins);
                memcpy(vm->stack + f->base + OP_A(ins), &pointer, sizeof pointer);
                break;
            }
            case OP_ADDRGLOBAL: {
                void *pointer = vm->globals + OP_BX(ins);
                memcpy(vm->stack + f->base + OP_A(ins), &pointer, sizeof pointer);
                break;
            }
            case OP_ADDRUPVAL: {
                if (!f->closure || OP_B(ins) >= f->fn->up_count) return 1;
                void *pointer = closure_up(f->closure) + f->fn->up_off[OP_B(ins)];
                memcpy(vm->stack + f->base + OP_A(ins), &pointer, sizeof pointer);
                break;
            }
            case OP_ADDRFIELD: case OP_ADDRINDEX: case OP_PTROFFSET:
            case OP_LOADREF: case OP_STOREREF: {
                size_t a = OP_A(ins), b = OP_B(ins), c = OP_C(ins);
                unsigned char *pointer;
                size_t source = OP_GET(ins) == OP_STOREREF ? a : b;
                memcpy(&pointer, vm->stack + f->base + source, sizeof pointer);
                if (!pointer) { vm_error(vm, "null reference\n"); return 1; }
                if (OP_GET(ins) == OP_LOADREF)
                    memcpy(vm->stack + f->base + a, pointer + c, OP_N(ins));
                else if (OP_GET(ins) == OP_STOREREF)
                    memcpy(pointer + c, vm->stack + f->base + b, OP_N(ins));
                else {
                    if (OP_GET(ins) == OP_ADDRFIELD) pointer = (unsigned char *)object_data((Object *)pointer) + c;
                    else if (OP_GET(ins) == OP_ADDRINDEX) {
                        Array *array = (Array *)pointer;
                        if (array->base.flags & OBJ_F_READONLY) {
                            vm_error(vm, "cannot reference read-only array storage\n"); return 1;
                        }
                        int32_t index; memcpy(&index, vm->stack + f->base + c, sizeof index);
                        if (index < 0 || (size_t)index >= array->length) {
                            vm_error(vm, "array index out of bounds\n"); return 1;
                        }
                        pointer = (unsigned char *)array->buffer + (size_t)index * array->size_of_element;
                    } else pointer += c;
                    memcpy(vm->stack + f->base + a, &pointer, sizeof pointer);
                }
                break;
            }

            case OP_LOADK: {
                size_t a = (size_t)OP_A(ins);
                int kind = (int)OP_N(ins);
                load_const(kind, vm->stack + f->base + a, &f->fn->consts[OP_BX(ins)]);
                break;
            }

            case OP_LOADNIL:
                SET_R(OP_A(ins), NULL);
                break;

            case OP_ZERO: {
                memset(vm->stack + f->base + OP_A(ins), 0, (size_t)OP_B(ins));
                break;
            }

            case OP_DROP_TYPED:
            case OP_DROP_IF: {
                size_t a = OP_A(ins);
                bool conditional = OP_GET(ins) == OP_DROP_IF;
                if (conditional && !vm->stack[f->base + OP_B(ins)]) break;
                if (conditional) vm->stack[f->base + OP_B(ins)] = 0;
                Obj *value = R(a);
                SET_R(a, NULL);
                ob_destroy(f->fn->schema, (uint32_t)(conditional ? OP_C(ins) : OP_BX(ins)), value);
                break;
            }
            case OP_STORE_DROP: break;
            case OP_EXTRACT_UPVAL: {
                size_t index = OP_B(ins);
                if (!f->closure || index >= f->fn->up_count) return 1;
                void *slot = closure_up(f->closure) + f->fn->up_off[index];
                memcpy(vm->stack + f->base + OP_A(ins), slot, sizeof(Obj *));
                memset(slot, 0, sizeof(Obj *));
                break;
            }
            case OP_EXTRACT_FIELD: {
                Object *object = (Object *)R(OP_B(ins));
                size_t offset = OP_C(ins);
                if (!object || offset + sizeof(Obj *) > object_field_size(object)) return 1;
                memcpy(vm->stack + f->base + OP_A(ins), object_data(object) + offset, sizeof(Obj *));
                memset(object_data(object) + offset, 0, sizeof(Obj *));
                break;
            }
            case OP_EXTRACT_INDEX: {
                Array *array = (Array *)R(OP_B(ins));
                int32_t index;
                memcpy(&index, vm->stack + f->base + OP_C(ins), sizeof index);
                if (!array || (array->base.flags & OBJ_F_READONLY) || index < 0 || (size_t)index >= array->length) return 1;
                void *slot = array_get(array, (size_t)index);
                memcpy(vm->stack + f->base + OP_A(ins), slot, sizeof(Obj *));
                memset(slot, 0, sizeof(Obj *));
                break;
            }
            case OP_MOVE:
                SET_R(OP_A(ins), R(OP_B(ins)));
                break;

            case OP_MOVEN: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t n = (size_t)OP_N(ins);
                /* `memmove`: a value whose static type is unknown is copied at
                   the tagged width, which can overlap the destination. */
                if (n) memmove(vm->stack + f->base + a, vm->stack + f->base + b, n);
                break;
            }

            case OP_GETGLOBAL: {
                size_t a = (size_t)OP_A(ins);
                size_t bx = (size_t)OP_BX(ins);
                size_t n = (size_t)OP_N(ins);
                if (n) memcpy(vm->stack + f->base + a, vm->globals + bx, n);
                break;
            }

            case OP_SETGLOBAL: {
                size_t a = (size_t)OP_A(ins);
                size_t bx = (size_t)OP_BX(ins);
                size_t n = (size_t)OP_N(ins);
                if (n) memcpy(vm->globals + bx, vm->stack + f->base + a, n);
                break;
            }

            case OP_SETGLOBAL_TAGGED: {
                size_t offset = OP_B(ins);
                if (offset > vm->global_size || vm->global_size - offset < sizeof(Obj *)) return 1;
                Obj *value = R(OP_A(ins)), *old;
                memcpy(&old, vm->globals + offset, sizeof old);
                if (old != value && OP_N(ins)) ob_destroy(f->fn->schema, (uint32_t)OP_C(ins), old);
                memcpy(vm->globals + offset, &value, sizeof value);
                break;
            }

            case OP_MOVE_GLOBAL: {
                size_t offset = OP_BX(ins);
                if (offset > vm->global_size || vm->global_size - offset < sizeof(Obj *)) return 1;
                memcpy(vm->stack + f->base + OP_A(ins), vm->globals + offset, sizeof(Obj *));
                memset(vm->globals + offset, 0, sizeof(Obj *));
                break;
            }

            case OP_TAKE_ARG: {
                break;
            }

            case OP_ADD_INT:
            case OP_SUB_INT:
            case OP_MUL_INT:
            case OP_DIV_INT:
            case OP_MOD_INT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                bool div = (op == OP_DIV_INT || op == OP_MOD_INT);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                bool zero = false;
                switch (kind) {
                    case KIND_BYTE: {
                        uint8_t x = load_byte(pb), y = load_byte(pc);
                        if (div && y == 0) { zero = true; break; }
                        store_byte(pa, op == OP_ADD_INT ? (uint8_t)(x + y)
                                       : op == OP_SUB_INT ? (uint8_t)(x - y)
                                       : op == OP_MUL_INT ? (uint8_t)(x * y)
                                       : op == OP_DIV_INT ? (uint8_t)(x / y)
                                       : (uint8_t)(x % y));
                        break;
                    }
                    case KIND_INT64: {
                        int64_t x = load_i64(pb), y = load_i64(pc);
                        if (div && y == 0) { zero = true; break; }
                        store_i64(pa, op == OP_ADD_INT ? x + y
                                       : op == OP_SUB_INT ? x - y
                                       : op == OP_MUL_INT ? x * y
                                       : op == OP_DIV_INT ? x / y
                                       : x % y);
                        break;
                    }
                    case KIND_UINT32: {
                        uint32_t x = load_u32(pb), y = load_u32(pc);
                        if (div && y == 0) { zero = true; break; }
                        store_u32(pa, op == OP_ADD_INT ? x + y
                                        : op == OP_SUB_INT ? x - y
                                        : op == OP_MUL_INT ? x * y
                                        : op == OP_DIV_INT ? x / y
                                        : x % y);
                        break;
                    }
                    case KIND_UINT64: {
                        uint64_t x = load_u64(pb), y = load_u64(pc);
                        if (div && y == 0) { zero = true; break; }
                        store_u64(pa, op == OP_ADD_INT ? x + y
                                        : op == OP_SUB_INT ? x - y
                                        : op == OP_MUL_INT ? x * y
                                        : op == OP_DIV_INT ? x / y
                                        : x % y);
                        break;
                    }
                    default: {
                        int32_t x = load_i32(pb), y = load_i32(pc);
                        if (div && y == 0) { zero = true; break; }
                        store_i32(pa, op == OP_ADD_INT ? x + y
                                       : op == OP_SUB_INT ? x - y
                                       : op == OP_MUL_INT ? x * y
                                       : op == OP_DIV_INT ? x / y
                                       : x % y);
                        break;
                    }
                }
                if (zero) {
                    vm_error(vm, "division by zero\n");
                    return 1;
                }
                break;
            }

            case OP_ADD_FLOAT:
            case OP_SUB_FLOAT:
            case OP_MUL_FLOAT:
            case OP_DIV_FLOAT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                if (kind == KIND_FLOAT64) {
                    double x = load_f64(pb), y = load_f64(pc);
                    store_f64(pa, op == OP_ADD_FLOAT ? x + y
                                  : op == OP_SUB_FLOAT ? x - y
                                  : op == OP_MUL_FLOAT ? x * y
                                  : x / y);
                } else {
                    float x = load_f32(pb), y = load_f32(pc);
                    store_f32(pa, op == OP_ADD_FLOAT ? x + y
                                 : op == OP_SUB_FLOAT ? x - y
                                 : op == OP_MUL_FLOAT ? x * y
                                 : x / y);
                }
                break;
            }

            case OP_NEG_INT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                switch (kind) {
                    case KIND_BYTE:  store_byte(pa, (uint8_t)(-load_byte(pb))); break;
                    case KIND_INT64: store_i64(pa, -load_i64(pb)); break;
                    case KIND_UINT32: store_u32(pa, (uint32_t)(-load_u32(pb))); break;
                    case KIND_UINT64: store_u64(pa, (uint64_t)(-load_u64(pb))); break;
                    default:         store_i32(pa, -load_i32(pb)); break;
                }
                break;
            }

            case OP_NEG_FLOAT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                if (kind == KIND_FLOAT64) store_f64(pa, -load_f64(pb));
                else store_f32(pa, -load_f32(pb));
                break;
            }

            case OP_BAND:
            case OP_BOR:
            case OP_BXOR: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                switch (kind) {
                    case KIND_BYTE: {
                        uint8_t x = load_byte(pb), y = load_byte(pc);
                        store_byte(pa, op == OP_BAND ? (uint8_t)(x & y)
                                       : op == OP_BOR ? (uint8_t)(x | y)
                                       : (uint8_t)(x ^ y));
                        break;
                    }
                    case KIND_INT32:
                    case KIND_UINT32: {
                        uint32_t x = load_u32(pb), y = load_u32(pc);
                        store_u32(pa, op == OP_BAND ? (x & y)
                                        : op == OP_BOR ? (x | y)
                                        : (x ^ y));
                        break;
                    }
                    case KIND_INT64:
                    case KIND_UINT64: {
                        uint64_t x = load_u64(pb), y = load_u64(pc);
                        store_u64(pa, op == OP_BAND ? (x & y)
                                        : op == OP_BOR ? (x | y)
                                        : (x ^ y));
                        break;
                    }
                    default: break;
                }
                break;
            }

            case OP_SHL:
            case OP_SHRU:
            case OP_SAR: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                int64_t count = read_int(KIND_INT64, vm->stack + f->base + c);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                unsigned long long bits = 0;
                switch (kind) {
                    case KIND_BYTE:   bits = 8;  break;
                    case KIND_INT32:
                    case KIND_UINT32: bits = 32; break;
                    case KIND_INT64:
                    case KIND_UINT64: bits = 64; break;
                    default: break;
                }
                if (bits == 0 || count < 0 || (unsigned long long)count >= bits) {
                    vm_error(vm, "shift count out of range\n");
                    return 1;
                }
                switch (kind) {
                    case KIND_BYTE: {
                        uint8_t x = load_byte(pb);
                        store_byte(pa, op == OP_SHL ? (uint8_t)(x << count)
                                       : (uint8_t)(x >> count));
                        break;
                    }
                    case KIND_INT32: {
                        int32_t x = load_i32(pb);
                        store_i32(pa, op == OP_SHL ? (int32_t)((uint32_t)x << count)
                                       : op == OP_SAR ? (x >> count)
                                       : (int32_t)((uint32_t)x >> count));
                        break;
                    }
                    case KIND_UINT32: {
                        uint32_t x = load_u32(pb);
                        store_u32(pa, op == OP_SHL ? (x << count) : (x >> count));
                        break;
                    }
                    case KIND_INT64: {
                        int64_t x = load_i64(pb);
                        store_i64(pa, op == OP_SHL ? (int64_t)((uint64_t)x << count)
                                       : op == OP_SAR ? (x >> count)
                                       : (int64_t)((uint64_t)x >> count));
                        break;
                    }
                    case KIND_UINT64: {
                        uint64_t x = load_u64(pb);
                        store_u64(pa, op == OP_SHL ? (x << count) : (x >> count));
                        break;
                    }
                    default: break;
                }
                break;
            }

            case OP_BNOT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                switch (kind) {
                    case KIND_BYTE:   store_byte(pa, (uint8_t)~load_byte(pb)); break;
                    case KIND_INT32:
                    case KIND_UINT32: store_u32(pa, ~load_u32(pb)); break;
                    case KIND_INT64:
                    case KIND_UINT64: store_u64(pa, ~load_u64(pb)); break;
                    default: break;
                }
                break;
            }

            case OP_EQ:
            case OP_NE:
            case OP_LT:
            case OP_GT:
            case OP_LE:
            case OP_GE: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                bool res;
                switch (kind) {
                    case KIND_BYTE:
                        res = cmp_int(op, load_byte(pb), load_byte(pc));
                        break;
                    case KIND_INT32:
                        res = cmp_int(op, load_i32(pb), load_i32(pc));
                        break;
                    case KIND_UINT32:
                        res = cmp_uint(op, load_u32(pb), load_u32(pc));
                        break;
                    case KIND_INT64:
                        res = cmp_int(op, load_i64(pb), load_i64(pc));
                        break;
                    case KIND_UINT64:
                        res = cmp_uint(op, load_u64(pb), load_u64(pc));
                        break;
                    case KIND_FLOAT32:
                        res = cmp_float(op, load_f32(pb), load_f32(pc));
                        break;
                    case KIND_FLOAT64:
                        res = cmp_float(op, load_f64(pb), load_f64(pc));
                        break;
                    default: {
                        void *x = read_pointer(pb), *y = read_pointer(pc);
                        if (op == OP_EQ) res = values_equal(x, y);
                        else if (op == OP_NE) res = !values_equal(x, y);
                        else if (x && y && ((const Obj *)x)->kind == OBJ_STRING &&
                                 ((const Obj *)y)->kind == OBJ_STRING) {
                            const String *xs = (const String *)x, *ys = (const String *)y;
                            size_t n = xs->length < ys->length ? xs->length : ys->length;
                            int cmp = memcmp(string_data(xs), string_data(ys), n);
                            if (cmp == 0) cmp = (xs->length > ys->length)
                                                    - (xs->length < ys->length);
                            res = op == OP_LT ? cmp < 0
                                : op == OP_GT ? cmp > 0
                                : op == OP_LE ? cmp <= 0 : cmp >= 0;
                        } else {
                            res = false;
                        }
                        break;
                    }
                }
                write_int(KIND_INT32, vm->stack + f->base + a, res ? 1 : 0);
                break;
            }

            case OP_EQPACKED:
            case OP_NEPACKED: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)OP_N(ins);
                bool eq = memcmp(vm->stack + f->base + b,
                                 vm->stack + f->base + c, n) == 0;
                if (OP_GET(ins) == OP_NEPACKED) eq = !eq;
                write_int(KIND_INT32, vm->stack + f->base + a, eq ? 1 : 0);
                break;
            }

            case OP_NOT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                bool t = raw_truthy(kind, vm->stack + f->base + b);
                write_int(KIND_INT32, vm->stack + f->base + a, t ? 0 : 1);
                break;
            }

            case OP_JMP:
                f->ip = (uint32_t)((int32_t)f->ip + OP_SBX(ins));
                break;

            case OP_TEST: {
                size_t a = (size_t)OP_A(ins);
                int kind = (int)OP_N(ins);
                if (raw_truthy(kind, vm->stack + f->base + a)) f->ip++;
                break;
            }

            case OP_GETFIELD: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)OP_N(ins);
                uint8_t *dst = vm->stack + f->base + a;
                Obj *obj = (Obj *)read_pointer(vm->stack + f->base + b);
                if (!obj) {
                    vm_error(vm, "member access on null\n");
                    return 1;
                }
                if (obj->kind == OBJ_STRING) {
                    /* String's intrinsic fields, by index. `buffer` is the
                       embedded view, so handing it out allocates nothing. */
                    String *s = (String *)obj;
                    if (c == 0) {
                        /* The view aliases the string's bytes. It is handed
                           out freely: a store of it promotes the parent
                           (`OP_PROMOTE`), so the pool cannot free the bytes
                           while the view is live. */
                        write_pointer(dst, &s->view);
                    } else if (c == 1) {
                        int64_t len = (int64_t)s->length;
                        memcpy(dst, &len, n < sizeof(len) ? n : sizeof(len));
                    } else {
                        memset(dst, 0, n);
                    }
                } else if (obj->kind == OBJ_ARRAY) {
                    if (c == 0) {
                        int64_t len = (int64_t)((Array *)obj)->length;
                        memcpy(dst, &len, n < sizeof(len) ? n : sizeof(len));
                    } else {
                        memset(dst, 0, n);
                    }
                } else if (obj->kind == OBJ_OBJECT) {
                    Object *o = (Object *)obj;
                    size_t size = object_field_size(o);
                    if (c + n > size) {
                        vm_error(vm,
                                "member access out of range (offset %zu, size %zu, object %zu)\n",
                                c, n, size);
                        return 1;
                    }
                    memcpy(dst, object_data(o) + c, n);
                } else {
                    /* Silence here would leave R[A] holding stale bytes. */
                    vm_error(vm, "member access on a non-object\n");
                    return 1;
                }
                break;
            }

            case OP_SETFIELD: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)OP_N(ins);
                Obj *obj = (Obj *)read_pointer(vm->stack + f->base + a);
                if (obj && obj->kind == OBJ_OBJECT) {
                    Object *o = (Object *)obj;
                    size_t size = object_field_size(o);
                    if (b + n > size) {
                        vm_error(vm,
                                "member store out of range (offset %zu, size %zu, object %zu)\n",
                                b, n, size);
                        return 1;
                    }

                    replace_typed(vm, f, object_data(o) + b, vm->stack + f->base + c);
                    object_set_field(o, b, vm->stack + f->base + c, n);
                } else {
                    /* Silence here would silently discard the write. */
                    vm_error(vm, "cannot set a member on %s\n",
                            obj ? "a non-object" : "null");
                    return 1;
                }
                break;
            }

            case OP_CONV: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                convert_value((int)OP_C(ins), (int)OP_N(ins),
                              vm->stack + f->base + a, vm->stack + f->base + b);
                break;
            }

            case OP_NEWSTRING: {
                String *value = string_new("");
                if (!value) { vm_error(vm, "out of memory\n"); return 1; }
                SET_R(OP_A(ins), value);
                break;
            }
            case OP_NEWOBJ: {
                int own = (int)OP_N(ins);
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                Object *o = object_new((size_t)OP_BX(ins));
                if (own == OWN_ARENA) ob_set_arena(NULL);
                if (!o) { vm_error(vm, "out of memory\n"); return 1; }
                SET_R(OP_A(ins), (void *)o);
                break;
            }

            case OP_NEWARRAY: {
                size_t a = (size_t)OP_A(ins);
                size_t esize = (size_t)OP_B(ins);
                size_t cap = (size_t)OP_C(ins);
                int own = (int)OP_N(ins);
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                Array *arr = array_new(esize);
                if (arr && cap && array_reserve(arr, cap) != 0) {
                    array_free(arr);
                    ob_set_arena(NULL);
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                if (own == OWN_ARENA) ob_set_arena(NULL);
                if (!arr) {
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                SET_R(a, arr);
                break;
            }

            case OP_APPEND: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                Array *arr = (Array *)read_pointer(vm->stack + f->base + a);
                if (!arr) {
                    vm_error(vm, "append to a non-array\n");
                    return 1;
                }

                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    vm_error(vm, "cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    vm_error(vm, "cannot resize a fixed-size array\n");
                    return 1;
                }
                if (array_push(arr, vm->stack + f->base + b) != 0) {
                    vm_error(vm, "array append failed\n");
                    return 1;
                }
                break;
            }

            case OP_GETINDEX: {
                size_t a = (size_t)OP_A(ins);
                Array *arr = (Array *)read_pointer(vm->stack + f->base + OP_B(ins));
                if (!arr) {
                    vm_error(vm, "index into a non-array\n");
                    return 1;
                }
                int32_t i = read_int(KIND_INT32, vm->stack + f->base + OP_C(ins));
                if (i < 0 || (size_t)i >= arr->length) {
                    vm_error(vm, "index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                memcpy(vm->stack + f->base + a,
                       (const uint8_t *)arr->buffer + (size_t)i * arr->size_of_element,
                       arr->size_of_element);
                break;
            }

            case OP_SETINDEX: {
                Array *arr = (Array *)read_pointer(vm->stack + f->base + OP_A(ins));
                if (!arr) {
                    vm_error(vm, "index into a non-array\n");
                    return 1;
                }


                if (arr->base.flags & OBJ_F_READONLY) {
                    vm_error(vm, "cannot write a string's bytes through its view\n");
                    return 1;
                }
                int32_t i = read_int(KIND_INT32, vm->stack + f->base + OP_B(ins));
                if (i < 0 || (size_t)i >= arr->length) {
                    vm_error(vm, "index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                replace_typed(vm, f, array_get(arr, (size_t)i), vm->stack + f->base + OP_C(ins));
                array_set(arr, (size_t)i, vm->stack + f->base + OP_C(ins));
                break;
            }

            case OP_ARRAY_SWAP: {
                Array *arr = (Array *)R(OP_A(ins));
                int32_t left, right;
                memcpy(&left, vm->stack + f->base + OP_B(ins), sizeof left);
                memcpy(&right, vm->stack + f->base + OP_C(ins), sizeof right);
                if (!arr || (arr->base.flags & OBJ_F_READONLY) || left < 0 || right < 0 ||
                    (size_t)left >= arr->length || (size_t)right >= arr->length) {
                    vm_error(vm, "invalid array swap\n");
                    return 1;
                }
                array_swap(arr, (size_t)left, (size_t)right);
                break;
            }

            case OP_ARRAY_BORROW: {
                break;
            }

            case OP_ARRAY_POP: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                Array *arr = (Array *)read_pointer(vm->stack + f->base + a);
                if (!arr) {
                    vm_error(vm, "pop from a non-array\n");
                    return 1;
                }

                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    vm_error(vm, "cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    vm_error(vm, "cannot resize a fixed-size array\n");
                    return 1;
                }
                void *result = vm->stack + f->base + b;
                if (!array_pop(arr, result)) {
                    vm_error(vm, "pop from an empty array\n");
                    return 1;
                }
                break;
            }

            case OP_ARRAY_INSERT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                Array *arr = (Array *)read_pointer(vm->stack + f->base + a);
                if (!arr) {
                    vm_error(vm, "insert into a non-array\n");
                    return 1;
                }

                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    vm_error(vm, "cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    vm_error(vm, "cannot resize a fixed-size array\n");
                    return 1;
                }
                int32_t i = read_int(KIND_INT32, vm->stack + f->base + b);
                if (i < 0 || (size_t)i > arr->length) {
                    vm_error(vm, "insert index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                if (array_insert(arr, (size_t)i, vm->stack + f->base + c) != 0) {
                    vm_error(vm, "array insert failed\n");
                    return 1;
                }
                break;
            }

            case OP_ARRAY_REMOVE: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                Array *arr = (Array *)read_pointer(vm->stack + f->base + a);
                if (!arr) {
                    vm_error(vm, "remove from a non-array\n");
                    return 1;
                }

                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    vm_error(vm, "cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    vm_error(vm, "cannot resize a fixed-size array\n");
                    return 1;
                }
                int32_t i = read_int(KIND_INT32, vm->stack + f->base + b);
                if (i < 0 || (size_t)i >= arr->length) {
                    vm_error(vm, "remove index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                void *result = vm->stack + f->base + c;
                array_remove(arr, (size_t)i, result);
                break;
            }

            case OP_ARRAY_FIXED: {
                Array *arr = (Array *)read_pointer(vm->stack + f->base + OP_A(ins));
                if (arr) arr->base.flags |= OBJ_F_FIXED;
                break;
            }

            case OP_ARRAY_REPEAT: {
                /* `[expr; n]` with a runtime count: append R[C] to arr(R[A]),
                   R[B] (int32) times. */
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int64_t count = read_int(KIND_INT32, vm->stack + f->base + b);
                if (count < 0) {
                    vm_error(vm, "repeat count is negative\n");
                    return 1;
                }
                Array *arr = (Array *)read_pointer(vm->stack + f->base + a);
                if (!arr) {
                    vm_error(vm, "append to a non-array\n");
                    return 1;
                }
                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    vm_error(vm, "cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    vm_error(vm, "cannot resize a fixed-size array\n");
                    return 1;
                }
                if (count > 0 && array_reserve(arr, (size_t)count) != 0) {
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                for (int64_t i = 0; i < count; i++)
                    if (array_push(arr, vm->stack + f->base + c) != 0) return 1;
                break;
            }

            case OP_CALL: {
                size_t a = (size_t)OP_A(ins);
                Obj *callee = (Obj *)read_pointer(vm->stack + f->base + a);
                Function *fn;
                Closure *cl = NULL;
                if (callee && callee->kind == OBJ_CLOSURE) {
                    cl = (Closure *)callee;
                    fn = cl->fn;
                } else if (callee && callee->kind == OBJ_FUNC) {
                    fn = (Function *)callee;
                } else {
                    vm_error(vm, "attempt to call a non-function\n");
                    return 1;
                }
                if (vm->frame_count >= VM_FRAMES_MAX) {
                    drop_call_arguments(vm, fn, f->base + a + sizeof(void *));
                    vm_error(vm, "call stack overflow\n");
                    return 1;
                }
                size_t source_base = f->base + a + sizeof(void *);
                size_t base = fn->align_frame ? (source_base + 7u) & ~(size_t)7u : source_base;
                if (!stack_ensure(vm, base + fn->frame_size + sizeof(void *))) {
                    drop_call_arguments(vm, fn, source_base);
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                if (base != source_base && fn->parameter_bytes)
                    memmove(vm->stack + base, vm->stack + source_base, fn->parameter_bytes);
                Frame *nf = &vm->frames[vm->frame_count++];
                nf->fn = fn;
                nf->closure = cl;
                nf->ip = 0;
                nf->base = base;
                nf->ret_base = f->base + a;
                f = nf;
                break;
            }

            case OP_CLOSURE: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                if (b >= f->fn->const_count || f->fn->consts[b].kind != CONST_FUNC) {
                    vm_error(vm, "bad closure constant\n");
                    return 1;
                }
                Function *cfn = f->fn->consts[b].as.fn;
                int own = (int)OP_N(ins);
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                Closure *cl = closure_new(cfn, cfn->up_total);
                if (own == OWN_ARENA) ob_set_arena(NULL);
                if (cfn->up_total && !cl) {
                    vm_error(vm, "out of memory\n");
                    return 1;
                }
                /* The captured values sit in R[C..] in the function's own
                   upvalue layout, so the copy is offset-for-offset. */
                for (size_t i = 0; i < cfn->up_count; i++)
                    memcpy(closure_up(cl) + cfn->up_off[i],
                           vm->stack + f->base + c + cfn->up_off[i],
                           cfn->up_size[i]);
                SET_R(a, cl);
                break;
            }

            case OP_GETUPVAL: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                if (!f->closure || b >= f->fn->up_count) {
                    vm_error(vm, "no such upvalue\n");
                    return 1;
                }
                memcpy(vm->stack + f->base + a,
                       closure_up(f->closure) + f->fn->up_off[b], c);
                break;
            }

            case OP_CALLNATIVE: {
                size_t a = (size_t)OP_A(ins);
                int bx = (int)OP_B(ins);
                int own = (int)OP_N(ins);
                uint8_t *base = vm->stack + f->base + a;
                Arena *previous_arena = ob_arena();
                /* An arena call site: whatever the native allocates for its
                   result dies with the frame's region. */
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                OBY_ALLOC_NATIVE();
                if ((size_t)bx >= vm->binding_count || !vm->bindings[bx].invoke) {
                    vm_error(vm, "unbound native import %d\n", bx); return 1;
                }
                const char *error = vm->bindings[bx].invoke(&vm->bindings[bx], base, base);
                ob_set_arena(previous_arena);
                if (error) {
                    vm_error(vm, "%s\n", error);
                    return 1;
                }

                break;
            }

            case OP_ADOPT: {
                break;
            }

            case OP_PROMOTE: {
                /* No ownership effect: aliases do not escape their allocation. */
                break;
            }

            case OP_MANUAL_OBJECT: {
                break;
            }

            case OP_RELEASE: {
                /* Allocations, never local aliases, determine cleanup. */
                break;
            }

            case OP_SCOPE_ENTER: {
                break;
            }
            case OP_KEEP_SCOPE: {
                break;
            }
            case OP_SCOPE_LEAVE: {
                break;
            }
            case OP_COLLECT: break;

            case OP_TEMP_MARK:
                break;

            case OP_TEMP_REWIND:
                /* lexical scope cleanup owns heap temporaries */
                break;

            case OP_RETURN: {
                size_t a = OP_A(ins), b = OP_B(ins);
                int status = return_frame(vm, f, a, b, boundary);
                if (status) return status == 2 ? 0 : 1;
                f = &vm->frames[vm->frame_count - 1];
                break;
            }

            default:
                /* Retain the compact jump table and its hot code layout. Wide
                   operations use the existing out-of-range dispatch path. */
                if (opcode_is_wide(OP_GET(ins)) || OP_GET(ins) == OP_TEST_WIDE_SKIP) {
                    int status = vm_execute_wide(vm,f,ins,boundary);
                    if (status) return status == 2 ? 0 : 1;
                    f = &vm->frames[vm->frame_count - 1];
                    break;
                }
                vm_error(vm, "bad opcode %d\n", (int)OP_GET(ins));
                return 1;
        }
    }

#undef SET_R
#undef R
}

static int prepare_program(VM *vm, Function *program, bool isolated) {
    if (!program || program->base.kind != OBJ_FUNC || !program->code_len ||
        program->frame_size > 65536 || !vm->globals) {
        vm_error(vm, "invalid program or unallocated VM globals"); return 1;
    }
    if (vm->program == program) return 0;
    if (vm->program) { vm_error(vm, "VM is already prepared for another program"); return 1; }
    if (program->storage && bytecode_storage_global_size(program->storage) > vm->global_size) {
        vm_error(vm, "VM global storage is too small for this program"); return 1;
    }
    BytecodeStorage *storage = bytecode_storage_retain(program->storage);
    NativeImports *imports = program->imports;
    NativeBinding *bindings = NULL;
    if (!isolated && imports && imports->count) {
        if (!vm->host.resolve) {
            vm_error(vm, "native host is required"); goto fail;
        }
        bindings = calloc(imports->count, sizeof *bindings);
        if (!bindings) { vm_error(vm, "out of memory preparing native imports"); goto fail; }
        for (size_t i = 0; i < imports->count; i++) {
            bindings[i] = vm->host.resolve(vm->host.context, &imports->items[i]);
            if (!bindings[i].invoke) {
                vm_error(vm, "missing or incompatible native '%s'\n", imports->items[i].name);
                goto fail;
            }
        }
    }
    vm->bindings = bindings;
    vm->binding_count = !isolated && imports ? imports->count : 0;
    vm->schema = drop_schema_retain(program->schema);
    vm->storage = storage;
    vm->program = program;
    return 0;
fail:
    free(bindings);
    bytecode_storage_release(storage);
    return 1;
}

static int entry_rejected(VMError *error, const char *message) {
    if (error) {
        memset(error, 0, sizeof *error);
        snprintf(error->message, sizeof error->message, "%s", message);
    }
    return 1;
}

static bool worker_function(Array *functions, Function *fn) {
    for (size_t i = 0; i < array_length(functions); i++)
        if (*(Function **)array_get(functions, i) == fn) return true;
    return array_push(functions, &fn) == 0;
}

/* Collect and validate before changing any VM state. No top-level instruction
   or native resolver runs. Constants are included conservatively, even if a
   nested function is constructed without being called on a particular path. */
static bool handoff_layout(const Function *fn, uint32_t transfer, size_t size, uint32_t drop) {
    return !transfer ? drop == DROP_NONE : transfer == CONCURRENCY_TRANSFER_OWNED &&
        size == sizeof(void *) && fn->schema && drop < fn->schema->count;
}
static bool scoped_dependency(const Function *fn) {
    if (fn->concurrency.capture_effects || (fn->concurrency.body_effects & ~CONCURRENCY_REFERENCE_MEMORY)) return false;
    if (fn->concurrency.scoped_borrows &
        ~(CONCURRENCY_PARAMETER_READ | CONCURRENCY_PARAMETER_WRITE_INLINE | CONCURRENCY_PARAMETER_RETURN_ALIAS)) return false;
    for (int i = 0; i < fn->param_count; i++) {
        FunctionParameter p = fn->concurrency.parameters[i];
        if (p.transfer && !p.moves) return true;
    }
    return false;
}
static const char *worker_plan(Function *program, Function *worker, Array *functions, Array *globals, bool handoff) {
    if (!program || !program->storage || !worker || worker == program ||
        !bytecode_storage_contains(program->storage, worker)) return "worker requires a retained matching artifact";
    if (!handoff && (worker->up_count || worker->concurrency.result_transfer || worker->result_drop != DROP_NONE))
        return "worker captures/results need a runtime ownership handoff";
    if (!worker->concurrency.checked || !function_concurrency_valid(worker, bytecode_storage_global_size(program->storage)))
        return "worker has invalid concurrency metadata";
    for (int i = 0; i < worker->param_count; i++)
        if (!handoff && (worker->concurrency.parameters[i].transfer || worker->concurrency.parameters[i].moves))
            return "worker inputs need a runtime ownership handoff";
    if (handoff) {
        if (!handoff_layout(worker, worker->concurrency.result_transfer, worker->result_bytes, worker->result_drop))
            return "worker result needs a concrete owned or inline layout";
        for (int i = 0; i < worker->param_count; i++) {
            FunctionParameter p = worker->concurrency.parameters[i];
            if (!handoff_layout(worker, p.transfer, p.size, p.drop)) return "worker input needs a concrete owned or inline layout";
        }
        for (size_t i = 0; i < worker->up_count; i++) {
            FunctionCapture c = worker->concurrency.captures[i];
            if (!worker->up_off || !worker->up_size || worker->up_off[i] > worker->up_total ||
                worker->up_size[i] > worker->up_total - worker->up_off[i] ||
                !handoff_layout(worker, c.transfer, worker->up_size[i], c.drop))
                return "worker capture needs a concrete owned or inline layout";
        }
    }
    if (!worker_function(functions, worker)) return "out of memory validating worker contracts";
    for (size_t i = 0; i < array_length(functions); i++) {
        Function *fn = *(Function **)array_get(functions, i);
        if (!bytecode_storage_contains(program->storage, fn) || !fn->code_len || fn->frame_size > 65536 ||
            fn->parameter_bytes > fn->frame_size || fn->result_bytes > fn->frame_size ||
            !function_concurrency_valid(fn, bytecode_storage_global_size(program->storage)) ||
            !fn->concurrency.checked ||
            (handoff && fn == worker ? (fn->concurrency.body_effects & ~CONCURRENCY_BLOCKING) |
                (fn->concurrency.capture_effects & ~(CONCURRENCY_BORROWED_CAPTURE | CONCURRENCY_OWNERSHIP_REVIEW)) :
                scoped_dependency(fn) ? 0 : fn->concurrency.effects & ~CONCURRENCY_BLOCKING) || fn->concurrency.calls_native)
            return "worker reaches unverified concurrency or native contracts";
        if (!bytecode_validate(fn->code, fn->code_len)) return "worker bytecode validation failed (invalid code or out of memory)";
        for (size_t j = 0; j < fn->concurrency.global_count; j++) {
            FunctionDependency d = fn->concurrency.globals[j];
            if (!bytecode_storage_contains(program->storage, d.function) || d.function->up_count)
                return "worker global dependency is not immutable function code";
            bool present = false;
            for (size_t k = 0; k < array_length(globals); k++) {
                FunctionDependency previous = *(FunctionDependency *)array_get(globals, k);
                if (d.offset == previous.offset && d.function == previous.function) present = true;
                else if (d.offset < previous.offset + sizeof(void *) && previous.offset < d.offset + sizeof(void *))
                    return "worker has conflicting global dependencies";
            }
            if ((!present && array_push(globals, &d) != 0) || !worker_function(functions, d.function))
                return "out of memory validating worker contracts";
        }
        for (size_t j = 0; j < fn->const_count; j++)
            if (fn->consts[j].kind == CONST_FUNC && !worker_function(functions, fn->consts[j].as.fn))
                return "out of memory validating worker contracts";
        for (size_t pc = 0; pc < fn->code_len; pc += opcode_words(OP_GET(fn->code[pc]))) {
            Instruction ins = fn->code[pc];
            OpCode op = opcode_base(OP_GET(ins));
            if (op == OP_GETGLOBAL) {
                size_t size = opcode_is_wide(OP_GET(ins)) ? WIDE_SIZE(fn->code[pc + 1]) : OP_N(ins);
                bool declared = false;
                for (size_t j = 0; j < fn->concurrency.global_count; j++)
                    if (fn->concurrency.globals[j].offset == OP_BX(ins)) declared = true;
                if (!declared || size != sizeof(void *)) return "worker reads an undeclared global dependency";
            } else if (op == OP_SETGLOBAL || op == OP_SETGLOBAL_TAGGED || op == OP_MOVE_GLOBAL || op == OP_ADDRGLOBAL)
                return "worker accesses mutable program globals";
            else if (op == OP_CALLNATIVE) return "worker needs reviewed native runtime contracts";
            else if (op >= OP_THREAD_SPAWN && op <= OP_THREAD_OUTCOME_VALUE) return "worker needs reviewed nested thread runtime contracts";
        }
    }
    return NULL;
}

static int prepare_worker(VM *vm, Function *program, Function *worker, VMError *error, bool handoff) {
    if (!enter_vm(vm, false)) return entry_rejected(error, "VM is busy on an active invocation");
    vm->entry_depth++;
    memset(&vm->error, 0, sizeof vm->error);
    vm->active_error = &vm->error;
    RuntimeContext *previous = runtime_context_exchange(&vm->runtime);
    Array *functions = array_new(sizeof(Function *)), *globals = array_new(sizeof(FunctionDependency));
    const char *reason = vm->program ? "worker preparation requires an unused VM" :
        !functions || !globals ? "out of memory validating worker contracts" :
        worker_plan(program, worker, functions, globals, handoff);
    int status = 1;
    if (reason) vm_error(vm, "%s", reason);
    else {
        status = prepare_program(vm, program, true);
        if (!status) {
            memset(vm->globals, 0, vm->global_size);
            for (size_t i = 0; i < array_length(globals); i++) {
                FunctionDependency d = *(FunctionDependency *)array_get(globals, i);
                memcpy(vm->globals + d.offset, &d.function, sizeof d.function);
            }
            vm->worker = worker;
            vm->worker_handoff = handoff;
        }
    }
    array_destroy(functions); array_destroy(globals);
    runtime_context_exchange(previous);
    vm->active_error = NULL;
    if (error) *error = vm->error;
    vm->entry_depth--;
    leave_vm(vm);
    return status;
}

int vm_prepare(VM *vm, Function *program, VMError *error) {
    if (!enter_vm(vm, false)) return entry_rejected(error, "VM is busy on an active invocation");
    vm->entry_depth++;
    memset(&vm->error, 0, sizeof vm->error);
    vm->active_error = &vm->error;
    RuntimeContext *previous = runtime_context_exchange(&vm->runtime);
    int status;
    if (vm->worker) { vm_error(vm, "worker VM requires checked worker entry"); status = 1; }
    else status = prepare_program(vm, program, false);
    runtime_context_exchange(previous);
    vm->active_error = NULL;
    if (error) *error = vm->error;
    vm->entry_depth--;
    leave_vm(vm);
    return status;
}

int vm_run(VM *vm, Function *program) {
    if (!enter_vm(vm, false)) {
        fprintf(stderr, "vm error: VM is busy on an active invocation\n"); return 1;
    }
    vm->entry_depth++;
    memset(&vm->error, 0, sizeof vm->error);
    vm->active_error = &vm->error;
    RuntimeContext *previous = runtime_context_exchange(&vm->runtime);
    ob_set_arena(NULL);
    int status;
    if (vm->worker) { vm_error(vm, "worker VM cannot execute program entry"); status = 1; }
    else status = prepare_program(vm, program, false);
    if (!status && !stack_ensure(vm, program->frame_size + sizeof(void *))) {
        vm_error(vm, "out of memory reserving VM stack"); status = 1;
    }
    if (!status) {
        if (vm->root_ran) drop_globals(vm); /* preserve host-provided initial globals */
        vm->root_ran = true;
        memset(vm->stack, 0, program->frame_size);
        vm->frames[0] = (Frame){.fn = program};
        vm->frame_count = 1;
        ExecutionBoundary boundary = {0};
        status = vm_execute(vm, &boundary);
        if (status) {
            if (!vm->error.message[0]) vm_error(vm, "invalid runtime operation");
            unwind_frames_to(vm, 0);
        }
    }
    ob_set_arena(NULL);
    runtime_context_exchange(previous);
    vm->active_error = NULL;
    vm->entry_depth--;
    leave_vm(vm);
    if (status) fprintf(stderr, "vm error: %s\n", vm->error.message);
    return status;
}

static int call_vm(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
                   void *result, size_t result_capacity, VMError *error, bool worker_entry, bool handoff, bool scoped, bool *entered) {
    if (entered) *entered = false;
    if (!enter_vm(vm, true)) return entry_rejected(error, "VM is busy on another thread");
    unsigned previous_depth = vm->entry_depth++;
    VMError failure = {0}, *previous_error = vm->active_error;
    vm->active_error = &failure;
    RuntimeContext context;
    runtime_context_init(&context);
    RuntimeContext *previous_context = runtime_context_exchange(&context);
    int stop = vm->frame_count, status = 1;
    if (worker_entry && !handoff) callable = (Obj *)vm->worker;
    Closure *closure = callable && callable->kind == OBJ_CLOSURE ? (Closure *)callable : NULL;
    Function *fn = closure ? closure->fn : callable && callable->kind == OBJ_FUNC ? (Function *)callable : NULL;
    if (!scoped && (worker_entry != (vm->worker != NULL) || (worker_entry && handoff != vm->worker_handoff) ||
        (handoff && fn != vm->worker))) {
        vm_error(vm, "worker VM requires checked worker entry"); goto done;
    }
    if (!vm->program) { vm_error(vm, "VM must be prepared before invoking a callable"); goto done; }
    if (!fn || !fn->code_len) { vm_error(vm, "expected a non-null Function or Closure"); goto done; }
    if (fn == vm->program) { vm_error(vm, "program entry is not a callback; use vm_run"); goto done; }
    if (vm->storage ? !bytecode_storage_contains(vm->storage, fn)
                    : fn->storage || fn->schema != vm->schema || fn->imports != vm->program->imports) {
        vm_error(vm, "callable belongs to a different program"); goto done;
    }
    if (fn->up_count && (!closure || closure->up_total < fn->up_total)) {
        vm_error(vm, "callable requires a valid closure environment"); goto done;
    }
    if (argument_bytes != fn->parameter_bytes || (argument_bytes && !arguments)) {
        vm_error(vm, "callable argument size mismatch"); goto done;
    }
    if (fn->result_bytes > result_capacity || (fn->result_bytes && !result)) {
        vm_error(vm, "callable result buffer is too small"); goto done;
    }
    if (stop >= VM_FRAMES_MAX || vm->entry_depth > VM_FRAMES_MAX) {
        vm_error(vm, "call stack overflow"); goto done;
    }
    size_t base = stop ? vm->frames[stop - 1].base + vm->frames[stop - 1].fn->frame_size + 8 : 0;
    base = (base + 7) & ~(size_t)7;
    if (fn->parameter_bytes > fn->frame_size || fn->result_bytes > fn->frame_size || fn->frame_size > 65536 ||
        !stack_ensure(vm, base + fn->frame_size + sizeof(void *))) {
        vm_error(vm, "invalid callable frame or out of VM stack space"); goto done;
    }
    /* Preserve aliases into the suspended native call's frame. The VM reserves
       its full stack address range once; this entry never reallocates it. */
    memset(vm->stack + base, 0, fn->frame_size);
    if (argument_bytes) memmove(vm->stack + base, arguments, argument_bytes);
    vm->frames[vm->frame_count++] = (Frame){.fn = fn, .closure = closure, .base = base};
    if (entered) *entered = true;
    ExecutionBoundary boundary = {stop, result, result_capacity, true};
    status = vm_execute(vm, &boundary);
    if (status) {
        if (!failure.message[0]) vm_error(vm, "invalid runtime operation");
        unwind_frames_to(vm, stop);
    }
done:
    runtime_context_dispose(&context);
    runtime_context_exchange(previous_context);
    vm->active_error = previous_error;
    vm->entry_depth--;
    if (!previous_depth) vm->error = failure;
    if (error) *error = failure;
    leave_vm(vm);
    return status;
}

const VMError *vm_last_error(const VM *vm) { return &vm->error; }

int vm_call(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
             void *result, size_t result_capacity, VMError *error) {
    return call_vm(vm, callable, arguments, argument_bytes, result, result_capacity, error, false, false, false, NULL);
}
int vm_call_worker(VM *vm, const void *arguments, size_t argument_bytes,
                   void *result, size_t result_capacity, VMError *error) {
    return call_vm(vm, NULL, arguments, argument_bytes, result, result_capacity, error, true, false, false, NULL);
}
int vm_prepare_worker(VM *vm, Function *program, Function *worker, VMError *error) {
    return prepare_worker(vm, program, worker, error, false);
}
int vm_prepare_handoff(VM *vm, Function *program, Function *worker, VMError *error) {
    return prepare_worker(vm, program, worker, error, true);
}
int vm_call_handoff(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
                    void *result, size_t result_capacity, bool *entered, VMError *error) {
    return call_vm(vm, callable, arguments, argument_bytes, result, result_capacity, error, true, true, false, entered);
}
int vm_call_scoped(VM *vm, Obj *callable, void *data, size_t size, uint32_t transfer, uint32_t drop,
                   void *result, size_t result_capacity, VMError *error) {
    VMScopedBorrow borrow = {data, size, transfer, drop};
    return vm_call_scoped_many(vm, callable, &borrow, 1, result, result_capacity, error);
}
int vm_call_scoped_many(VM *vm, Obj *callable, const VMScopedBorrow *borrows, size_t count,
                        void *result, size_t result_capacity, VMError *error) {
    Function *fn = callable && callable->kind == OBJ_FUNC ? (Function *)callable :
        callable && callable->kind == OBJ_CLOSURE ? ((Closure *)callable)->fn : NULL;
    if (!borrows || !fn || !function_scoped_borrows_valid(fn, count) ||
        !function_concurrency_valid(fn, vm->global_size))
        return entry_rejected(error, "callback requires a verified scoped-borrow contract");
    void *single;
    void **arguments = count == 1 ? &single : malloc(count * sizeof *arguments);
    if (!arguments) return entry_rejected(error, "out of memory staging protected borrows");
    for (size_t i = 0; i < count; i++) {
        FunctionParameter p = fn->concurrency.parameters[i];
        VMScopedBorrow b = borrows[i];
        if (!b.data || b.size != p.borrow_size || b.transfer != p.borrow_transfer || b.drop != p.borrow_drop) {
            if (count != 1) free(arguments);
            return entry_rejected(error, "protected borrow type/layout mismatch");
        }
        arguments[i] = b.data;
        if (!p.borrow_indirect) memcpy(&arguments[i], b.data, sizeof(void *));
    }
    int status = call_vm(vm, callable, arguments, count * sizeof(void *), result, result_capacity, error, false, false, true, NULL);
    if (count != 1) free(arguments);
    return status;
}
