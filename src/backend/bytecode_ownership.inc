/* Static type-directed cleanup. Included after register/local helpers. */
typedef struct {
    size_t offset;
    size_t flag;
    size_t depth;
    size_t entry;
    Type *type;
    Symbol *symbol;
    bool active;
} Owner;

#define SPILL_BASE ((size_t)32768)
static void finish_spills(Codegen *cg) {
    size_t bytes = cg->spill_count * VSLOT;
    if (!bytes) return;
    if (cg->frame_size >= SPILL_BASE || cg->spill_count > (65535 - cg->frame_size) / VSLOT) {
        diag_error(cg->diag, (Token){0}, "function frame exceeds the bytecode register limit");
        cg->sema->had_error = true;
        return;
    }
    /* Spill roots sit after parameters and before all locals/call blocks.
       Callees reuse the caller's scratch tail, so roots must never sit there. */
    for (size_t i = 0; i < cg->fn->code_len; i += opcode_words(OP_GET(cg->fn->code[i]))) {
        Instruction instruction = cg->fn->code[i];
        OpCode op = opcode_base(OP_GET(instruction));
        unsigned mask = 1;
        switch (op) {
        case OP_HALT: case OP_JMP: case OP_COLLECT: case OP_TEMP_MARK:
        case OP_TEMP_REWIND: case OP_SCOPE_ENTER: case OP_SCOPE_LEAVE: mask = 0; break;
        case OP_MOVE: case OP_MOVEN: case OP_NEG_INT: case OP_NEG_FLOAT:
        case OP_ADDRLOCAL: case OP_ADDRFIELD: case OP_PTROFFSET: case OP_LOADREF: case OP_STOREREF:
        case OP_BNOT: case OP_NOT: case OP_GETFIELD: case OP_EXTRACT_FIELD:
        case OP_ARRAY_POP: case OP_APPEND: case OP_CONV: case OP_DROP_IF: mask = 3; break;
        case OP_THREAD_SPAWN: case OP_THREAD_JOIN: mask = 3; break;
        case OP_SHARED_CLONE: case OP_SHARED_WITH_LOCK: case OP_SHARED_WITH_LOCKS: mask = 3; break;
        case OP_ATOMIC_NEW: case OP_ATOMIC_CLONE: case OP_ATOMIC_VALUE: mask = 3; break;
        case OP_CANCELLATION_CLONE: case OP_CANCELLATION_TOKEN: case OP_CANCELLATION_QUERY: mask = 3; break;
        case OP_CANCELLATION_REQUEST: mask = 2; break;
        case OP_CHANNEL_NEW: case OP_CHANNEL_CLONE: case OP_CHANNEL_SEND:
        case OP_CHANNEL_RECEIVE: case OP_CHANNEL_STATUS: case OP_CHANNEL_TAKE: mask = 3; break;
        case OP_CHANNEL_CLOSE: mask = 2; break;
        case OP_THREAD_OUTCOME_OK: case OP_THREAD_OUTCOME_ERROR:
        case OP_THREAD_OUTCOME_TRACE: case OP_THREAD_OUTCOME_VALUE: mask = 3; break;
        case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT: case OP_DIV_INT: case OP_MOD_INT:
        case OP_ADD_FLOAT: case OP_SUB_FLOAT: case OP_MUL_FLOAT: case OP_DIV_FLOAT:
        case OP_BAND: case OP_BOR: case OP_BXOR: case OP_SHL: case OP_SHRU: case OP_SAR:
        case OP_EQ: case OP_NE: case OP_LT: case OP_GT: case OP_LE: case OP_GE:
        case OP_EQPACKED: case OP_NEPACKED: case OP_GETINDEX: case OP_SETINDEX:
        case OP_ARRAY_INSERT: case OP_ARRAY_REMOVE: case OP_ARRAY_REPEAT:
        case OP_ADDRINDEX:
        case OP_THREAD_JOIN_RESULT:
        case OP_SHARED_NEW:
        case OP_ARRAY_SWAP: case OP_EXTRACT_INDEX: mask = 7; break;
        case OP_SETFIELD: case OP_CLOSURE: mask = 5; break;
        default: break;
        }
        for (unsigned operand = 0; operand < 3; operand++) {
            if (!(mask & (1u << operand))) continue;
            unsigned shift = 8 + operand * 16;
            size_t offset = (size_t)((instruction >> shift) & 0xFFFFu);
            size_t mapped = offset >= SPILL_BASE ? cg->parameter_end + (offset - SPILL_BASE) * VSLOT :
                offset >= cg->parameter_end ? offset + bytes : offset;
            instruction = (instruction & ~((Instruction)0xFFFF << shift)) | ((Instruction)mapped << shift);
        }
        cg->fn->code[i] = instruction;
    }
    for (size_t i = 0; i < cg->fn->cleanup_count; i++) {
        CleanupEntry *entry = &cg->fn->cleanups[i];
        entry->offset = entry->offset >= SPILL_BASE ? cg->parameter_end + (entry->offset - SPILL_BASE) * VSLOT :
            entry->offset >= cg->parameter_end ? entry->offset + bytes : entry->offset;
        if (entry->flag != NO_REG && entry->flag >= cg->parameter_end) entry->flag += bytes;
    }
    cg->frame_size += bytes;
}

static uint32_t drop_type(Codegen *cg, Type *type) {
    if (!type_owns_value(type)) return DROP_NONE;
    for (size_t i = 0; i < cg->drop_types->length; i++) {
        DropMapping *mapping = array_get(cg->drop_types, i);
        if (mapping->type == type) return mapping->id;
    }
    ObjKind kind = type_is_channel(type) ? OBJ_CHANNEL : type_is_channel_send_result(type) ? OBJ_CHANNEL_SEND_RESULT :
        type_is_channel_receive_result(type) ? OBJ_CHANNEL_RECEIVE_RESULT :
        type_is_cancellation_source(type) ? OBJ_CANCELLATION_SOURCE : type_is_cancellation_token(type) ? OBJ_CANCELLATION_TOKEN :
        type_is_atomic(type) ? OBJ_ATOMIC : type_is_shared(type) ? OBJ_SHARED : type_is_thread_outcome(type) ? OBJ_THREAD_OUTCOME : type_is_thread(type) ? OBJ_THREAD :
        type->kind == TYPE_ARRAY ? OBJ_ARRAY : type->kind == TYPE_STRING ? OBJ_STRING :
        type->kind == TYPE_FUNC ? OBJ_CLOSURE : OBJ_OBJECT;
    uint32_t id = drop_schema_add(cg->schema, kind);
    if (id == DROP_NONE) return id;
    DropMapping mapping = {type, id};
    array_push(cg->drop_types, &mapping);
    char name[256];
    type_str(type, name, sizeof name);
    size_t name_size = strlen(name) + 1;
    char *copy = malloc(name_size);
    if (copy) memcpy(copy, name, name_size);
    cg->schema->types[id].name = copy;
    if (kind == OBJ_ARRAY) {
        uint32_t element = drop_type(cg, type->base);
        cg->schema->types[id].stride = type_size(type->base);
        cg->schema->types[id].element = element;
    } else if (kind == OBJ_CHANNEL || kind == OBJ_CHANNEL_SEND_RESULT || kind == OBJ_CHANNEL_RECEIVE_RESULT) {
        Type *element = *(Type **)array_get(type->type_args, 0);
        uint32_t child = drop_type(cg, element);
        cg->schema->types[id].stride = type_size(element);
        cg->schema->types[id].element = child;
    } else if (kind == OBJ_OBJECT && type->members) {
        Array *fields = array_new(sizeof(DropField));
        for (size_t i = 0; i < array_length(type->members->symbols); i++) {
            Symbol *field = *(Symbol **)array_get(type->members->symbols, i);
            if (!field || field->is_global || field->is_static || field->is_generic || field->slot < 0 ||
                (size_t)field->slot + sizeof(Obj *) > type->size || field->kind == SYM_TYPE ||
                !type_owns_value(field->type)) continue;
            uint32_t child = drop_type(cg, field->type);
            DropField entry = {(size_t)field->slot, child};
            array_push(fields, &entry);
        }
        if (fields->length) {
            size_t size = fields->length * sizeof(DropField);
            cg->schema->types[id].fields = malloc(size);
            if (cg->schema->types[id].fields) {
                memcpy(cg->schema->types[id].fields, fields->buffer, size);
                cg->schema->types[id].field_count = fields->length;
            }
        }
        array_destroy(fields);
    }
    return id;
}

static Owner *owner_at(Codegen *cg, size_t offset) {
    for (size_t i = cg->owned->length; i > cg->owned_base; i--) {
        Owner *owner = array_get(cg->owned, i - 1);
        if (owner->active && owner->offset == offset) return owner;
    }
    return NULL;
}

static void set_flag(Codegen *cg, size_t offset, bool value) {
    if (offset == NO_REG) return;
    int constant = function_add_const(cg->fn, const_int(value));
    emit(cg, INSTR_ABXN(OP_LOADK, offset, constant, KIND_BYTE));
}

static size_t owner_flag(Codegen *cg, Symbol *symbol) {
    if (!symbol || !symbol->conditional_cleanup) return NO_REG;
    for (size_t i = cg->locals->length; i > cg->locals_base; i--) {
        Local *local = array_get(cg->locals, i - 1);
        if (local->sym != symbol) continue;
        if (local->flag == NO_REG) local->flag = reg_alloc(cg, 1);
        return local->flag;
    }
    return NO_REG;
}

static void track_owner(Codegen *cg, size_t offset, Type *type) {
    if (!type_owns_value(type) || owner_at(cg, offset)) return;
    Local *local = local_at(cg, offset);
    Symbol *symbol = local ? local->sym : NULL;
    size_t flag = owner_flag(cg, symbol);
    set_flag(cg, flag, true);
    CleanupEntry entry = {.offset = offset, .flag = flag, .begin = cg->fn->code_len,
        .end = SIZE_MAX, .type = drop_type(cg, type),
        .parameter = symbol && symbol->decl && symbol->decl->kind == AST_PARAM};
    CleanupEntry *entries = realloc(cg->fn->cleanups, (cg->fn->cleanup_count + 1) * sizeof *entries);
    if (!entries) return;
    cg->fn->cleanups = entries;
    size_t index = cg->fn->cleanup_count++;
    entries[index] = entry;
    Owner owner = {.offset = offset, .flag = flag, .depth = local ? local->depth : cg->scope_depth,
        .entry = index, .type = type, .symbol = symbol, .active = true};
    array_push(cg->owned, &owner);
}

static void disarm_owner(Codegen *cg, Owner *owner) {
    if (!owner) return;
    if (owner->flag != NO_REG) {
        set_flag(cg, owner->flag, false);
    } else {
        cg->fn->cleanups[owner->entry].end = cg->fn->code_len;
        owner->active = false;
    }
}

static void handoff(Codegen *cg, ASTNode *value, size_t offset) {
    Symbol *source = value ? value->sema.move_source : NULL;
    if (!source && value && value->kind == AST_PATH && array_length(value->as.path.parts) == 1)
        source = value->sym;
    if (source && !source->is_global) disarm_owner(cg, owner_at(cg, local_get(cg, source)));
    if (value && value->sema.produces_owner) disarm_owner(cg, owner_at(cg, offset));
}

static void emit_owner_drop(Codegen *cg, Owner *owner) {
    if (!owner->active) return;
    uint32_t type = drop_type(cg, owner->type);
    if (owner->flag == NO_REG) emit(cg, INSTR_ABX(OP_DROP_TYPED, owner->offset, type));
    else emit(cg, INSTR_ABC(OP_DROP_IF, owner->offset, owner->flag, type));
}

static void close_owner(Codegen *cg, Owner *owner) {
    if (!owner->active) return;
    emit_owner_drop(cg, owner);
    owner->active = false;
    cg->fn->cleanups[owner->entry].end = cg->fn->code_len;
}

static void release_regs(Codegen *cg, size_t lower, size_t upper) {
    for (size_t i = cg->owned->length; i > cg->owned_base; i--) {
        Owner *owner = array_get(cg->owned, i - 1);
        if (owner->active && owner->offset >= lower && owner->offset < upper && !owner->symbol) {
            size_t slot = SPILL_BASE + cg->spill_count++;
            emit(cg, INSTR_ABC(OP_MOVE, slot, owner->offset, 0));
            cg->fn->cleanups[owner->entry].end = cg->fn->code_len;
            CleanupEntry entry = cg->fn->cleanups[owner->entry];
            entry.offset = slot;
            entry.begin = cg->fn->code_len;
            entry.end = SIZE_MAX;
            CleanupEntry *entries = realloc(cg->fn->cleanups, (cg->fn->cleanup_count + 1) * sizeof *entries);
            if (!entries) return;
            cg->fn->cleanups = entries;
            owner->entry = cg->fn->cleanup_count++;
            entries[owner->entry] = entry;
            owner->offset = slot;
        }
    }
}

static void close_temporaries(Codegen *cg, size_t begin) {
    for (size_t i = cg->owned->length; i > begin; i--) {
        Owner *owner = array_get(cg->owned, i - 1);
        if (!owner->symbol) close_owner(cg, owner);
    }
}

static void drop_scopes(Codegen *cg, size_t depth) {
    for (size_t i = cg->owned->length; i > cg->owned_base; i--) {
        Owner *owner = array_get(cg->owned, i - 1);
        if (owner->depth > depth) emit_owner_drop(cg, owner);
    }
}

static void return_cleanup(Codegen *cg) {
    for (size_t i = cg->owned->length; i > cg->owned_base; i--)
        emit_owner_drop(cg, array_get(cg->owned, i - 1));
}

static void global_drop(Codegen *cg, Symbol *symbol) {
    if (!symbol || !type_owns_value(symbol->type) || symbol->manual_binding) return;
    for (size_t i = 0; i < cg->schema->global_count; i++)
        if (cg->schema->globals[i].offset == (size_t)symbol->slot) return;
    GlobalDrop *globals = realloc(cg->schema->globals, (cg->schema->global_count + 1) * sizeof *globals);
    if (!globals) return;
    cg->schema->globals = globals;
    globals[cg->schema->global_count++] = (GlobalDrop){(size_t)symbol->slot, drop_type(cg, symbol->type)};
}

static void end_scope(Codegen *cg, size_t depth) {
    for (size_t i = cg->owned->length; i > cg->owned_base; i--) {
        Owner *owner = array_get(cg->owned, i - 1);
        if (owner->depth >= depth) close_owner(cg, owner);
    }
}
