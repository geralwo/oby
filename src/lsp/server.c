#include "native/native.h"
#include "native/project.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "core/embed.h"
#include "core/json_error.h"
#include "core/version.h"
#include "compiler/frontend.h"
#include "compiler/type.h"
#include "lsp/wire.h"
#include "lsp/query.h"
#include "lsp/server.h"
#include "lsp/uri.h"

#include "json.h"   /* vendor/json.h — request parsing, public domain */

/* An open document: the URI exactly as the client sent it (it goes back out
   verbatim), the path behind it when it is a file, and the editor's text. The
   text is the truth while the document is open — the file on disk may be
   stale. */
typedef struct LspDocument {
    char *uri;
    char *path;
    long long version;
    char *source;         /* borrowed from `fe`: the buffer its tokens point into */
    size_t source_len;
    NativeProject *project;
    Frontend fe;          /* the checked program; its diag captures diagnostics */
    Array *published;     /* char* URIs this document last published for */
    Array *deps;          /* char* paths this document's last check read (`use`) */
    bool affected;        /* transient: a re-check pass is walking this document */
    struct LspDocument *next;
} LspDocument;

typedef struct {
    FILE *in;
    FILE *out;
    bool initialized;
    bool shutdown_received;
    bool hierarchical_symbols;   /* the client's documentSymbol shape */
    const char *encoding;   /* the negotiated position encoding, §4.1 */
    const char *project_override;
    LspDocument *docs;
} LspServer;

/* A malloc'd copy of `s`. */
static char *copy_string(const char *s) {
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (copy) memcpy(copy, s, len + 1);
    return copy;
}

/* ------------------------------------------------------------------ */
/* Reading requests (vendor/json.h)                                   */
/* ------------------------------------------------------------------ */

typedef struct json_value_s JValue;

/* The member `key` of an object value, or NULL. */
static JValue *jmem(JValue *value, const char *key) {
    struct json_object_s *object = value ? json_value_as_object(value) : NULL;
    if (!object) return NULL;
    for (struct json_object_element_s *e = object->start; e; e = e->next) {
        if (e->name && strcmp(e->name->string, key) == 0) return e->value;
    }
    return NULL;
}

/* A string's bytes, or NULL. */
static const char *jstr(JValue *value) {
    struct json_string_s *s = value ? json_value_as_string(value) : NULL;
    return s ? s->string : NULL;
}

/* An array, or NULL — json.h's `json_value_as_*` helpers dereference without a
   NULL check, so every one goes through a guard like this. */
static struct json_array_s *jarr(JValue *value) {
    return value ? json_value_as_array(value) : NULL;
}

/* A boolean, when it is one. */
static bool jbool(JValue *value, bool *out) {
    if (!value) return false;
    if (json_value_is_true(value)) {
        *out = true;
        return true;
    }
    if (json_value_is_false(value)) {
        *out = false;
        return true;
    }
    return false;
}

/* The value of a number that is an exact integer. */
static bool jint(JValue *value, long long *out) {
    struct json_number_s *number = value ? json_value_as_number(value) : NULL;
    if (!number || number->number_size == 0 || number->number_size >= 32) return false;
    char buf[32];
    memcpy(buf, number->number, number->number_size);
    buf[number->number_size] = '\0';
    double d = strtod(buf, NULL);
    long long i = (long long)d;
    if ((double)i != d) return false;
    *out = i;
    return true;
}

/* The parsed body (one allocation; the caller frees it), or NULL with `note`
   naming the failure and where it is. */
static JValue *jparse(const char *body, size_t len, char *note, size_t cap) {
    struct json_parse_result_s result;
    memset(&result, 0, sizeof result);
    JValue *root = json_parse_ex(body, len, json_parse_flags_default, NULL, NULL, &result);
    if (!root) {
        char message[128];
        oby_json_error_message(message, sizeof message, result.error, result.error_offset,
                               result.error_line_no, result.error_row_no + 1);
        snprintf(note, cap, "invalid JSON: %s", message);
    }
    return root;
}

/* The request id to echo: a number keeps its source text; anything else is
   written back out (a client correlates an id by value, not by bytes). */
static void jid(JValue *value, JsonBuf *out) {
    if (!value) {
        json_buf_printf(out, "null");
        return;
    }
    struct json_number_s *number = json_value_as_number(value);
    if (number && number->number) {
        json_buf_printf(out, "%.*s", (int)number->number_size, number->number);
        return;
    }
    size_t len = 0;
    char *text = (char *)json_write_minified(value, &len);
    if (!text) {
        json_buf_printf(out, "null");
        return;
    }
    json_buf_printf(out, "%s", text);
    free(text);
}

/* ------------------------------------------------------------------ */
/* Responses                                                          */
/* ------------------------------------------------------------------ */

/* `id` is the request id's source text, echoed verbatim so any id shape
   (number, string with escapes, ...) survives. NULL means "no id at all",
   which only a parse error can have: it is reported as `"id":null`. */
static void send_result(LspServer *s, const char *id, size_t id_len,
                        const char *result_json) {
    if (!id) {
        id = "null";
        id_len = 4;
    }
    frame_writef(s->out, "{\"jsonrpc\":\"2.0\",\"id\":%.*s,\"result\":%s}",
                 (int)id_len, id, result_json);
}

static void send_error(LspServer *s, const char *id, size_t id_len, int code,
                       const char *message) {
    if (!id) {
        id = "null";
        id_len = 4;
    }
    char escaped[768];
    json_escape(escaped, sizeof escaped, message);
    frame_writef(s->out,
                 "{\"jsonrpc\":\"2.0\",\"id\":%.*s,"
                 "\"error\":{\"code\":%d,\"message\":\"%s\"}}",
                 (int)id_len, id, code, escaped);
}

/* ------------------------------------------------------------------ */
/* Documents                                                          */
/* ------------------------------------------------------------------ */

static LspDocument *doc_find(LspServer *s, const char *uri) {
    for (LspDocument *doc = s->docs; doc; doc = doc->next) {
        if (strcmp(doc->uri, uri) == 0) return doc;
    }
    return NULL;
}

static void doc_free(LspDocument *doc) {
    frontend_free(&doc->fe);   /* frees the source buffer too */
    native_project_free(doc->project);
    free(doc->uri);
    free(doc->path);
    if (doc->published) {
        for (size_t i = 0; i < array_length(doc->published); i++)
            free(*(char **)array_get(doc->published, i));
        array_free(doc->published);
    }
    if (doc->deps) {
        for (size_t i = 0; i < array_length(doc->deps); i++)
            free(*(char **)array_get(doc->deps, i));
        array_free(doc->deps);
    }
    free(doc);
}

static void doc_remove(LspServer *s, const char *uri) {
    LspDocument **link = &s->docs;
    while (*link) {
        if (strcmp((*link)->uri, uri) == 0) {
            LspDocument *dead = *link;
            *link = dead->next;
            doc_free(dead);
            return;
        }
        link = &(*link)->next;
    }
}

/* The name this document is checked under: its path when it has one — so
   relative `use` imports resolve against the right directory — else its URI.
   Diagnostics recorded against this file belong to this document. */
static const char *doc_label(LspDocument *doc) {
    return doc->path ? doc->path : doc->uri;
}

/* Does this path name a directory? Imports resolve against a document's
   directory, which is there even for a file the editor has not saved yet. */
static bool dir_exists(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    return S_ISDIR(st.st_mode);
}

/* `path`'s directory, in `buf`. */
static void parent_dir(const char *path, char *buf, size_t cap) {
    snprintf(buf, cap, "%s", path);
    char *slash = strrchr(buf, '/');
    if (slash) *slash = '\0';
    else buf[0] = '\0';
}

/* `/C:/Users/x` (how a Windows client's `file:///c%3A/…` URI decodes here)
   names `/mnt/c/Users/x` when this side is WSL. False when the path is not a
   drive path. */
static bool wsl_drive_path(const char *path, char *buf, size_t cap) {
    if (path[0] != '/' || path[1] == '\0' || path[2] != ':' || path[3] != '/') return false;
    char drive = path[1];
    if (drive >= 'A' && drive <= 'Z') drive = (char)(drive - 'A' + 'a');
    if (drive < 'a' || drive > 'z') return false;
    int n = snprintf(buf, cap, "/mnt/%c/%s", drive, path + 4);
    return n > 0 && (size_t)n < cap;
}

/* The filesystem path a document's URI names on this side: the decoded URI,
   or its WSL spelling when only that one has a directory here. */
static char *document_path(const char *uri) {
    char path[4096];
    if (!uri_to_path(uri, path, sizeof path)) return NULL;

    char dir[4096];
    parent_dir(path, dir, sizeof dir);
    if (!dir_exists(dir)) {
        char translated[4096];
        char translated_dir[4096];
        if (wsl_drive_path(path, translated, sizeof translated)) {
            parent_dir(translated, translated_dir, sizeof translated_dir);
            if (dir_exists(translated_dir)) return copy_string(translated);
        }
    }
    return copy_string(path);
}

/* The open documents as the frontend's source provider: a `use`d path the
   client has open is read from its buffer — the text its last check ran on —
   so an import is checked as it is being edited, not as it was last saved.
   Unknown paths fall back to the embedded table and the disk. */
static const char *doc_source_for(void *ctx, const char *path) {
    LspServer *s = (LspServer *)ctx;
    for (LspDocument *doc = s->docs; doc; doc = doc->next) {
        if (doc->path && strcmp(doc->path, path) == 0) return doc->source;
    }
    return NULL;
}

/* Parse and typecheck `text` with capture on, replacing the previous run (its
   arena goes first, like the CLI's Frontend cycles). The frontend owns the
   source buffer from here on and `doc->source` borrows it: the AST's tokens
   point into that buffer, so queries must use the very same one. */
static void doc_check(LspServer *s, LspDocument *doc, const char *text) {
    /* `text` may be the previous check's buffer (an import changed and this
       document is being re-checked), which `frontend_free` is about to
       release: copy before it does. */
    char *copy = copy_string(text);
    frontend_free(&doc->fe);
    native_project_free(doc->project);
    char project_error[2048];
    doc->project = native_project_read(doc_label(doc), s->project_override, project_error, sizeof project_error);
    doc->fe.natives = doc->project ? native_project_catalog(doc->project) : native_catalog();
    diag_set_capture(&doc->fe.diag, true);
    doc->fe.read_source = doc_source_for;
    doc->fe.read_ctx = s;
    if (!copy) {
        doc->source = NULL;
        doc->source_len = 0;
        return;
    }
    if (doc->project) frontend_run(&doc->fe, doc_label(doc), copy);
    else {
        frontend_parse(&doc->fe, doc_label(doc), copy);
        diag_error(&doc->fe.diag, (Token){0}, "native project: %s", project_error);
    }
    doc->source = doc->fe.source;
    doc->source_len = doc->source ? strlen(doc->source) : 0;
}

/* Publish one file's diagnostics against `uri`. `entries` NULL publishes the
   empty list, which is how a closed document's squigglies are cleared. Only
   entries whose `file` is `label` are included. */
static void publish_diagnostics(LspServer *s, const char *uri,
                                const char *source, size_t source_len,
                                Array *entries, const char *label) {
    JsonBuf b;
    json_buf_init(&b);
    json_buf_printf(&b,
                    "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
                    "\"params\":{\"uri\":\"");
    json_buf_escape(&b, uri);
    json_buf_printf(&b, "\",\"diagnostics\":[");

    bool first = true;
    for (size_t i = 0; entries && i < array_length(entries); i++) {
        DiagEntry *e = (DiagEntry *)array_get(entries, i);
        if (!e->file || strcmp(e->file, label) != 0) continue;

        /* The captured line and column are 1-based byte positions; the
           protocol wants zero-based positions in the negotiated encoding.
           Zero-length tokens get a 1-byte span so a caret can render. */
        size_t start = lsp_line_start(source, source_len, e->line - 1);
        if (e->column > 0) start += (size_t)(e->column - 1);
        if (start > source_len) start = source_len;
        size_t end = start + (e->length > 0 ? e->length : 1);
        if (end > source_len) end = source_len;

        LspPosition at = lsp_position_of(source, source_len, start, s->encoding);
        LspPosition to = lsp_position_of(source, source_len, end, s->encoding);

        json_buf_printf(&b,
                        "%s{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                        "\"end\":{\"line\":%d,\"character\":%d}},"
                        "\"severity\":%d,\"source\":\"oby\",\"message\":\"",
                        first ? "" : ",",
                        at.line, at.character, to.line, to.character, e->severity);
        json_buf_escape(&b, e->message);
        json_buf_printf(&b, "\"}");
        first = false;
    }
    json_buf_printf(&b, "]}}");

    if (!b.oom) frame_write(s->out, b.data);
    json_buf_free(&b);
}

/* Is a document open for this path? An open import is checked on its own, so
   its buffer — not the disk copy this check read — is the truth. */
static bool doc_open_for_path(LspServer *s, const char *path) {
    for (LspDocument *doc = s->docs; doc; doc = doc->next) {
        if (doc->path && strcmp(doc->path, path) == 0) return true;
    }
    return false;
}

/* The client's spelling of a server path, when the two sides write a drive
   differently: a Windows client's `file:///c%3A/…` URI decodes to `/c:/…`
   here while the file is really at `/mnt/c/…`. `from` is the document that
   asked — its own URI and path disagree in exactly that way, and the URI's
   prefix is the template. False when `from` did not go through that
   translation, or `path` is not on the same drive. */
static bool client_uri_for_path(LspDocument *from, const char *path,
                                char *buf, size_t cap) {
    if (!from || !from->path || !from->uri) return false;

    char decoded[4096];
    if (!uri_to_path(from->uri, decoded, sizeof decoded)) return false;

    /* `/mnt/c/…` here, `/c:/…` there, the same drive letter. */
    if (strlen(from->path) < 7 || strncmp(from->path, "/mnt/", 5) != 0 ||
        from->path[6] != '/')
        return false;
    if (strlen(decoded) < 4 || decoded[0] != '/' || decoded[2] != ':' ||
        decoded[3] != '/')
        return false;
    char drive = from->path[5];
    if (tolower((unsigned char)decoded[1]) != tolower((unsigned char)drive)) return false;

    /* Everything after the drive is spelled the same on both sides, so the
       URI's prefix before it (`file:///c%3A`) is the template for the rest. */
    const char *rest = from->path + 6;
    size_t rest_len = strlen(rest);
    size_t uri_len = strlen(from->uri);
    if (uri_len <= rest_len || strcmp(from->uri + uri_len - rest_len, rest) != 0)
        return false;
    size_t prefix_len = uri_len - rest_len;

    if (strlen(path) < 7 || strncmp(path, "/mnt/", 5) != 0 || path[6] != '/' ||
        tolower((unsigned char)path[5]) != tolower((unsigned char)drive))
        return false;

    size_t tail_len = strlen(path + 6);
    if (prefix_len + tail_len >= cap) return false;
    memcpy(buf, from->uri, prefix_len);
    memcpy(buf + prefix_len, path + 6, tail_len + 1);
    return true;
}

/* The URI a client knows a file by: the exact spelling of an open document
   that has this path, else the client's spelling of the path. */
static bool uri_for_file(LspServer *s, LspDocument *from, const char *path,
                         char *buf, size_t cap) {
    for (LspDocument *doc = s->docs; doc; doc = doc->next) {
        if (doc->path && strcmp(doc->path, path) == 0) {
            if (strlen(doc->uri) >= cap) return false;
            strcpy(buf, doc->uri);
            return true;
        }
    }
    if (client_uri_for_path(from, path, buf, cap)) return true;
    return path_to_uri(path, buf, cap);
}

/* Does any captured diagnostic belong to `file`? */
static bool file_has_entries(Array *entries, const char *file) {
    for (size_t i = 0; entries && i < array_length(entries); i++) {
        DiagEntry *e = (DiagEntry *)array_get(entries, i);
        if (e->file && strcmp(e->file, file) == 0) return true;
    }
    return false;
}

/* Is `uri` in `list`? */
static bool uri_in(Array *list, const char *uri) {
    for (size_t i = 0; list && i < array_length(list); i++) {
        if (strcmp(*(char **)array_get(list, i), uri) == 0) return true;
    }
    return false;
}

/* Record the paths this document's check read, so a change to any of them can
   re-check this document (`recheck_importers`). Called after every check, so
   the list always reflects the check that produced the current diagnostics. */
static void doc_record_deps(LspDocument *doc) {
    if (doc->deps) {
        for (size_t i = 0; i < array_length(doc->deps); i++)
            free(*(char **)array_get(doc->deps, i));
        array_free(doc->deps);
    }
    doc->deps = array_new(sizeof(char *));
    if (!doc->deps) return;

    const char *label = doc_label(doc);
    Array *units = doc->fe.sema.programs;
    for (size_t i = 0; units && i < array_length(units); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(units, i);
        if (embed_lookup(u->file)) continue;   /* the prelude is not a file here */
        if (strcmp(u->file, label) == 0) continue;
        char *copy = copy_string(u->file);
        if (copy) array_push(doc->deps, &copy);
    }
}

/* Is `uri` the URI of an open document? Its own check is the truth about it. */
static bool doc_open_for_uri(LspServer *s, const char *uri) {
    for (LspDocument *doc = s->docs; doc; doc = doc->next) {
        if (doc->uri && strcmp(doc->uri, uri) == 0) return true;
    }
    return false;
}

/* Publish diagnostics for every file this document's check covered: the
   document itself, plus each import it pulled in. An import the client has
   open is skipped — its own check is the truth. An import with nothing to say
   is published only when it had something before, so its squigglies go away
   without an empty frame on every keystroke. `clear` publishes the empty list
   for everything, which is how a closing document's squigglies go away. The
   embedded prelude is skipped: it is not a file the client can open. */
static void report_diagnostics(LspServer *s, LspDocument *doc, bool clear) {
    const char *label = doc_label(doc);
    Array *units = doc->fe.sema.programs;
    doc_record_deps(doc);

    /* A parse error stops before sema, so there are no units: the entry's own
       diagnostics are all there is. */
    if (!units || array_length(units) == 0) {
        publish_diagnostics(s, doc->uri, doc->source, doc->source_len,
                            clear ? NULL : doc->fe.diag.entries, label);
        return;
    }

    Array *now = array_new(sizeof(char *));
    if (!now) return;

    for (size_t i = 0; i < array_length(units); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(units, i);
        if (embed_lookup(u->file)) continue;

        bool is_entry = strcmp(u->file, label) == 0;
        if (!is_entry && doc_open_for_path(s, u->file)) continue;

        char uri[4096];
        if (is_entry) {
            snprintf(uri, sizeof uri, "%s", doc->uri);
        } else if (!uri_for_file(s, doc, u->file, uri, sizeof uri)) {
            continue;
        }

        /* An import with nothing to say is published only when it had
           something before, so its squigglies go away. */
        if (!clear && !is_entry && !uri_in(doc->published, uri) &&
            !file_has_entries(doc->fe.diag.entries, u->file))
            continue;

        publish_diagnostics(s, uri, u->source, strlen(u->source),
                            clear ? NULL : doc->fe.diag.entries, u->file);

        char *copy = copy_string(uri);
        if (copy) array_push(now, &copy);
    }

    /* A file that dropped out of the check — an import removed, say — is
       cleared. A file the client has open is skipped: its own check already
       published the truth, and clearing it here would wipe it. */
    for (size_t i = 0; doc->published && i < array_length(doc->published); i++) {
        char *old = *(char **)array_get(doc->published, i);
        if (uri_in(now, old)) continue;
        if (doc_open_for_uri(s, old)) continue;
        publish_diagnostics(s, old, NULL, 0, NULL, NULL);
    }

    for (size_t i = 0; doc->published && i < array_length(doc->published); i++)
        free(*(char **)array_get(doc->published, i));
    if (doc->published) array_free(doc->published);
    doc->published = now;
}

/* Is `path` in the borrowed path list `paths`? */
static bool path_in(Array *paths, const char *path) {
    for (size_t i = 0; i < array_length(paths); i++) {
        if (strcmp(*(char **)array_get(paths, i), path) == 0) return true;
    }
    return false;
}

/* Re-check the open documents whose diagnostics can depend on `changed_path`:
   every document whose last check read it, and — since one check loads the
   whole `use` graph — every document that read any of *those*, and so on. An
   import cycle just stops (each document is checked once), and `skip` is a
   document the caller has already checked. `changed_path` outlives the call
   (a document's path, or the caller's copy when a document just closed). */
static void recheck_importers(LspServer *s, const char *changed_path,
                              LspDocument *skip) {
    if (!changed_path) return;

    /* The paths whose change can matter. It grows as documents join the set:
       a re-checked document's own check reads the same graph. */
    Array *affected = array_new(sizeof(char *));
    if (!affected) return;
    array_push(affected, &changed_path);
    for (LspDocument *d = s->docs; d; d = d->next) d->affected = false;

    for (;;) {
        bool grew = false;
        for (LspDocument *d = s->docs; d; d = d->next) {
            if (d->affected || d == skip) continue;
            for (size_t i = 0; d->deps && i < array_length(d->deps); i++) {
                if (!path_in(affected, *(char **)array_get(d->deps, i))) continue;
                d->affected = true;
                if (d->path) array_push(affected, &d->path);
                grew = true;
                break;
            }
        }
        if (!grew) break;
    }

    for (LspDocument *d = s->docs; d; d = d->next) {
        if (!d->affected) continue;
        d->affected = false;
        doc_check(s, d, d->source ? d->source : "");
        report_diagnostics(s, d, false);
    }
    array_free(affected);
}

static void doc_open(LspServer *s, JValue *params) {
    JValue *td = jmem(params, "textDocument");
    const char *uri = jstr(jmem(td, "uri"));
    const char *text = jstr(jmem(td, "text"));
    if (!uri || !text) return;   /* a malformed notification is dropped */

    /* A re-open without a close starts fresh. */
    doc_remove(s, uri);

    LspDocument *doc = (LspDocument *)calloc(1, sizeof *doc);
    if (!doc) return;
    doc->uri = copy_string(uri);
    if (!doc->uri) {
        doc_free(doc);
        return;
    }

    doc->path = document_path(uri);

    long long version = 0;
    jint(jmem(td, "version"), &version);
    doc->version = version;

    doc->next = s->docs;
    s->docs = doc;

    doc_check(s, doc, text);
    report_diagnostics(s, doc, false);
    /* Its buffer now stands in for the file on disk, so the documents that
       `use` it may have new diagnostics. */
    recheck_importers(s, doc->path, doc);
}

static void doc_change(LspServer *s, JValue *params) {
    JValue *td = jmem(params, "textDocument");
    const char *uri = jstr(jmem(td, "uri"));
    if (!uri) return;
    LspDocument *doc = doc_find(s, uri);
    if (!doc) return;   /* changes only arrive for open documents */

    struct json_array_s *changes = jarr(jmem(params, "contentChanges"));
    if (!changes || changes->length == 0) return;

    /* We advertise Full sync, so an event is the whole document. A ranged
       edit here would silently go unapplied; drop the change instead. */
    JValue *last = NULL;
    for (struct json_array_element_s *e = changes->start; e; e = e->next) {
        if (jmem(e->value, "range")) return;
        last = e->value;
    }
    const char *text = jstr(jmem(last, "text"));
    if (!text) return;

    /* The spec: this version is the one after all the changes in the list. */
    long long version = doc->version;
    jint(jmem(td, "version"), &version);
    doc->version = version;

    doc_check(s, doc, text);
    report_diagnostics(s, doc, false);
    recheck_importers(s, doc->path, doc);
}

static void doc_close(LspServer *s, JValue *params) {
    JValue *td = jmem(params, "textDocument");
    const char *uri = jstr(jmem(td, "uri"));
    if (!uri) return;
    /* Clearing on close is the spec's rule for a single-file language: with
       the buffer gone the disk file is the truth, and it may differ. */
    LspDocument *doc = doc_find(s, uri);
    if (doc) report_diagnostics(s, doc, true);
    else publish_diagnostics(s, uri, NULL, 0, NULL, NULL);
    /* The buffer leaves the virtual FS with it, so an importer's check now
       reads the disk file: re-check them against the truth. */
    char *path = doc && doc->path ? copy_string(doc->path) : NULL;
    doc_remove(s, uri);
    recheck_importers(s, path, NULL);
    free(path);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

static void handle_initialize(LspServer *s, const char *id, size_t id_len,
                              JValue *params) {
    /* Position encoding (3.17): the client lists its preference in
       `general.positionEncodings`; only an encoding it offered is legal to
       return. Without a list, utf-16 is the only valid answer. */
    const char *encoding = "utf-16";
    JValue *capabilities = jmem(params, "capabilities");
    JValue *general = jmem(capabilities, "general");
    struct json_array_s *offered = jarr(jmem(general, "positionEncodings"));
    for (struct json_array_element_s *e = offered ? offered->start : NULL; e; e = e->next) {
        const char *name = jstr(e->value);
        if (name && strcmp(name, "utf-8") == 0) {
            encoding = "utf-8";
            break;
        }
        if (name && strcmp(name, "utf-16") == 0) break;   /* the default */
    }
    /* The documentSymbol shape depends on what the client can take. */
    JValue *text_caps = jmem(capabilities, "textDocument");
    JValue *ds_caps = jmem(text_caps, "documentSymbol");
    bool hierarchical = false;
    if (jbool(jmem(ds_caps, "hierarchicalDocumentSymbolSupport"), &hierarchical))
        s->hierarchical_symbols = hierarchical;

    s->encoding = encoding;
    s->initialized = true;

    frame_writef(s->out,
                 "{\"jsonrpc\":\"2.0\",\"id\":%.*s,\"result\":{\"capabilities\":{"
                 "\"textDocumentSync\":1,"
                 "\"hoverProvider\":true,"
                 "\"definitionProvider\":true,"
                 "\"completionProvider\":{\"triggerCharacters\":[\".\",\":\"]},"
                 "\"documentSymbolProvider\":true,"
                 "\"semanticTokensProvider\":{\"legend\":{"
                 "\"tokenTypes\":[\"type\",\"parameter\",\"variable\",\"property\","
                 "\"function\",\"method\",\"enumMember\",\"regexp\",\"operator\"],"
                 "\"tokenModifiers\":[\"declaration\",\"static\",\"readonly\","
                 "\"defaultLibrary\"]},"
                 "\"full\":true},"
                 "\"positionEncoding\":\"%s\"},"
                 "\"serverInfo\":{\"name\":\"oby\",\"version\":\"%s\"}}}",
                 (int)id_len, id, s->encoding, oby_version_str);
}

/* The document and byte offset a position request names. False when the
   document is not open or the params do not parse. */
static bool position_params(LspServer *s, JValue *params,
                            LspDocument **out_doc, size_t *out_offset) {
    JValue *td = jmem(params, "textDocument");
    const char *uri = jstr(jmem(td, "uri"));
    if (!uri) return false;
    LspDocument *doc = doc_find(s, uri);
    if (!doc) return false;

    long long line = 0, character = 0;
    JValue *pos = jmem(params, "position");
    jint(jmem(pos, "line"), &line);
    jint(jmem(pos, "character"), &character);
    if (line < 0 || line > 0x7FFFFFFFLL || character < 0 || character > 0x7FFFFFFFLL)
        return false;

    LspPosition where = { (int)line, (int)character };
    *out_doc = doc;
    *out_offset = lsp_offset_of(doc->source, doc->source_len, where, s->encoding);
    return true;
}

/* The target under the request's position, with the spec's nudge: clients put
   the position just left of the character being pointed at. */
static LspTarget target_at(LspDocument *doc, size_t offset) {
    LspTarget target = lsp_target_at(doc->fe.program, doc->source, doc->source_len, offset);
    if (!target.node && offset > 0)
        target = lsp_target_at(doc->fe.program, doc->source, doc->source_len, offset - 1);
    return target;
}

/* The parameters a function was declared with, when its declaration is at
   hand: `sym->decl` holds the declaring statement (`f = (...) -> ...`, a typed
   bind, a table member) or, for a generic template, the literal itself. NULL
   when there is nothing to read — an intrinsic, a function-typed value whose
   declaration does not spell parameters. */
static Array *decl_params(Symbol *sym) {
    ASTNode *decl = sym ? sym->decl : NULL;
    if (!decl) return NULL;
    switch (decl->kind) {
        case AST_ASSIGN:        decl = decl->as.assign.value; break;
        case AST_BIND:          decl = decl->as.bind.value; break;
        case AST_MEMBER_ASSIGN: decl = decl->as.member_assign.value; break;
        default: break;
    }
    if (!decl) return NULL;
    if (decl->kind == AST_FUNC_LITERAL) return decl->as.func.params;
    if (decl->kind == AST_EXTERN_DEF) return decl->as.extern_def.params;
    return NULL;
}

/* Bounded append; a signature too long for the buffer is simply cut. */
static void hover_append(char *buf, size_t cap, size_t *pos, const char *text) {
    if (*pos >= cap) return;
    int n = snprintf(buf + *pos, cap - *pos, "%s", text);
    if (n > 0) *pos += (size_t)n;
    if (*pos > cap) *pos = cap;
}

/* What the hover shows: a function as it was declared — parameter names
   included, `(int a) -> int` — and the resolved type for everything else. */
static void hover_text(Symbol *sym, Type *type, char *buf, size_t cap) {
    Array *params = type->kind == TYPE_FUNC ? decl_params(sym) : NULL;
    if (!params) {
        type_str(type, buf, cap);
        return;
    }
    size_t pos = 0;
    if (cap > 0) buf[0] = '\0';
    hover_append(buf, cap, &pos, "(");
    bool first = true;
    for (size_t i = 0; i < array_length(params); i++) {
        ASTNode *param = *(ASTNode **)array_get(params, i);
        /* The written type node, else the resolved one at the same index: a
           receiver sema added has a name but no written type. */
        ASTNode *written = param->as.param.type;
        Type *pt = written && written->type && written->type->kind != TYPE_UNKNOWN
                       ? written->type
                       : (i < type->param_count ? type->params[i] : NULL);
        /* A receiver — the parameter sema adds to a method, or one written as
           the bare type name (`(Vec b)` leaves it implicit) — is not passed
           by the callers, so the signature leaves it out. */
        if (sym && sym->is_method && i == 0) continue;
        if (!first) hover_append(buf, cap, &pos, ", ");
        first = false;
        char spelled[128];
        if (pt) {
            type_str(pt, spelled, sizeof spelled);
            hover_append(buf, cap, &pos, spelled);
        } else {
            hover_append(buf, cap, &pos, "?");
        }
        if (param->as.param.name) {
            hover_append(buf, cap, &pos, " ");
            hover_append(buf, cap, &pos, param->as.param.name);
        }
    }
    hover_append(buf, cap, &pos, ") -> ");

    char ret[128];
    if (type->ret) {
        type_str(type->ret, ret, sizeof ret);
        hover_append(buf, cap, &pos, ret);
    } else {
        hover_append(buf, cap, &pos, "?");
    }
}

static void handle_hover(LspServer *s, const char *id, size_t id_len,
                         JValue *params) {
    LspDocument *doc = NULL;
    size_t offset = 0;
    if (!position_params(s, params, &doc, &offset) || !doc->fe.program) {
        send_result(s, id, id_len, "null");
        return;
    }

    LspTarget target = target_at(doc, offset);
    Type *type = target.type ? target.type : (target.sym ? target.sym->type : NULL);
    if (!type || type->kind == TYPE_UNKNOWN) {
        send_result(s, id, id_len, "null");
        return;
    }

    char name[2048];
    hover_text(target.sym, type, name, sizeof name);

    JsonBuf b;
    json_buf_init(&b);
    json_buf_printf(&b, "{\"contents\":{\"kind\":\"markdown\",\"value\":\"```oby\\n");
    json_buf_escape(&b, name);
    json_buf_printf(&b, "\\n```\"}}");
    if (!b.oom) send_result(s, id, id_len, b.data);
    json_buf_free(&b);
}

/* The program unit whose source buffer holds `tok`, or NULL. A declaration in
   an import points into that file's buffer, not this document's. */
static ProgramUnit *unit_for_token(Frontend *fe, Token tok) {
    Array *units = fe->sema.programs;
    for (size_t i = 0; units && i < array_length(units); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(units, i);
        if (lsp_token_in_source(u->source, strlen(u->source), tok)) return u;
    }
    return NULL;
}

static void handle_definition(LspServer *s, const char *id, size_t id_len,
                              JValue *params) {
    LspDocument *doc = NULL;
    size_t offset = 0;
    if (!position_params(s, params, &doc, &offset) || !doc->fe.program) {
        send_result(s, id, id_len, "null");
        return;
    }

    Token tok;
    LspTarget target = target_at(doc, offset);
    if (!lsp_target_decl_token(&target, &tok)) {
        send_result(s, id, id_len, "null");
        return;
    }

    /* The declaration's file: this document, or an import it pulled in. The
       embedded prelude is not a file the client can open, so it is refused. */
    const char *source;
    size_t source_len;
    char uri[4096];
    if (lsp_token_in_source(doc->source, doc->source_len, tok)) {
        source = doc->source;
        source_len = doc->source_len;
        snprintf(uri, sizeof uri, "%s", doc->uri);
    } else {
        ProgramUnit *unit = unit_for_token(&doc->fe, tok);
        if (!unit || embed_lookup(unit->file)) {
            send_result(s, id, id_len, "null");
            return;
        }
        source = unit->source;
        source_len = strlen(unit->source);
        if (!uri_for_file(s, doc, unit->file, uri, sizeof uri)) {
            send_result(s, id, id_len, "null");
            return;
        }
    }

    size_t start = (size_t)(tok.start - source);
    size_t end = start + (tok.length > 0 ? tok.length : 1);
    if (end > source_len) end = source_len;
    LspPosition at = lsp_position_of(source, source_len, start, s->encoding);
    LspPosition to = lsp_position_of(source, source_len, end, s->encoding);

    JsonBuf b;
    json_buf_init(&b);
    json_buf_printf(&b, "{\"uri\":\"");
    json_buf_escape(&b, uri);
    json_buf_printf(&b,
                    "\",\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                    "\"end\":{\"line\":%d,\"character\":%d}}}",
                    at.line, at.character, to.line, to.character);
    if (!b.oom) send_result(s, id, id_len, b.data);
    json_buf_free(&b);
}

/* ------------------------------------------------------------------ */
/* Completion                                                         */
/* ------------------------------------------------------------------ */

/* CompletionItemKind values for the items the server mints. */
enum {
    ITEM_METHOD = 2,
    ITEM_FUNCTION = 3,
    ITEM_FIELD = 5,
    ITEM_VARIABLE = 6,
    ITEM_CLASS = 7,
    ITEM_KEYWORD = 14,
    ITEM_ENUM_MEMBER = 20,
    ITEM_CONSTANT = 21
};

typedef struct {
    const char *name;
    int kind;
} LspItem;

static int item_cmp(const void *a, const void *b) {
    const LspItem *x = (const LspItem *)a;
    const LspItem *y = (const LspItem *)b;
    return strcmp(x->name, y->name);
}

/* Add one candidate, keeping the first sighting of a name. */
static void item_add(Array *items, const char *name, int kind) {
    if (!name || !name[0] || name[0] == '@') return;
    for (size_t i = 0; i < array_length(items); i++) {
        LspItem *item = (LspItem *)array_get(items, i);
        if (strcmp(item->name, name) == 0) return;
    }
    LspItem item = { name, kind };
    array_push(items, &item);
}

static int value_item_kind(const Symbol *sym) {
    if (sym->kind == SYM_MEMBER)
        return sym->is_method ? ITEM_METHOD : ITEM_FIELD;
    return (sym->type && sym->type->kind == TYPE_FUNC) ? ITEM_FUNCTION : ITEM_VARIABLE;
}

/* A bare name's symbol: locals and parameters shadow the globals. */
static Symbol *resolve_name(Scope *global, const char *source, size_t source_len,
                            size_t offset, const char *name, ASTNode *program) {
    Symbol *found = NULL;
    Array *locals = array_new(sizeof(Symbol *));
    if (locals) {
        lsp_visible_bindings(program, source, source_len, offset, locals);
        for (size_t i = 0; i < array_length(locals); i++) {
            Symbol *sym = *(Symbol **)array_get(locals, i);
            if (sym && sym->name && strcmp(sym->name, name) == 0) { found = sym; break; }
        }
        array_free(locals);
    }
    if (!found) found = scope_lookup(global, name);
    return found;
}

/* The checked program to answer a completion against. When the document's own
   pass stopped at the parser, its program has no types; re-checking a copy
   with a sentinel identifier spliced in at the cursor (`if x {` stays broken,
   but `xs.` becomes `xs._`) recovers the types for everything before it.
   Returns true when `repaired` must be freed. */
static bool completion_program(LspServer *s, LspDocument *doc, size_t offset,
                               Frontend *repaired, const char **source,
                               size_t *source_len, ASTNode **program,
                               Scope **global) {
    /* A global scope means sema ran, so the document parses. */
    if (doc->fe.program && doc->fe.sema.global) {
        *source = doc->source;
        *source_len = doc->source_len;
        *program = doc->fe.program;
        *global = doc->fe.sema.global;
        return false;
    }

    size_t len = doc->source_len;
    char *patched = (char *)malloc(len + 2);
    if (patched) {
        memcpy(patched, doc->source, offset);
        patched[offset] = '_';
        memcpy(patched + offset + 1, doc->source + offset, len - offset + 1);

        frontend_init(repaired);
        repaired->natives = doc->fe.natives;
        diag_set_capture(&repaired->diag, true);
        repaired->read_source = doc_source_for;
        repaired->read_ctx = s;
        frontend_run(repaired, doc_label(doc), patched);

        *source = repaired->source ? repaired->source : doc->source;
        *source_len = repaired->source ? strlen(repaired->source) : 0;
        *program = repaired->program ? repaired->program : doc->fe.program;
        *global = repaired->program ? repaired->sema.global : doc->fe.sema.global;
        return repaired->program != NULL;
    }

    *source = doc->source;
    *source_len = doc->source_len;
    *program = doc->fe.program;
    *global = doc->fe.sema.global;
    return false;
}

static void handle_completion(LspServer *s, const char *id, size_t id_len,
                              JValue *params) {
    LspDocument *doc = NULL;
    size_t offset = 0;
    if (!position_params(s, params, &doc, &offset)) {
        send_result(s, id, id_len, "null");
        return;
    }

    Frontend repaired;
    const char *source = NULL;
    size_t source_len = 0;
    ASTNode *program = NULL;
    Scope *global = NULL;
    bool must_free = completion_program(s, doc, offset, &repaired, &source, &source_len,
                                        &program, &global);
    if (!program) {
        send_result(s, id, id_len, "null");
        if (must_free) frontend_free(&repaired);
        return;
    }

    LspCompletion c = lsp_completion_at(doc->source, doc->source_len, offset);
    Array *items = array_new(sizeof(LspItem));
    Type *access_owner = NULL;
    if (c.receiver_end > 0) {
        LspTarget context = lsp_target_at(program, source, source_len, c.receiver_end - 1);
        if (context.node) access_owner = context.node->sema.access_owner;
    }
    bool resolved = true;

    if (c.kind == LSP_COMPLETE_MEMBER) {
        /* The receiver's type: the AST node ending at the dot, or — when the
           text is too broken even for the repaired pass — a bare name
           resolved like any use. */
        Type *type = NULL;
        if (c.receiver_len && strcmp(c.receiver, "super") == 0 && access_owner)
            type = access_owner->super_type;
        if (!type && c.receiver_end > 0) {
            LspTarget t = lsp_target_at(program, source, source_len, c.receiver_end - 1);
            type = t.type ? t.type : (t.sym ? t.sym->type : NULL);
        }
        if ((!type || type->kind == TYPE_UNKNOWN) && c.receiver_len) {
            Symbol *sym = resolve_name(global, source, source_len, offset, c.receiver,
                                       program);
            if (sym) type = sym->type;
        }

        if (!type || type->kind == TYPE_UNKNOWN) {
            resolved = false;
        } else if (type->kind == TYPE_ARRAY) {
            item_add(items, "insert", ITEM_METHOD);
            item_add(items, "pop", ITEM_METHOD);
            item_add(items, "push", ITEM_METHOD);
            item_add(items, "remove", ITEM_METHOD);
        } else if (type->members) {
            for (size_t i = 0; i < array_length(type->members->symbols); i++) {
                Symbol *m = *(Symbol **)array_get(type->members->symbols, i);
                if (!m || !m->name || !symbol_accessible(m, access_owner)) continue;
                bool func = m->type && m->type->kind == TYPE_FUNC;
                if (!m->is_static)
                    item_add(items, m->name, func ? ITEM_METHOD : ITEM_FIELD);

            }
        }
    } else if (c.kind == LSP_COMPLETE_STATIC) {
        /* The receiver's symbol: the AST node ending before the `::`, which
           resolves a path through its segments (`Input::Key`), or — when the
           text is too broken even for the repaired pass — a bare name resolved
           like any use. */
        Symbol *sym = NULL;
        if (c.receiver_end > 0) {
            LspTarget t = lsp_target_at(program, source, source_len, c.receiver_end - 1);
            sym = t.sym;
        }
        if (!sym && c.receiver_len)
            sym = resolve_name(global, source, source_len, offset, c.receiver, program);
        if (!sym || sym->kind != SYM_TYPE || !sym->type || !sym->type->members) {
            resolved = false;
        } else {
            for (size_t i = 0; i < array_length(sym->type->members->symbols); i++) {
                Symbol *m = *(Symbol **)array_get(sym->type->members->symbols, i);
                if (!m || !m->name || !m->is_static || !symbol_accessible(m, access_owner)) continue;
                int kind = m->is_enum_item
                               ? ITEM_ENUM_MEMBER
                               : (m->kind == SYM_TYPE
                                      ? ITEM_CLASS
                                      : (m->type && m->type->kind == TYPE_FUNC ? ITEM_FUNCTION
                                                                               : ITEM_CONSTANT));
                item_add(items, m->name, kind);
            }
        }
    } else {
        static const char *const keywords[] = {
            "break", "case", "continue", "default", "else", "enum", "extern",
            "for", "if", "self", "super", "extends", "override", "null", "private", "struct", "ref", "return", "switch", "type",
            "use", "while"
        };
        for (size_t i = 0; i < sizeof keywords / sizeof keywords[0]; i++)
            item_add(items, keywords[i], ITEM_KEYWORD);

        Array *locals = array_new(sizeof(Symbol *));
        if (locals) {
            lsp_visible_bindings(program, source, source_len, offset, locals);
            for (size_t i = 0; i < array_length(locals); i++) {
                Symbol *sym = *(Symbol **)array_get(locals, i);
                if (sym && sym->name)
                    item_add(items, sym->name, value_item_kind(sym));
            }
            array_free(locals);
        }

        if (global) {
            for (size_t i = 0; i < array_length(global->symbols); i++) {
                Symbol *sym = *(Symbol **)array_get(global->symbols, i);
                if (!sym || !sym->name) continue;
                if (sym->kind == SYM_TYPE) item_add(items, sym->name, ITEM_CLASS);
                else if (sym->kind == SYM_FUNC) item_add(items, sym->name, ITEM_FUNCTION);
                else if (sym->kind == SYM_VALUE)
                    item_add(items, sym->name, value_item_kind(sym));
            }
        }
    }

    if (!resolved) {
        if (must_free) frontend_free(&repaired);
        array_free(items);
        send_result(s, id, id_len, "null");
        return;
    }

    /* Keep the prefix's candidates and sort for a stable list. */
    size_t kept = 0;
    LspItem *data = (LspItem *)array_data(items);
    for (size_t i = 0; i < array_length(items); i++) {
        if (strncmp(data[i].name, c.prefix, c.prefix_len) == 0) data[kept++] = data[i];
    }
    array_set_length(items, kept);
    if (kept > 0) qsort(data, kept, sizeof(LspItem), item_cmp);

    JsonBuf b;
    json_buf_init(&b);
    json_buf_printf(&b, "[");
    for (size_t i = 0; i < kept; i++) {
        json_buf_printf(&b, "%s{\"label\":\"", i ? "," : "");
        json_buf_escape(&b, data[i].name);
        json_buf_printf(&b, "\",\"kind\":%d}", data[i].kind);
    }
    json_buf_printf(&b, "]");
    if (!b.oom) send_result(s, id, id_len, b.data);
    json_buf_free(&b);
    array_free(items);
    if (must_free) frontend_free(&repaired);
}

/* ------------------------------------------------------------------ */
/* Document symbols                                                   */
/* ------------------------------------------------------------------ */

/* SymbolKind values — a different enum from the completion item kinds. */
enum {
    SYMBOL_CLASS = 5,
    SYMBOL_METHOD = 6,
    SYMBOL_FIELD = 8,
    SYMBOL_ENUM = 10,
    SYMBOL_FUNCTION = 12,
    SYMBOL_VARIABLE = 13,
    SYMBOL_ENUM_MEMBER = 22,
    SYMBOL_STRUCT = 23
};

/* The token's byte span inside the document; false when it is from elsewhere. */
static bool token_span(LspDocument *doc, Token tok, size_t *start, size_t *end) {
    if (!lsp_token_in_source(doc->source, doc->source_len, tok)) return false;
    *start = (size_t)(tok.start - doc->source);
    *end = *start + (tok.length > 0 ? tok.length : 1);
    if (*end > doc->source_len) *end = doc->source_len;
    return true;
}

static void emit_range(JsonBuf *b, LspServer *s, LspDocument *doc, bool have,
                       size_t start, size_t end) {
    if (!have) {
        start = 0;
        end = 0;
    }
    LspPosition a = lsp_position_of(doc->source, doc->source_len, start, s->encoding);
    LspPosition z = lsp_position_of(doc->source, doc->source_len, end, s->encoding);
    json_buf_printf(b,
                    "{\"start\":{\"line\":%d,\"character\":%d},"
                    "\"end\":{\"line\":%d,\"character\":%d}}",
                    a.line, a.character, z.line, z.character);
}

/* One outline entry. `children_json` is a prebuilt array for hierarchical
   clients; flat clients get the members as siblings with `containerName`. */
static void emit_symbol(JsonBuf *b, LspServer *s, LspDocument *doc, const char *name,
                        int kind, Token tok, const char *container,
                        const char *children_json, bool first) {
    size_t start = 0, end = 0;
    bool have = token_span(doc, tok, &start, &end);

    json_buf_printf(b, "%s{\"name\":\"", first ? "" : ",");
    json_buf_escape(b, name);
    json_buf_printf(b, "\",\"kind\":%d", kind);
    if (s->hierarchical_symbols) {
        json_buf_printf(b, ",\"range\":");
        emit_range(b, s, doc, have, start, end);
        json_buf_printf(b, ",\"selectionRange\":");
        emit_range(b, s, doc, have, start, end);
        if (children_json && children_json[0])
            json_buf_printf(b, ",\"children\":%s", children_json);
    } else {
        json_buf_printf(b, ",\"location\":{\"uri\":\"");
        json_buf_escape(b, doc->uri);
        json_buf_printf(b, "\",\"range\":");
        emit_range(b, s, doc, have, start, end);
        json_buf_printf(b, "}");
        if (container && container[0]) {
            json_buf_printf(b, ",\"containerName\":\"");
            json_buf_escape(b, container);
            json_buf_printf(b, "\"");
        }
    }
    json_buf_printf(b, "}");
}

/* The last name of a path node, or NULL. */
static const char *path_tail(ASTNode *path) {
    if (!path || path->kind != AST_PATH) return NULL;
    Array *parts = path->as.path.parts;
    if (array_length(parts) == 0) return NULL;
    PathSegment *seg = (PathSegment *)array_get(parts, array_length(parts) - 1);
    return seg->name;
}

/* The outline entry a top-level statement makes, or false when it names
   nothing. */
static bool decl_head(ASTNode *stmt, const char **name, int *kind) {
    if (!stmt) return false;
    if (stmt->kind == AST_TYPE_DEF || stmt->kind == AST_PACKED_DEF ||
        stmt->kind == AST_ENUM_DEF) {
        /* A type definition keeps no symbol on the statement (unlike binds),
           so the name comes from the type or from the target path. */
        ASTNode *target = stmt->kind == AST_TYPE_DEF     ? stmt->as.type_def.target
                          : stmt->kind == AST_PACKED_DEF ? stmt->as.packed_def.target
                                                         : stmt->as.enum_def.target;
        const char *n = (stmt->sym && stmt->sym->name) ? stmt->sym->name : NULL;
        if (!n && stmt->type) n = stmt->type->name;
        if (!n) n = path_tail(target);
        if (!n || !n[0]) return false;
        *name = n;
        *kind = stmt->kind == AST_TYPE_DEF     ? SYMBOL_CLASS
                : stmt->kind == AST_PACKED_DEF ? SYMBOL_STRUCT
                                               : SYMBOL_ENUM;
        return true;
    }
    if (stmt->kind == AST_BIND || stmt->kind == AST_ASSIGN) {
        if (!stmt->sym || !stmt->sym->name) return false;
        *name = stmt->sym->name;
        *kind = (stmt->sym->type && stmt->sym->type->kind == TYPE_FUNC)
                    ? SYMBOL_FUNCTION
                    : SYMBOL_VARIABLE;
        return true;
    }
    return false;
}

/* One member of a type body as an outline entry. */
static void emit_member(JsonBuf *b, LspServer *s, LspDocument *doc, ASTNode *field,
                        const char *container, bool *first) {
    if (!field) return;
    const char *name = NULL;
    int kind = SYMBOL_FIELD;
    Token tok = field->token;

    if (field->kind == AST_ASSIGN || field->kind == AST_BIND) {
        if (!field->sym || !field->sym->name) return;
        name = field->sym->name;
        kind = (field->sym->type && field->sym->type->kind == TYPE_FUNC)
                   ? SYMBOL_METHOD
                   : SYMBOL_FIELD;
    } else if (field->kind == AST_MEMBER_ASSIGN) {
        name = field->as.member_assign.member;
        if (field->as.member_assign.member_tok.start)
            tok = field->as.member_assign.member_tok;
        bool func = field->sym && field->sym->type &&
                    field->sym->type->kind == TYPE_FUNC;
        kind = func ? SYMBOL_METHOD : SYMBOL_FIELD;
    } else {
        return;
    }

    emit_symbol(b, s, doc, name, kind, tok, container, NULL, *first);
    *first = false;
}

/* A declaration's members, in source order. */
static void emit_children(JsonBuf *b, LspServer *s, LspDocument *doc, ASTNode *stmt,
                          const char *container, bool *first) {
    if (stmt->kind == AST_ENUM_DEF) {
        Array *items = stmt->as.enum_def.items;
        for (size_t i = 0; items && i < array_length(items); i++) {
            EnumItem *item = (EnumItem *)array_get(items, i);
            if (!item->name) continue;
            emit_symbol(b, s, doc, item->name, SYMBOL_ENUM_MEMBER, item->tok, container,
                        NULL, *first);
            *first = false;
        }
        return;
    }

    if (stmt->kind == AST_PACKED_DEF && stmt->as.packed_def.fields) {
        Array *fields = stmt->as.packed_def.fields;
        for (size_t i = 0; i < array_length(fields); i++) {
            ASTNode *field = *(ASTNode **)array_get(fields, i);
            emit_symbol(b, s, doc, field->as.param.name, SYMBOL_FIELD,
                        field->token, container, NULL, *first);
            *first = false;
        }
    }

    ASTNode *body = stmt->kind == AST_TYPE_DEF       ? stmt->as.type_def.body
                    : stmt->kind == AST_PACKED_DEF   ? stmt->as.packed_def.body
                                                     : NULL;
    if (!body || body->kind != AST_TABLE_LITERAL) return;
    Array *fields = body->as.table.fields;
    for (size_t i = 0; fields && i < array_length(fields); i++) {
        emit_member(b, s, doc, *(ASTNode **)array_get(fields, i), container, first);
    }
}

static void handle_document_symbols(LspServer *s, const char *id, size_t id_len,
                                    JValue *params) {
    JValue *td = jmem(params, "textDocument");
    const char *uri = jstr(jmem(td, "uri"));
    LspDocument *doc = uri ? doc_find(s, uri) : NULL;
    if (!doc || !doc->fe.program) {
        send_result(s, id, id_len, "null");
        return;
    }

    JsonBuf out;
    json_buf_init(&out);
    json_buf_printf(&out, "[");
    bool first = true;
    Array *stmts = doc->fe.program->as.program.stmts;
    for (size_t i = 0; stmts && i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        const char *name = NULL;
        int kind = 0;
        if (!decl_head(stmt, &name, &kind)) continue;

        if (s->hierarchical_symbols) {
            JsonBuf kids;
            json_buf_init(&kids);
            json_buf_printf(&kids, "[");
            bool kids_first = true;
            emit_children(&kids, s, doc, stmt, NULL, &kids_first);
            json_buf_printf(&kids, "]");
            emit_symbol(&out, s, doc, name, kind, stmt->token, NULL,
                        kids_first ? NULL : kids.data, first);
            json_buf_free(&kids);
        } else {
            emit_symbol(&out, s, doc, name, kind, stmt->token, NULL, NULL, first);
            emit_children(&out, s, doc, stmt, name, &first);
        }
        first = false;
    }
    json_buf_printf(&out, "]");

    if (!out.oom) send_result(s, id, id_len, out.data);
    json_buf_free(&out);
}

/* ------------------------------------------------------------------ */
/* Semantic tokens                                                    */
/* ------------------------------------------------------------------ */

/* Indices into the legend `handle_initialize` advertises: the wire carries
   them, so the order is the contract. */
enum {
    SEM_TYPE,
    SEM_PARAMETER,
    SEM_VARIABLE,
    SEM_PROPERTY,
    SEM_FUNCTION,
    SEM_METHOD,
    SEM_ENUM_MEMBER,
    SEM_REGEXP,
    SEM_OPERATOR
};

#define SEM_MOD_DECLARATION (1u << 0)
#define SEM_MOD_STATIC      (1u << 1)
#define SEM_MOD_DEFAULT_LIB (1u << 3)   /* bit 2, `readonly`, is unused so far */

typedef struct {
    size_t start;      /* byte offsets into the document */
    size_t end;
    int type;
    unsigned mods;
} SemToken;

typedef struct {
    LspDocument *doc;
    Array *tokens;     /* SemToken */
} SemPass;

/* Where `sym` was declared, when that is known: the same sources
   `lsp_target_decl_token` reads. */
static bool sem_decl_token(Symbol *sym, Token *out) {
    if (!sym) return false;
    if (sym->decl) { *out = sym->decl->token; return true; }
    if (sym->decl_tok.start) { *out = sym->decl_tok; return true; }
    if (sym->type && sym->type->decl_tok.start) { *out = sym->type->decl_tok; return true; }
    return false;
}

/* The token type a resolved symbol gets; -1 to leave the token to the
   grammar. */
static int sem_sym_type(Symbol *sym) {
    if (!sym) return -1;
    switch (sym->kind) {
        case SYM_TYPE:  return SEM_TYPE;
        case SYM_FUNC:  return SEM_FUNCTION;
        case SYM_VALUE: return SEM_VARIABLE;
        case SYM_MEMBER:
            if (sym->is_enum_item) return SEM_ENUM_MEMBER;
            return (sym->type && sym->type->kind == TYPE_FUNC) ? SEM_METHOD
                                                               : SEM_PROPERTY;
        default:        return -1;
    }
}

/* The modifiers a symbol reference earns: `static` from the syntax,
   `defaultLibrary` when its declaration is another buffer (the prelude, an
   import) or when it has no declaration token at all (a builtin like `int`)
   — the signal a grammar cannot produce. */
static unsigned sem_sym_mods(LspDocument *doc, Symbol *sym, bool is_static) {
    unsigned mods = is_static ? SEM_MOD_STATIC : 0;
    Token decl;
    if (!sem_decl_token(sym, &decl) ||
        !lsp_token_in_source(doc->source, doc->source_len, decl))
        mods |= SEM_MOD_DEFAULT_LIB;
    return mods;
}

/* True when this token is where the symbol was declared: a top-level
   assignment declares its target, and its syntax is a path like any other. */
static bool sem_is_declaration(Symbol *sym, Token tok) {
    Token decl;
    return sem_decl_token(sym, &decl) && decl.start == tok.start;
}

static void sem_add(SemPass *pass, Token tok, int type, unsigned mods) {
    size_t start = 0, end = 0;
    if (!token_span(pass->doc, tok, &start, &end)) return;   /* another file's */
    SemToken t;
    t.start = start;
    t.end = end;
    t.type = type;
    t.mods = mods;
    array_push(pass->tokens, &t);
}

/* One walk collects both declarations and references; the sort below puts
   them in document order and drops what overlaps. */
static void sem_visit(ASTNode *node, void *raw) {
    SemPass *pass = (SemPass *)raw;
    if (!node) return;
    if (node->kind == AST_CALL && node->token.kind == TOKEN_REGEX) {
        sem_add(pass, node->token, SEM_REGEXP, 0);
        return;
    }
    if (node->kind == AST_CALL && node->token.kind == TOKEN_REGEX_MATCH) {
        sem_add(pass, node->token, SEM_OPERATOR, 0);
        for (size_t i = 0; i < array_length(node->as.call.args); i++)
            sem_visit(*(ASTNode **)array_get(node->as.call.args, i), raw);
        return;
    }

    switch (node->kind) {
        case AST_BIND: {
            int type = (node->sym && node->sym->kind == SYM_FUNC) ? SEM_FUNCTION
                                                                  : SEM_VARIABLE;
            if (node->as.bind.name)
                sem_add(pass, node->token, type,
                        SEM_MOD_DECLARATION | sem_sym_mods(pass->doc, node->sym, false));
            break;
        }

        case AST_PARAM:
            /* A named parameter's token is the name; a receiver-type
               parameter has none, and its type reads as a reference. */
            if (node->as.param.name)
                sem_add(pass, node->token, node->sym && node->sym->kind == SYM_MEMBER
                    ? SEM_PROPERTY : SEM_PARAMETER, SEM_MOD_DECLARATION);
            break;

        case AST_TYPE_DEF:
        case AST_PACKED_DEF:
        case AST_ENUM_DEF:
        case AST_EXTERN_BLOCK:
            /* The defined type's own name: sema kept the declaration token, and
               `sem_add` refuses tokens from other buffers, so this one is the
               declaration and nothing else. */
            if (node->type && node->type->decl_tok.start)
                sem_add(pass, node->type->decl_tok, SEM_TYPE, SEM_MOD_DECLARATION);
            if (node->kind == AST_ENUM_DEF) {
                Array *items = node->as.enum_def.items;
                for (size_t i = 0; items && i < array_length(items); i++) {
                    EnumItem *item = (EnumItem *)array_get(items, i);
                    if (item->name)
                        sem_add(pass, item->tok, SEM_ENUM_MEMBER, SEM_MOD_DECLARATION);
                }
            }
            break;

        case AST_PATH: {
            Array *parts = node->as.path.parts;
            Array *syms = node->sema.syms;
            for (size_t i = 0; i < array_length(parts); i++) {
                PathSegment *seg = (PathSegment *)array_get(parts, i);
                Symbol *sym = (syms && i < array_length(syms))
                                  ? *(Symbol **)array_get(syms, i)
                                  : NULL;
                /* Sema sometimes records the symbol on the path itself
                   instead, and only the last segment can carry it. */
                if (!sym && i + 1 == array_length(parts)) sym = node->sym;
                int type = sem_sym_type(sym);
                if (type < 0) continue;
                unsigned mods = sem_sym_mods(pass->doc, sym, seg->is_static);
                if (sem_is_declaration(sym, seg->tok)) mods |= SEM_MOD_DECLARATION;
                sem_add(pass, seg->tok, type, mods);
            }
            break;
        }

        case AST_ASSIGN: {
            /* `name = value`: a write, and at the top level a declaration of a
               global (or of a table member inside a type body). The path it
               writes may carry no symbols of its own, so the statement's
               symbol and the target's name token are the way in. */
            ASTNode *target = node->as.assign.target;
            int type = sem_sym_type(node->sym);
            if (type < 0 || !target || target->kind != AST_PATH) break;
            Array *parts = target->as.path.parts;
            if (array_length(parts) != 1) break;   /* a member write is a MEMBER_ASSIGN */
            PathSegment *seg = (PathSegment *)array_get(parts, 0);
            unsigned mods = sem_sym_mods(pass->doc, node->sym, false);
            if (sem_is_declaration(node->sym, seg->tok)) mods |= SEM_MOD_DECLARATION;
            sem_add(pass, seg->tok, type, mods);
            break;
        }

        case AST_MEMBER_ACCESS:
        case AST_MEMBER_ASSIGN: {
            /* Member syntax keeps only the name, so it resolves through the
               owner type's members scope — as `resolve_hit` does. */
            bool access = node->kind == AST_MEMBER_ACCESS;
            const char *name = access ? node->as.member_access.member
                                      : node->as.member_assign.member;
            Token tok = access ? node->as.member_access.member_tok
                               : node->as.member_assign.member_tok;
            ASTNode *owner_node = access ? node->as.member_access.object
                                         : node->as.member_assign.target;
            bool is_static = access ? node->as.member_access.is_static
                                    : node->as.member_assign.is_static;
            Type *owner = owner_node ? owner_node->type : NULL;
            Symbol *sym = (owner && owner->members && name)
                              ? scope_lookup_local(owner->members, name)
                              : NULL;
            if (!sym) sym = node->sym;
            int type = sem_sym_type(sym);
            if (type < 0) break;
            unsigned mods = sem_sym_mods(pass->doc, sym, is_static);
            /* `::name = value` is the member's own declaration; a write through
               a target (`value::name = x`) is not. */
            if (sem_is_declaration(sym, tok) || (!access && !owner_node))
                mods |= SEM_MOD_DECLARATION;
            sem_add(pass, tok, type, mods);
            break;
        }

        default:
            break;
    }

    ast_for_each_child(node, raw, sem_visit);
}

/* Document order; at one start the declaration wins, so a definition's name
   keeps its `declaration` modifier and the reference for the same span is
   dropped as an overlap. */
static int sem_token_cmp(const void *a, const void *b) {
    const SemToken *x = (const SemToken *)a;
    const SemToken *y = (const SemToken *)b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    bool xd = (x->mods & SEM_MOD_DECLARATION) != 0;
    bool yd = (y->mods & SEM_MOD_DECLARATION) != 0;
    if (xd != yd) return xd ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    return 0;
}

static void handle_semantic_tokens(LspServer *s, const char *id, size_t id_len,
                                   JValue *params) {
    JValue *td = jmem(params, "textDocument");
    const char *uri = jstr(jmem(td, "uri"));
    LspDocument *doc = uri ? doc_find(s, uri) : NULL;
    if (!doc || !doc->fe.program) {
        send_result(s, id, id_len, "{\"data\":[]}");
        return;
    }

    Array *tokens = array_new(sizeof(SemToken));
    if (!tokens) {
        send_result(s, id, id_len, "{\"data\":[]}");
        return;
    }
    SemPass pass = { doc, tokens };
    sem_visit(doc->fe.program, &pass);
    if (array_length(tokens) > 1)
        qsort(array_data(tokens), array_length(tokens), sizeof(SemToken), sem_token_cmp);

    JsonBuf out;
    json_buf_init(&out);
    json_buf_printf(&out, "{\"data\":[");
    LspPosition prev = { 0, 0 };
    size_t covered = 0;
    bool first = true;
    for (size_t i = 0; i < array_length(tokens); i++) {
        SemToken *t = (SemToken *)array_get(tokens, i);
        if (t->start < covered) continue;      /* overlaps the token before it */
        LspPosition a = lsp_position_of(doc->source, doc->source_len, t->start, s->encoding);
        LspPosition z = lsp_position_of(doc->source, doc->source_len, t->end, s->encoding);
        if (z.line != a.line) continue;        /* identifiers do not span lines */
        int dline = a.line - prev.line;
        int dchar = dline ? a.character : a.character - prev.character;
        json_buf_printf(&out, "%s%d,%d,%d,%d,%u", first ? "" : ",", dline, dchar,
                        z.character - a.character, t->type, t->mods);
        first = false;
        prev = a;
        covered = t->end;
    }
    json_buf_printf(&out, "]}");
    array_destroy(tokens);

    if (!out.oom) send_result(s, id, id_len, out.data);
    json_buf_free(&out);
}

/* Handle one parsed message. Returns true when `exit` arrived. */
static bool handle_message(LspServer *s, JValue *msg) {
    JValue *method_value = jmem(msg, "method");
    const char *method = jstr(method_value);
    JValue *id_value = jmem(msg, "id");
    bool is_request = id_value != NULL;

    /* The id to echo; `jid` writes "null" when there is none, which only a
       parse error has. */
    JsonBuf id_buf;
    json_buf_init(&id_buf);
    jid(id_value, &id_buf);
    const char *id = id_buf.data;
    size_t id_len = id_buf.len;

    if (!method) {
        if (is_request) send_error(s, id, id_len, -32600, "a request needs a method");
        json_buf_free(&id_buf);
        return false;
    }

    /* Before `initialize`: requests are answered with ServerNotInitialized,
       notifications are dropped — except `exit`, which must always work. */
    if (!s->initialized &&
        strcmp(method, "initialize") != 0 && strcmp(method, "exit") != 0) {
        if (is_request) send_error(s, id, id_len, -32002, "server not initialized");
        json_buf_free(&id_buf);
        return false;
    }

    /* After `shutdown` the only useful message is `exit`. */
    if (s->shutdown_received && strcmp(method, "exit") != 0) {
        if (is_request) send_error(s, id, id_len, -32600, "server is shutting down");
        json_buf_free(&id_buf);
        return false;
    }

    bool quit = false;
    if (strcmp(method, "initialize") == 0) {
        if (is_request && !s->initialized)
            handle_initialize(s, id, id_len, jmem(msg, "params"));
        else if (is_request)
            send_error(s, id, id_len, -32600, "the server is already initialized");
    } else if (strcmp(method, "initialized") == 0) {
        /* a notification: nothing to do */
    } else if (strcmp(method, "shutdown") == 0) {
        if (is_request) {
            s->shutdown_received = true;
            send_result(s, id, id_len, "null");
        }
    } else if (strcmp(method, "exit") == 0) {
        quit = true;
    } else if (strcmp(method, "textDocument/didOpen") == 0) {
        doc_open(s, jmem(msg, "params"));
    } else if (strcmp(method, "textDocument/didChange") == 0) {
        doc_change(s, jmem(msg, "params"));
    } else if (strcmp(method, "textDocument/didClose") == 0) {
        doc_close(s, jmem(msg, "params"));
    } else if (strcmp(method, "workspace/didChangeWatchedFiles") == 0) {
        /* Manifest changes may add/remove packages, or repair invalid metadata.
           Re-read metadata for every open document; never load native code. */
        for (LspDocument *doc = s->docs; doc; doc = doc->next) {
            doc_check(s, doc, doc->source ? doc->source : "");
            report_diagnostics(s, doc, false);
        }
    } else if (strcmp(method, "textDocument/hover") == 0) {
        if (is_request) handle_hover(s, id, id_len, jmem(msg, "params"));
    } else if (strcmp(method, "textDocument/definition") == 0) {
        if (is_request) handle_definition(s, id, id_len, jmem(msg, "params"));
    } else if (strcmp(method, "textDocument/completion") == 0) {
        if (is_request) handle_completion(s, id, id_len, jmem(msg, "params"));
    } else if (strcmp(method, "textDocument/documentSymbol") == 0) {
        if (is_request) handle_document_symbols(s, id, id_len, jmem(msg, "params"));
    } else if (strcmp(method, "textDocument/semanticTokens/full") == 0) {
        if (is_request) handle_semantic_tokens(s, id, id_len, jmem(msg, "params"));
    } else if (is_request) {
        /* `$/`-prefixed requests included, the spec insists. */
        char note[256];
        snprintf(note, sizeof note, "unknown method '%s'", method);
        send_error(s, id, id_len, -32601, note);
    }

    json_buf_free(&id_buf);
    return quit;
}

/* ------------------------------------------------------------------ */
/* The loop                                                           */
/* ------------------------------------------------------------------ */

int lsp_server_run_project(FILE *in, FILE *out, const char *project) {
    LspServer srv;
    memset(&srv, 0, sizeof srv);
    srv.in = in;
    srv.out = out;
    srv.encoding = "utf-16";
    srv.project_override = project;

    bool quit = false;
    while (!quit) {
        size_t len = 0;
        char *body = frame_read(in, &len);
        if (!body) break;   /* the client went away, or the frame was broken */

        char note[256];
        JValue *msg = jparse(body, len, note, sizeof note);

        if (!msg) {
            send_error(&srv, NULL, 0, -32700, note);
        } else if (!json_value_as_object(msg)) {
            send_error(&srv, NULL, 0, -32600, "a JSON-RPC message must be an object");
        } else {
            quit = handle_message(&srv, msg);
        }

        free(msg);   /* the whole parsed message, one allocation */
        free(body);
    }

    LspDocument *doc = srv.docs;
    while (doc) {
        LspDocument *next = doc->next;
        doc_free(doc);
        doc = next;
    }
    return srv.shutdown_received ? 0 : 1;
}

int lsp_server_run(FILE *in, FILE *out) { return lsp_server_run_project(in, out, NULL); }
