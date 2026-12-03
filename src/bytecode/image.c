#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include "core/alloc_stats.h"
#include "core/array.h"
#include "core/arena.h"
#include "core/bytes.h"
#include "bytecode/image.h"
#include "bytecode/program.h"

/*
 * Program images: see include/bytecode/image.h and
 * plans/done/standalone_executable_bundling.md. Writer and reader share this file so
 * the layout cannot drift.
 *
 * Header:
 *    8  magic "OBYIMAGE"
 *    4  format_version
 *    8  import declaration hash
 *    8  global_size
 *    4  function_count
 *    4  entry_index
 * Per function:
 *    4  name_len, name bytes
 *    4  code_len, code_len * 8 instruction bytes
 *    4  const_count, then per constant one tag byte and its payload
 *    4  param_count
 *    4  parameter_bytes
 *    4  result_bytes
 *    4  result_drop
 *    4  align_frame
 *    4  frame_size
 *    4  up_count
 *    4  up_total
 *    4*up_count  up_off
 *    4*up_count  up_size
 *    4  capture_drop
 *    4  cleanup_count, then 6 u32 words per cleanup (offset, flag, begin,
 *       end, type, parameter marker)
 *    7 u32: concurrency checked/native flags, total/body/capture effects,
 *       result transfer shape, immutable global dependency count, scoped borrow group
 *    when checked: param_count * 11 u32 (offset, size, shape, loans, moves, drop,
 *      scoped loans, referent size/shape/drop, indirect borrow),
 *       up_count * 3 u32 (shape, moves, drop), dependency_count * 2 u32 (slot, function)
 * Shared destruction schema: named type records, field layouts, global drop table.
 * Native imports: count, name, nullable ABI signature, declaration flags.
 *
 * All little-endian. The loader is two-pass over the constants because a
 * function constant can name a function that comes later in the file.
 */

#define IMAGE_MAGIC "OBYIMAGE"
#define IMAGE_VERSION 32u
#define IMAGE_HEADER_SIZE 36

_Static_assert(sizeof(IMAGE_MAGIC) - 1 == 8, "image magic must be 8 bytes");

/* The constant tags are `ConstKind` (bytecode/function.h): CONST_INT, CONST_FLOAT,
   CONST_STRING, CONST_FUNC. */

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

static bool const_size(const Const *c, size_t *size) {
    switch (c->kind) {
    case CONST_INT:
    case CONST_FLOAT:
        *size = 1 + 8;
        return true;
    case CONST_STRING: {
        size_t len = c->as.str ? c->as.str->length : 0;
        if (len > 0xffffffffu) return false;
        *size = 1 + 4 + len;
        return true;
    }
    case CONST_FUNC:
        *size = 1 + 4;
        return true;
    default:
        return false; /* a constant kind the format cannot carry */
    }
}

static bool function_size(const Function *fn, size_t *size) {
    size_t name_len = fn->name ? strlen(fn->name) : 0;
    if (fn->param_count < 0 || name_len > 0xffffffffu || fn->code_len > 0xffffffffu ||
        fn->const_count > 0xffffffffu || fn->up_count > 0xffffffffu ||
        fn->frame_size > 0xffffffffu || fn->parameter_bytes > fn->frame_size ||
        fn->result_bytes > fn->frame_size || fn->up_total > 0xffffffffu)
        return false;

    size_t total = 4 + name_len + 4 + fn->code_len * 8 + 4;
    for (size_t i = 0; i < fn->const_count; i++) {
        size_t one = 0;
        if (!const_size(&fn->consts[i], &one)) return false;
        total += one;
    }
    total += 4 * 8 + fn->up_count * 4 * 2;
    total += 8 + fn->cleanup_count * 24;
    /* Flags, effect masks, result shape, dependency count, then concrete
       parameter/capture records and immutable global function references. */
    total += 28;
    if (fn->concurrency.checked)
        total += (size_t)fn->param_count * 44 + fn->up_count * 12 + fn->concurrency.global_count * 8;
    *size = total;
    return true;
}

static bool function_index(Function *const *functions, size_t count,
                           const Function *target, uint32_t *out) {
    for (size_t i = 0; i < count; i++) {
        if (functions[i] == target) {
            *out = (uint32_t)i;
            return true;
        }
    }
    return false;
}

static size_t schema_size(const DropSchema *schema) {
    size_t size = 8;
    if (!schema) return size;
    for (size_t i = 0; i < schema->count; i++) size += 20 + (schema->types[i].name ? strlen(schema->types[i].name) : 0) + schema->types[i].field_count * 8;
    return size + schema->global_count * 8;
}

static void write_schema(unsigned char *buffer, size_t *offset, const DropSchema *schema) {
    size_t cursor = *offset;
    size_t count = schema ? schema->count : 0;
    put_u32(buffer + cursor, (uint32_t)count); cursor += 4;
    for (size_t i = 0; i < count; i++) {
        const DropType *type = &schema->types[i];
        put_u32(buffer + cursor, type->kind); cursor += 4;
        put_u32(buffer + cursor, (uint32_t)type->stride); cursor += 4;
        put_u32(buffer + cursor, type->element); cursor += 4;
        put_u32(buffer + cursor, (uint32_t)type->field_count); cursor += 4;
        size_t name_length = type->name ? strlen(type->name) : 0;
        put_u32(buffer + cursor, (uint32_t)name_length); cursor += 4;
        if (name_length) { memcpy(buffer + cursor, type->name, name_length); cursor += name_length; }
        for (size_t j = 0; j < type->field_count; j++) {
            put_u32(buffer + cursor, (uint32_t)type->fields[j].offset); cursor += 4;
            put_u32(buffer + cursor, type->fields[j].type); cursor += 4;
        }
    }
    count = schema ? schema->global_count : 0;
    put_u32(buffer + cursor, (uint32_t)count); cursor += 4;
    for (size_t i = 0; i < count; i++) {
        put_u32(buffer + cursor, (uint32_t)schema->globals[i].offset); cursor += 4;
        put_u32(buffer + cursor, schema->globals[i].type); cursor += 4;
    }
    *offset = cursor;
}

static size_t imports_size(const NativeImports *imports) {
    size_t size = 8;
    if (imports) {
        for (size_t i = 0; i < imports->count; i++)
            size += 17 + strlen(imports->items[i].name) +
                (imports->items[i].signature ? strlen(imports->items[i].signature) : 0);
        for (size_t i = 0; i < imports->requirement_count; i++) {
            const NativeRequirement *r = &imports->requirements[i];
            size += 16 + strlen(r->id) + strlen(r->version) + strlen(r->manifest) +
                (r->metadata ? strlen(r->metadata) : 0);
        }
    }
    return size;
}
static void write_imports(unsigned char *buffer, size_t *off, const NativeImports *imports) {
    size_t count = imports ? imports->count : 0;
    put_u32(buffer + *off, (uint32_t)count); *off += 4;
    for (size_t i = 0; i < count; i++) {
        const NativeDecl *d = &imports->items[i];
        size_t name = strlen(d->name), sig = d->signature ? strlen(d->signature) : 0;
        put_u32(buffer + *off, (uint32_t)name); *off += 4;
        memcpy(buffer + *off, d->name, name); *off += name;
        put_u32(buffer + *off, d->signature ? (uint32_t)sig : UINT32_MAX); *off += 4;
        if (sig) { memcpy(buffer + *off, d->signature, sig); *off += sig; }
        buffer[(*off)++] = (unsigned char)((d->borrows_arguments ? 1 : 0) | (d->returns_owned ? 2 : 0));
        put_u64(buffer + *off, d->abi_hash); *off += 8;
    }
    size_t requirements = imports ? imports->requirement_count : 0;
    put_u32(buffer + *off, (uint32_t)requirements); *off += 4;
    for (size_t i = 0; i < requirements; i++) {
        const NativeRequirement *r = &imports->requirements[i];
        const char *values[] = {r->id, r->version, r->manifest, r->metadata ? r->metadata : ""};
        for (size_t j = 0; j < 4; j++) {
            size_t n = strlen(values[j]);
            put_u32(buffer + *off, (uint32_t)n); *off += 4;
            memcpy(buffer + *off, values[j], n); *off += n;
        }
    }
}

unsigned char *image_write(Function *const *functions, size_t count,
                           size_t entry_index, size_t global_size, size_t *len) {
    if (!functions || count == 0 || count > 0xffffffffu || entry_index >= count)
        return NULL;

    const DropSchema *schema = functions[entry_index]->schema;
    const NativeImports *imports = functions[entry_index]->imports;
    size_t total = IMAGE_HEADER_SIZE + schema_size(schema) + imports_size(imports);
    size_t *sizes = (size_t *)malloc(count * sizeof *sizes);
    if (!sizes) return NULL;
    for (size_t i = 0; i < count; i++) {
        if (!function_concurrency_valid(functions[i], global_size) ||
            functions[i]->concurrency.global_count > UINT32_MAX ||
            !function_size(functions[i], &sizes[i])) {
            free(sizes);
            return NULL;
        }
        total += sizes[i];
    }

    unsigned char *buf = (unsigned char *)malloc(total);
    if (!buf) {
        free(sizes);
        return NULL;
    }

    size_t off = 0;
    memcpy(buf, IMAGE_MAGIC, 8);
    off = 8;
    put_u32(buf + off, IMAGE_VERSION);
    off += 4;
    put_u64(buf + off, native_imports_hash(imports));
    off += 8;
    put_u64(buf + off, (uint64_t)global_size);
    off += 8;
    put_u32(buf + off, (uint32_t)count);
    off += 4;
    put_u32(buf + off, (uint32_t)entry_index);
    off += 4;

    for (size_t i = 0; i < count; i++) {
        const Function *fn = functions[i];

        size_t name_len = fn->name ? strlen(fn->name) : 0;
        put_u32(buf + off, (uint32_t)name_len);
        off += 4;
        if (name_len) {
            memcpy(buf + off, fn->name, name_len);
            off += name_len;
        }

        put_u32(buf + off, (uint32_t)fn->code_len);
        off += 4;
        for (size_t k = 0; k < fn->code_len; k++) {
            put_u64(buf + off, fn->code[k]);
            off += 8;
        }

        put_u32(buf + off, (uint32_t)fn->const_count);
        off += 4;
        for (size_t k = 0; k < fn->const_count; k++) {
            const Const *c = &fn->consts[k];
            switch (c->kind) {
            case CONST_INT:
                buf[off] = CONST_INT;
                put_u64(buf + off + 1, (uint64_t)c->as.i);
                off += 9;
                break;
            case CONST_FLOAT:
                buf[off] = CONST_FLOAT;
                put_f64(buf + off + 1, c->as.f);
                off += 9;
                break;
            case CONST_STRING: {
                size_t str_len = c->as.str ? c->as.str->length : 0;
                buf[off] = CONST_STRING;
                put_u32(buf + off + 1, (uint32_t)str_len);
                off += 5;
                if (str_len) {
                    memcpy(buf + off, string_data(c->as.str), str_len);
                    off += str_len;
                }
                break;
            }
            case CONST_FUNC: {
                uint32_t index = 0;
                if (!function_index(functions, count, c->as.fn, &index)) {
                    free(buf);
                    free(sizes);
                    return NULL;
                }
                buf[off] = CONST_FUNC;
                put_u32(buf + off + 1, index);
                off += 5;
                break;
            }
            default:
                free(buf);
                free(sizes);
                return NULL;
            }
        }

        put_u32(buf + off, (uint32_t)fn->param_count);
        off += 4;
        put_u32(buf + off, (uint32_t)fn->parameter_bytes); off += 4;
        put_u32(buf + off, (uint32_t)fn->result_bytes); off += 4;
        put_u32(buf + off, fn->result_drop); off += 4;
        put_u32(buf + off, fn->align_frame ? 1u : 0u); off += 4;
        put_u32(buf + off, (uint32_t)fn->frame_size);
        off += 4;
        put_u32(buf + off, (uint32_t)fn->up_count);
        off += 4;
        put_u32(buf + off, (uint32_t)fn->up_total);
        off += 4;
        for (size_t k = 0; k < fn->up_count; k++) {
            put_u32(buf + off, (uint32_t)fn->up_off[k]);
            off += 4;
        }
        for (size_t k = 0; k < fn->up_count; k++) {
            put_u32(buf + off, (uint32_t)fn->up_size[k]);
            off += 4;
        }
        put_u32(buf + off, fn->capture_drop); off += 4;
        put_u32(buf + off, (uint32_t)fn->cleanup_count); off += 4;
        for (size_t k = 0; k < fn->cleanup_count; k++) {
            CleanupEntry entry = fn->cleanups[k];
            put_u32(buf + off, (uint32_t)entry.offset); off += 4;
            put_u32(buf + off, (uint32_t)entry.flag); off += 4;
            put_u32(buf + off, (uint32_t)entry.begin); off += 4;
            put_u32(buf + off, (uint32_t)entry.end); off += 4;
            put_u32(buf + off, entry.type); off += 4;
            put_u32(buf + off, entry.parameter); off += 4;
        }
        const FunctionConcurrency *c = &fn->concurrency;
        put_u32(buf + off, (c->checked ? 1u : 0u) | (c->calls_native ? 2u : 0u)); off += 4;
        put_u32(buf + off, c->effects); off += 4;
        put_u32(buf + off, c->body_effects); off += 4;
        put_u32(buf + off, c->capture_effects); off += 4;
        put_u32(buf + off, c->result_transfer); off += 4;
        put_u32(buf + off, (uint32_t)c->global_count); off += 4;
        put_u32(buf + off, c->scoped_borrows); off += 4;
        if (c->checked) {
            for (int k = 0; k < fn->param_count; k++) {
                FunctionParameter p = c->parameters[k];
                put_u32(buf + off, p.offset); off += 4;
                put_u32(buf + off, p.size); off += 4;
                put_u32(buf + off, p.transfer); off += 4;
                put_u32(buf + off, p.loans); off += 4;
                put_u32(buf + off, p.moves); off += 4;
                put_u32(buf + off, p.drop); off += 4;
                put_u32(buf + off, p.scoped_loans); off += 4;
                put_u32(buf + off, p.borrow_size); off += 4;
                put_u32(buf + off, p.borrow_transfer); off += 4;
                put_u32(buf + off, p.borrow_drop); off += 4;
                put_u32(buf + off, p.borrow_indirect); off += 4;
            }
            for (size_t k = 0; k < fn->up_count; k++) {
                put_u32(buf + off, c->captures[k].transfer); off += 4;
                put_u32(buf + off, c->captures[k].moves); off += 4;
                put_u32(buf + off, c->captures[k].drop); off += 4;
            }
            for (size_t k = 0; k < c->global_count; k++) {
                uint32_t target;
                if (!function_index(functions, count, c->globals[k].function, &target)) {
                    free(buf); free(sizes); return NULL;
                }
                put_u32(buf + off, (uint32_t)c->globals[k].offset); off += 4;
                put_u32(buf + off, target); off += 4;
            }
        }
    }

    write_schema(buf, &off, schema);
    write_imports(buf, &off, imports);
    free(sizes);
    if (off != total) { /* the sizing and emit passes disagree: a bug */
        free(buf);
        return NULL;
    }
    if (len) *len = off;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Loading                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    const unsigned char *data;
    size_t len;
    size_t off; /* always <= len */
} Reader;

static bool rd(Reader *r, size_t n, const unsigned char **out) {
    if (r->len - r->off < n) return false;
    *out = r->data + r->off;
    r->off += n;
    return true;
}

static bool rd_u32(Reader *r, uint32_t *out) {
    const unsigned char *p;
    if (!rd(r, 4, &p)) return false;
    *out = get_u32(p);
    return true;
}

static bool rd_u64(Reader *r, uint64_t *out) {
    const unsigned char *p;
    if (!rd(r, 8, &p)) return false;
    *out = get_u64(p);
    return true;
}

static bool read_text(Reader *r, const char **out, bool nullable) {
    uint32_t length;
    *out = NULL;
    if (!rd_u32(r, &length)) return false;
    if (nullable && length == UINT32_MAX) return true;
    const unsigned char *text;
    if (!rd(r, length, &text) || memchr(text, 0, length)) return false;
    char *copy = malloc((size_t)length + 1);
    if (!copy) return false;
    memcpy(copy, text, length); copy[length] = 0; *out = copy;
    return true;
}
static NativeImports *load_imports(Reader *r) {
    uint32_t count;
    if (!rd_u32(r, &count) || count > (r->len - r->off) / 17) return NULL;
    NativeImports *imports = calloc(1, sizeof *imports);
    if (!imports) return NULL;
    imports->items = count ? calloc(count, sizeof *imports->items) : NULL;
    if (count && !imports->items) { free(imports); return NULL; }
    imports->count = count;
    for (size_t i = 0; i < count; i++) {
        NativeDecl *d = &imports->items[i];
        const unsigned char *flags;
        if (!read_text(r, &d->name, false) || !d->name[0] ||
            !read_text(r, &d->signature, true) || !rd(r, 1, &flags) || *flags > 3) {
            native_imports_free(imports); return NULL;
        }
        d->borrows_arguments = (*flags & 1) != 0;
        d->returns_owned = (*flags & 2) != 0;
        const unsigned char *abi;
        if (!rd(r, 8, &abi)) { native_imports_free(imports); return NULL; }
        d->abi_hash = get_u64(abi);
    }
    uint32_t requirement_count;
    if (!rd_u32(r, &requirement_count) || requirement_count > (r->len - r->off) / 16) {
        native_imports_free(imports); return NULL;
    }
    for (size_t i = 0; i < requirement_count; i++) {
        const char *id = NULL, *version = NULL, *manifest = NULL, *metadata = NULL;
        bool ok = read_text(r, &id, false) && read_text(r, &version, false) &&
            read_text(r, &manifest, false) && read_text(r, &metadata, false) && id[0] && version[0] && manifest[0] &&
            native_imports_require(imports, id, version, manifest) && imports->requirement_count == i + 1;
        if (ok) {
            if (metadata[0]) imports->requirements[imports->requirement_count - 1].metadata = (char *)metadata;
            else free((char *)metadata);
        } else free((char *)metadata);
        free((char *)id); free((char *)version); free((char *)manifest);
        if (!ok || imports->requirement_count != i + 1) { native_imports_free(imports); return NULL; }
    }
    return imports;
}

/* A function constant, to patch once every function exists. */
typedef struct {
    uint32_t function;
    uint32_t const_index;
    uint32_t target;
    bool dependency;
} FuncFixup;

/* Free a function the loader allocated: its constant strings, its name copy,
   its code and up tables, and the struct itself. */
/* An image-loaded function owns its name (a copy read from the image);
   `function_free` releases the rest, constant strings included. */
static void free_function(Function *fn) {
    function_free(fn);
    ob_free((Obj *)fn);
}

static bool load_function(Reader *r, Function *fn, uint32_t function_index,
                          uint32_t count, Array *fixups) {
    uint32_t name_len = 0;
    const unsigned char *name = NULL;
    if (!rd_u32(r, &name_len) || !rd(r, name_len, &name)) return false;
    char *copy = (char *)malloc((size_t)name_len + 1);
    if (!copy) return false;
    memcpy(copy, name, name_len);
    copy[name_len] = '\0';
    fn->name = copy;

    uint32_t code_len = 0;
    if (!rd_u32(r, &code_len)) return false;
    if (code_len) {
        const unsigned char *bytes = NULL;
        if (!rd(r, (size_t)code_len * 8, &bytes)) return false;
        fn->code = (Instruction *)malloc((size_t)code_len * sizeof(Instruction));
        if (!fn->code) return false;
        for (uint32_t k = 0; k < code_len; k++)
            fn->code[k] = get_u64(bytes + (size_t)k * 8);
        fn->code_len = fn->code_cap = code_len;
    }

    uint32_t const_count = 0;
    if (!rd_u32(r, &const_count)) return false;
    for (uint32_t k = 0; k < const_count; k++) {
        const unsigned char *tag_bytes = NULL;
        if (!rd(r, 1, &tag_bytes)) return false;
        const unsigned char *p = NULL;
        switch (tag_bytes[0]) {
        case CONST_INT: {
            if (!rd(r, 8, &p)) return false;
            if (function_add_const(fn, const_int((int64_t)get_u64(p))) < 0) return false;
            break;
        }
        case CONST_FLOAT: {
            if (!rd(r, 8, &p)) return false;
            if (function_add_const(fn, const_float(get_f64(p))) < 0) return false;
            break;
        }
        case CONST_STRING: {
            uint32_t str_len = 0;
            if (!rd_u32(r, &str_len) || !rd(r, str_len, &p)) return false;
            String *s = string_new_len((const char *)p, str_len);
            if (!s) return false;
            if (function_add_const(fn, const_string(s)) < 0) {
                string_free(s);
                return false;
            }
            break;
        }
        case CONST_FUNC: {
            uint32_t target = 0;
            if (!rd_u32(r, &target) || target >= count) return false;
            int index = function_add_const(fn, const_func(NULL));
            if (index < 0) return false;
            FuncFixup fix = { function_index, (uint32_t)index, target, false };
            size_t before = array_length(fixups);
            array_push(fixups, &fix);
            if (array_length(fixups) != before + 1) return false;
            break;
        }
        default:
            return false;
        }
    }

    uint32_t param_count = 0, frame_size = 0, up_count = 0, up_total = 0;
    uint32_t parameter_bytes = 0, result_bytes = 0, align_frame = 0;
    if (!rd_u32(r, &param_count) || !rd_u32(r, &parameter_bytes) ||
        !rd_u32(r, &result_bytes) || !rd_u32(r, &fn->result_drop) ||
        !rd_u32(r, &align_frame) || align_frame > 1 || !rd_u32(r, &frame_size) ||
        !rd_u32(r, &up_count) || !rd_u32(r, &up_total))
        return false;
    if (param_count > INT_MAX || parameter_bytes > frame_size || result_bytes > frame_size) return false;
    fn->parameter_bytes = parameter_bytes;
    fn->result_bytes = result_bytes;
    fn->align_frame = align_frame != 0;
    fn->param_count = (int)param_count;
    fn->frame_size = frame_size;
    fn->up_count = up_count;
    fn->up_total = up_total;

    if (up_count) {
        fn->up_off = (size_t *)malloc((size_t)up_count * sizeof(size_t));
        fn->up_size = (size_t *)malloc((size_t)up_count * sizeof(size_t));
        if (!fn->up_off || !fn->up_size) return false;
        for (uint32_t k = 0; k < up_count; k++) {
            uint32_t v = 0;
            if (!rd_u32(r, &v)) return false;
            fn->up_off[k] = v;
        }
        for (uint32_t k = 0; k < up_count; k++) {
            uint32_t v = 0;
            if (!rd_u32(r, &v)) return false;
            fn->up_size[k] = v;
        }
    }
    uint32_t cleanups;
    if (!rd_u32(r, &fn->capture_drop) || !rd_u32(r, &cleanups) || cleanups > (r->len - r->off) / 24) return false;
    if (cleanups) {
        fn->cleanups = calloc(cleanups, sizeof(CleanupEntry));
        if (!fn->cleanups) return false;
        fn->cleanup_count = cleanups;
        for (size_t i = 0; i < cleanups; i++) {
            uint32_t offset, flag, begin, end, type, parameter;
            if (!rd_u32(r, &offset) || !rd_u32(r, &flag) || !rd_u32(r, &begin) || !rd_u32(r, &end) || !rd_u32(r, &type) || !rd_u32(r, &parameter) || parameter > 1) return false;
            if ((size_t)offset + sizeof(Obj *) > fn->frame_size ||
                (flag != UINT32_MAX && flag >= fn->frame_size) || begin > fn->code_len ||
                (end != UINT32_MAX && (end < begin || end > fn->code_len))) return false;
            fn->cleanups[i] = (CleanupEntry){offset, flag == UINT32_MAX ? SIZE_MAX : flag,
                begin, end == UINT32_MAX ? SIZE_MAX : end, type, parameter != 0};
        }
    }
    FunctionConcurrency *c = &fn->concurrency;
    uint32_t flags, globals;
    if (!rd_u32(r, &flags) || flags > 3 || !rd_u32(r, &c->effects) ||
        !rd_u32(r, &c->body_effects) || !rd_u32(r, &c->capture_effects) ||
        !rd_u32(r, &c->result_transfer) || !rd_u32(r, &globals) || !rd_u32(r, &c->scoped_borrows)) return false;
    c->checked = (flags & 1) != 0; c->calls_native = (flags & 2) != 0;
    if (!c->checked) return !flags && !c->effects && !c->body_effects && !c->capture_effects && !c->result_transfer && !globals && !c->scoped_borrows;
    if ((size_t)param_count > (r->len - r->off) / 44) return false;
    c->parameters = param_count ? calloc(param_count, sizeof *c->parameters) : NULL;
    if (param_count && !c->parameters) return false;
    for (size_t i = 0; i < param_count; i++) {
        FunctionParameter *p = &c->parameters[i];
        uint32_t moves, indirect;
        if (!rd_u32(r, &p->offset) || !rd_u32(r, &p->size) || !rd_u32(r, &p->transfer) ||
            !rd_u32(r, &p->loans) || !rd_u32(r, &moves) || moves > 1 || !rd_u32(r, &p->drop) ||
            !rd_u32(r, &p->scoped_loans) || !rd_u32(r, &p->borrow_size) || !rd_u32(r, &p->borrow_transfer) ||
            !rd_u32(r, &p->borrow_drop) || !rd_u32(r, &indirect) || indirect > 1) return false;
        p->moves = moves != 0;
        p->borrow_indirect = indirect != 0;
    }
    if ((size_t)up_count > (r->len - r->off) / 12) return false;
    c->captures = up_count ? calloc(up_count, sizeof *c->captures) : NULL;
    if (up_count && !c->captures) return false;
    for (size_t i = 0; i < up_count; i++) {
        uint32_t moves;
        if (!rd_u32(r, &c->captures[i].transfer) || !rd_u32(r, &moves) || moves > 1 || !rd_u32(r, &c->captures[i].drop)) return false;
        c->captures[i].moves = moves != 0;
    }
    if ((size_t)globals > (r->len - r->off) / 8) return false;
    c->globals = globals ? calloc(globals, sizeof *c->globals) : NULL;
    if (globals && !c->globals) return false;
    c->global_count = globals;
    for (size_t i = 0; i < globals; i++) {
        uint32_t offset, target;
        if (!rd_u32(r, &offset) || !rd_u32(r, &target) || target >= count) return false;
        c->globals[i].offset = offset;
        FuncFixup fix = {function_index, (uint32_t)i, target, true};
        if (array_push(fixups, &fix) != 0) return false;
    }
    return true;
}

static DropSchema *load_schema(Reader *reader, size_t global_size) {
    uint32_t count;
    if (!rd_u32(reader, &count) || count > (reader->len - reader->off) / 20) return NULL;
    DropSchema *schema = drop_schema_new();
    if (!schema) return NULL;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t kind, stride, element, fields;
        if (!rd_u32(reader, &kind) || !rd_u32(reader, &stride) || !rd_u32(reader, &element) ||
            !rd_u32(reader, &fields) || kind > OBJ_CHANNEL_RECEIVE_RESULT || fields > (reader->len - reader->off) / 8 ||
            (element != DROP_NONE && element >= count)) goto fail;
        uint32_t index = drop_schema_add(schema, (ObjKind)kind);
        if (index == DROP_NONE) goto fail;
        DropType *type = &schema->types[index];
        if (!read_text(reader, &type->name, false)) goto fail;
        type->stride = stride;
        type->element = element;
        if (fields) {
            type->fields = calloc(fields, sizeof(DropField));
            if (!type->fields) goto fail;
            type->field_count = fields;
            for (size_t j = 0; j < fields; j++) {
                uint32_t offset, child;
                if (!rd_u32(reader, &offset) || !rd_u32(reader, &child) || child >= count) goto fail;
                type->fields[j] = (DropField){offset, child};
            }
        }
    }
    if (!rd_u32(reader, &count) || count > (reader->len - reader->off) / 8) goto fail;
    if (count) {
        schema->globals = calloc(count, sizeof(GlobalDrop));
        if (!schema->globals) goto fail;
        schema->global_count = count;
        for (size_t i = 0; i < count; i++) {
            uint32_t offset, type;
            if (!rd_u32(reader, &offset) || !rd_u32(reader, &type) ||
                (size_t)offset + sizeof(Obj *) > global_size || type >= schema->count) goto fail;
            schema->globals[i] = (GlobalDrop){offset, type};
        }
    }
    return schema;
fail:
    drop_schema_release(schema);
    return NULL;
}

static bool load_image(const unsigned char *data, size_t len, Image *image) {
    memset(image, 0, sizeof *image);

    Reader r = { data, len, 0 };
    const unsigned char *magic = NULL;
    uint32_t version = 0, count = 0, entry_index = 0;
    uint64_t native_hash = 0, global_size = 0;
    if (!rd(&r, 8, &magic) || memcmp(magic, IMAGE_MAGIC, 8) != 0) return false;
    if (!rd_u32(&r, &version) || version != IMAGE_VERSION) return false;
    if (!rd_u64(&r, &native_hash)) return false;
    if (!rd_u64(&r, &global_size)) return false;
    if (!rd_u32(&r, &count) || !rd_u32(&r, &entry_index)) return false;
    if (count == 0 || entry_index >= count) return false;

    Function **functions = (Function **)calloc(count, sizeof *functions);
    if (!functions) return false;
    Array *fixups = array_new(sizeof(FuncFixup));
    if (!fixups) {
        free(functions);
        return false;
    }

    bool ok = true;
    for (uint32_t i = 0; i < count && ok; i++) {
        functions[i] = function_new(NULL);
        if (!functions[i]) {
            ok = false;
            break;
        }
        ok = load_function(&r, functions[i], i, count, fixups);
    }
    DropSchema *schema = ok ? load_schema(&r, (size_t)global_size) : NULL;
    if (!schema) ok = false;
    NativeImports *imports = ok ? load_imports(&r) : NULL;
    if (!imports) ok = false;
    if (ok && native_hash != native_imports_hash(imports)) ok = false;
    if (ok) for (size_t i = 0; i < count; i++) {
        Function *function = functions[i];
        function->schema = schema;
        function->imports = imports;
        if (!bytecode_validate(function->code,function->code_len)) ok = false;
        for (size_t j = 0; ok && j < function->code_len; j += opcode_words(OP_GET(function->code[j])))
            if (OP_GET(function->code[j]) == OP_CALLNATIVE && OP_B(function->code[j]) >= imports->count) ok = false;
        if (function->capture_drop != DROP_NONE && function->capture_drop >= schema->count) ok = false;
        if (function->result_drop != DROP_NONE &&
            (function->result_drop >= schema->count || function->result_bytes != sizeof(void *))) ok = false;
        for (size_t j = 0; j < function->cleanup_count; j++)
            if ((function->cleanups[j].type != DROP_NONE && function->cleanups[j].type >= schema->count) ||
                !bytecode_boundary(function->code,function->code_len,function->cleanups[j].begin) ||
                (function->cleanups[j].end != SIZE_MAX && !bytecode_boundary(function->code,function->code_len,function->cleanups[j].end))) ok = false;
    }
    if (ok && r.off != len) ok = false; /* trailing bytes */

    if (ok) {
        for (size_t i = 0; i < array_length(fixups); i++) {
            FuncFixup *fix = (FuncFixup *)array_get(fixups, i);
            if (fix->dependency)
                functions[fix->function]->concurrency.globals[fix->const_index].function = functions[fix->target];
            else functions[fix->function]->consts[fix->const_index] = const_func(functions[fix->target]);
        }
        for (size_t i = 0; i < count; i++)
            if (!function_concurrency_valid(functions[i], (size_t)global_size)) ok = false;
    }
    array_destroy(fixups);

    BytecodeStorage *storage = ok ? bytecode_storage_create(functions, count, (size_t)global_size, schema, imports) : NULL;
    if (!storage) ok = false;

    if (!ok) {
        native_imports_free(imports);
        drop_schema_release(schema);
        for (uint32_t i = 0; i < count; i++) {
            if (!functions[i]) break;
            free_function(functions[i]);
        }
        free(functions);
        return false;
    }

    image->imports = imports;
    image->schema = schema;
    image->entry = functions[entry_index];
    image->global_size = (size_t)global_size;
    image->functions = functions;
    image->count = count;
    image->storage = storage;
    return true;
}

bool image_load(const unsigned char *data, size_t len, Image *image) {
    Arena *previous = ob_arena();
    ob_set_arena(NULL);
    bool ok = load_image(data, len, image);
    ob_set_arena(previous);
    return ok;
}

void image_free(Image *image) {
    if (image->storage) bytecode_storage_release(image->storage);
    else {
        native_imports_free(image->imports);
        for (size_t i = 0; i < image->count; i++) free_function(image->functions[i]);
        drop_schema_release(image->schema);
    }
    image->imports = NULL;
    image->storage = NULL;
    free(image->functions);
    image->schema = NULL;
    image->entry = NULL;
    image->functions = NULL;
    image->count = 0;
    image->global_size = 0;
}
