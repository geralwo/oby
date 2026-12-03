#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "vm/worker.h"
#include "vm/worker_internal.h"
#include "bytecode/program.h"
#include "core/array.h"
#include "vm/shared.h"
#include "vm/atomic.h"
#include "vm/cancellation.h"
#include "vm/channel.h"

enum { TASK_READY, TASK_RUNNING, TASK_SUCCEEDED, TASK_FAILED, TASK_TAKEN, TASK_CLOSED };
struct VMWorkerResult {
    BytecodeStorage *storage;
    const DropSchema *schema;
    void *data;
    size_t size;
    uint32_t drop;
    bool valid;
};
struct VMWorkerTask {
    VM vm;
    Obj *callable;
    unsigned char *arguments;
    VMWorkerResult *result;
    _Atomic unsigned state;
    bool committed;
};
typedef struct { uintptr_t begin, end; } Range;
typedef struct { Function *fn; Array *ranges; const char *reason; } Graph;

static int reject(VMError *error, const char *reason) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", reason); }
    return 1;
}
static bool range(Graph *g, const void *pointer, size_t size) {
    uintptr_t begin = (uintptr_t)pointer;
    if (!pointer || size > UINTPTR_MAX - begin) { g->reason = "invalid ownership graph allocation"; return false; }
    Range next = {begin, begin + size};
    for (size_t i = 0; i < array_length(g->ranges); i++) {
        Range previous = *(Range *)array_get(g->ranges, i);
        if (next.begin < previous.end && previous.begin < next.end) {
            g->reason = "worker inputs/captures have overlapping ownership graphs"; return false;
        }
    }
    if (array_push(g->ranges, &next) != 0) { g->reason = "out of memory validating ownership graphs"; return false; }
    return true;
}
static bool graph(Graph *g, Obj *value, uint32_t drop, unsigned depth) {
    if (!value) return true;
    if (depth >= 128 || !g->fn->schema || drop >= g->fn->schema->count) {
        g->reason = "worker graph needs a bounded concrete destruction schema"; return false;
    }
    const DropType *type = &g->fn->schema->types[drop];
    if (value->kind != type->kind) { g->reason = "worker graph does not match its stored type"; return false; }
    if (value->flags & OBJ_F_CONST) {
        if (value->kind == OBJ_STRING && bytecode_storage_owns_constant(g->fn->storage, value)) return true;
        g->reason = "worker constant belongs to a different artifact"; return false;
    }
    if (value->flags & (OBJ_F_ARENA | OBJ_F_READONLY | OBJ_F_SCRATCH | OBJ_F_POOLED)) {
        g->reason = "worker graph contains borrowed, arena or scratch storage"; return false;
    }
    if (!range(g, value, sizeof(Obj) + (size_t)value->size)) return false;
    if (value->kind == OBJ_SHARED) {
        if (vm_shared_valid(value, g->fn->storage)) return true;
        goto invalid;
    }
    if (value->kind == OBJ_ATOMIC) {
        if (vm_atomic_valid(value, g->fn->storage)) return true;
        goto invalid;
    }
    if (value->kind == OBJ_CANCELLATION_SOURCE || value->kind == OBJ_CANCELLATION_TOKEN) {
        if (vm_cancellation_valid(value, g->fn->storage)) return true;
        goto invalid;
    }
    if (value->kind == OBJ_CHANNEL) {
        if (vm_channel_valid(value, g->fn->storage)) return true;
        goto invalid;
    }
    if (value->kind == OBJ_STRING) {
        if (value->size < sizeof(String) - sizeof(Obj) + 1 ||
            ((String *)value)->length > value->size - (sizeof(String) - sizeof(Obj)) - 1) goto invalid;
        return true;
    }
    if (value->kind == OBJ_ARRAY) {
        if (value->size < sizeof(Array) - sizeof(Obj)) goto invalid;
        Array *array = (Array *)value;
        if (!(value->flags & OBJ_F_OWNED) || array->length > array->capacity ||
            array->size_of_element != type->stride || (type->stride && array->capacity > SIZE_MAX / type->stride)) goto invalid;
        size_t bytes = array->capacity * type->stride;
        if (bytes && !array->buffer) goto invalid;
        if (array->buffer && !range(g, array->buffer, bytes ? bytes : 1)) return false;
        if (type->element != DROP_NONE) {
            if (type->stride < sizeof(Obj *)) goto invalid;
            for (size_t i = 0; i < array->length; i++) {
                Obj *child;
                memcpy(&child, (char *)array->buffer + i * type->stride, sizeof child);
                if (!graph(g, child, type->element, depth + 1)) return false;
            }
        }
        return true;
    }
    if (value->kind == OBJ_OBJECT) {
        for (size_t i = 0; i < type->field_count; i++) {
            DropField field = type->fields[i];
            if (field.offset > value->size || sizeof(Obj *) > value->size - field.offset) goto invalid;
            Obj *child;
            memcpy(&child, object_data((Object *)value) + field.offset, sizeof child);
            if (!graph(g, child, field.type, depth + 1)) return false;
        }
        return true;
    }
invalid:
    g->reason = "worker graph has an unsupported or invalid owned layout";
    return false;
}
int vm_validate_owned_value(Function *context, const void *value, size_t size,
                             uint32_t transfer, uint32_t drop, VMError *error) {
    if (!context || !context->storage || !value || !size ||
        (transfer != CONCURRENCY_TRANSFER_INLINE && transfer != CONCURRENCY_TRANSFER_OWNED) ||
        (transfer ? size != sizeof(Obj *) || !context->schema || drop >= context->schema->count : drop != DROP_NONE))
        return reject(error, "value requires a concrete inline or owned layout");
    if (!transfer) return 0;
    Graph g = {.fn = context, .ranges = array_new(sizeof(Range))};
    if (!g.ranges) return reject(error, "out of memory validating owned value");
    Obj *object;
    memcpy(&object, value, sizeof object);
    bool valid = graph(&g, object, drop, 0);
    array_destroy(g.ranges);
    return valid ? 0 : reject(error, g.reason);
}
static bool environment(Graph *g, Obj *callable) {
    if (callable->kind == OBJ_FUNC) {
        if (!g->fn->up_count) return true;
        g->reason = "worker requires a closure environment"; return false;
    }
    Closure *c = (Closure *)callable;
    if (callable->flags || c->up_total < g->fn->up_total ||
        callable->size < sizeof(Closure) - sizeof(Obj) ||
        c->up_total > callable->size - (sizeof(Closure) - sizeof(Obj))) {
        g->reason = "worker closure needs an owned heap environment"; return false;
    }
    if (!range(g, callable, sizeof(Obj) + (size_t)callable->size)) return false;
    for (size_t i = 0; i < g->fn->up_count; i++) {
        FunctionCapture capture = g->fn->concurrency.captures[i];
        if (!capture.transfer) continue;
        Obj *child;
        memcpy(&child, closure_up(c) + g->fn->up_off[i], sizeof child);
        if (child && !capture.moves && !bytecode_storage_owns_constant(g->fn->storage, child)) {
            g->reason = "worker managed capture requires an explicit move"; return false;
        }
        if (!graph(g, child, capture.drop, 0)) return false;
    }
    return true;
}
static void release_inputs(VMWorkerTask *task, bool entered) {
    if (!task->committed) return;
    Function *fn = task->vm.worker;
    for (int i = 0; i < fn->param_count; i++) {
        FunctionParameter p = fn->concurrency.parameters[i];
        if (!p.transfer) continue;
        Obj *value;
        memcpy(&value, task->arguments + p.offset, sizeof value);
        memset(task->arguments + p.offset, 0, sizeof value);
        if (!entered || !p.moves) ob_destroy(fn->schema, p.drop, value);
    }
    if (task->callable && task->callable->kind == OBJ_CLOSURE) {
        Closure *c = (Closure *)task->callable;
        for (size_t i = 0; i < fn->up_count; i++) {
            FunctionCapture capture = fn->concurrency.captures[i];
            if (!capture.transfer || !capture.moves) continue;
            Obj *value;
            memcpy(&value, closure_up(c) + fn->up_off[i], sizeof value);
            memset(closure_up(c) + fn->up_off[i], 0, sizeof value);
            ob_destroy(fn->schema, capture.drop, value);
        }
        closure_free(c);
    }
    task->callable = NULL;
    task->committed = false;
}
VMWorkerTask *vm_worker_task_create(Function *program, Obj **source, void *const *inputs, size_t count, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    Obj *callable = source ? *source : NULL;
    Function *fn = callable && callable->kind == OBJ_FUNC ? (Function *)callable :
        callable && callable->kind == OBJ_CLOSURE ? ((Closure *)callable)->fn : NULL;
    if (!fn || count != (size_t)fn->param_count || (count && !inputs)) {
        reject(error, "worker needs a callable and concrete input slots"); return NULL;
    }
    VMWorkerTask *task = calloc(1, sizeof *task);
    if (!task) { reject(error, "out of memory creating worker task"); return NULL; }
    atomic_init(&task->state, TASK_READY);
    vm_init(&task->vm, program && program->storage ? bytecode_storage_global_size(program->storage) : 0, NULL);
    if (vm_prepare_handoff(&task->vm, program, fn, error)) goto failed;
    task->arguments = calloc(fn->parameter_bytes ? fn->parameter_bytes : 1, 1);
    task->result = calloc(1, sizeof *task->result);
    if (!task->arguments || !task->result) { reject(error, "out of memory staging worker ownership"); goto failed; }
    task->result->data = calloc(fn->result_bytes ? fn->result_bytes : 1, 1);
    if (!task->result->data) { reject(error, "out of memory staging worker result"); goto failed; }
    task->result->size = fn->result_bytes;
    task->result->drop = fn->result_drop;
    task->result->schema = fn->schema;
    task->result->storage = bytecode_storage_retain(fn->storage);
    Graph g = {.fn = fn, .ranges = array_new(sizeof(Range))};
    if (!g.ranges) g.reason = "out of memory validating ownership graphs";
    if (!g.reason) environment(&g, callable);
    /* Owner-slot overlap is separate from graph overlap. All sources remain
       intact through this entire staging/validation pass. */
    for (size_t i = 0; i < count && !g.reason; i++) {
        FunctionParameter p = fn->concurrency.parameters[i];
        uintptr_t at = (uintptr_t)inputs[i], closure_slot = (uintptr_t)source;
        if (!inputs[i] || p.size > UINTPTR_MAX - at ||
            (at < closure_slot + sizeof *source && closure_slot < at + p.size)) {
            g.reason = "worker input owner slots overlap or are missing"; break;
        }
        for (size_t j = 0; j < i; j++) {
            uintptr_t previous = (uintptr_t)inputs[j];
            if (at < previous + fn->concurrency.parameters[j].size && previous < at + p.size)
                g.reason = "worker input owner slots overlap or are missing";
        }
        memcpy(task->arguments + p.offset, inputs[i], p.size);
        if (p.transfer) {
            Obj *value;
            memcpy(&value, inputs[i], sizeof value);
            graph(&g, value, p.drop, 0);
        }
    }
    const char *reason = g.reason;
    array_destroy(g.ranges);
    if (reason) { reject(error, reason); goto failed; }
    task->callable = callable;
    task->committed = true;
    for (size_t i = 0; i < count; i++)
        if (fn->concurrency.parameters[i].transfer) memset(inputs[i], 0, sizeof(Obj *));
    if (callable->kind == OBJ_CLOSURE) *source = NULL;
    return task;
failed:
    vm_worker_task_close(task);
    return NULL;
}
int vm_worker_task_run(VMWorkerTask *task, VMError *error) {
    unsigned expected = TASK_READY;
    if (!task || !atomic_compare_exchange_strong_explicit(&task->state, &expected, TASK_RUNNING,
            memory_order_acquire, memory_order_relaxed)) return reject(error, "worker task is not ready or is already running");
    bool entered = false;
    int status = vm_call_handoff(&task->vm, task->callable, task->arguments, task->vm.worker->parameter_bytes,
        task->result->data, task->result->size, &entered, error);
    release_inputs(task, entered);
    task->result->valid = status == 0;
    atomic_store_explicit(&task->state, status ? TASK_FAILED : TASK_SUCCEEDED, memory_order_release);
    return status;
}
VMWorkerResult *vm_worker_task_take_result(VMWorkerTask *task) {
    unsigned expected = TASK_SUCCEEDED;
    if (!task || !atomic_compare_exchange_strong_explicit(&task->state, &expected, TASK_RUNNING,
            memory_order_acquire, memory_order_relaxed)) return NULL;
    VMWorkerResult *result = task->result;
    task->result = NULL;
    atomic_store_explicit(&task->state, TASK_TAKEN, memory_order_release);
    return result;
}
bool vm_worker_task_close(VMWorkerTask *task) {
    if (!task) return true;
    unsigned state = atomic_load_explicit(&task->state, memory_order_acquire);
    do { if (state == TASK_RUNNING || state == TASK_CLOSED) return false; }
    while (!atomic_compare_exchange_weak_explicit(&task->state, &state, TASK_CLOSED, memory_order_acquire, memory_order_relaxed));
    release_inputs(task, false);
    vm_worker_result_release(task->result);
    free(task->arguments);
    vm_close(&task->vm);
    free(task);
    return true;
}
const void *vm_worker_result_data(const VMWorkerResult *result) { return result ? result->data : NULL; }
size_t vm_worker_result_size(const VMWorkerResult *result) { return result ? result->size : 0; }
void vm_worker_result_release(VMWorkerResult *result) {
    if (!result) return;
    if (result->valid && result->drop != DROP_NONE) {
        Obj *value;
        memcpy(&value, result->data, sizeof value);
        ob_destroy(result->schema, result->drop, value);
    }
    free(result->data);
    bytecode_storage_release(result->storage);
    free(result);
}
int vm_worker_result_adopt(VMWorkerResult *result, BytecodeStorage *storage, void *output, size_t size, VMError *error) {
    if (!result || !result->valid || result->storage != storage || result->size != size || (size && !output))
        return reject(error, "thread result does not match the receiving artifact/layout");
    if (size) memcpy(output, result->data, size);
    result->valid = false;
    return 0;
}
