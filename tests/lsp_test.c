#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/array.h"
#include "core/embed.h"
#include "core/version.h"
#include "lsp/wire.h"
#include "lsp/query.h"
#include "lsp/server.h"
#include "lsp/uri.h"

/* The server is driven in-process: client frames into a temp file, server
   frames out of a temp file, compared byte for byte. Nothing here spawns a
   process or touches the network. */

static int failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* ---- a scripted client session ---- */

typedef struct {
    char *data;
    size_t len, cap;
} Session;

static void session_add(Session *s, const char *json) {
    char header[64];
    int n = snprintf(header, sizeof header, "Content-Length: %zu\r\n\r\n", strlen(json));
    size_t need = (size_t)n + strlen(json);
    if (s->len + need + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 1024;
        while (cap < s->len + need + 1) cap *= 2;
        char *grown = (char *)realloc(s->data, cap);
        if (!grown) {
            printf("FAIL: out of memory\n");
            exit(1);
        }
        s->data = grown;
        s->cap = cap;
    }
    memcpy(s->data + s->len, header, (size_t)n);
    s->len += (size_t)n;
    memcpy(s->data + s->len, json, strlen(json));
    s->len += strlen(json);
}

/* Replay `s`; the frames the server wrote come back in `*out` (char*). */
static int run_session(const Session *s, Array **out) {
    FILE *in = tmpfile();
    FILE *outf = tmpfile();
    if (!in || !outf) {
        printf("FAIL: cannot create temp files\n");
        exit(1);
    }
    if (s->len > 0) fwrite(s->data, 1, s->len, in);
    rewind(in);

    int status = lsp_server_run(in, outf);

    rewind(outf);
    Array *frames = array_new(sizeof(char *));
    for (;;) {
        char *body = frame_read(outf, NULL);
        if (!body) break;
        array_push(frames, &body);
    }
    fclose(in);
    fclose(outf);
    *out = frames;
    return status;
}

static const char *frame_at(Array *frames, size_t i) {
    char **slot = (char **)array_get(frames, i);
    return slot ? *slot : NULL;
}

static void free_frames(Array *frames) {
    for (size_t i = 0; i < array_length(frames); i++)
        free(*(char **)array_get(frames, i));
    array_free(frames);
}

static void expect_frame(Array *frames, size_t i, const char *expected, const char *what) {
    const char *got = frame_at(frames, i);
    if (!got || strcmp(got, expected) != 0) {
        printf("FAIL: %s\n  expected: %s\n  got:      %s\n",
               what, expected, got ? got : "(no frame)");
        failures++;
    }
}

static void expect_contains(Array *frames, size_t i, const char *needle, const char *what) {
    const char *got = frame_at(frames, i);
    if (!got || !strstr(got, needle)) {
        printf("FAIL: %s (missing '%s')\n  got: %s\n",
               what, needle, got ? got : "(no frame)");
        failures++;
    }
}

/* Some frame (any position) contains `needle`. Used where the order of
   published diagnostics is not the point. */
static void expect_any_frame(Array *frames, const char *needle, const char *what) {
    for (size_t i = 0; i < array_length(frames); i++) {
        const char *got = frame_at(frames, i);
        if (got && strstr(got, needle)) return;
    }
    printf("FAIL: %s (no frame contains '%s')\n", what, needle);
    failures++;
}

/* Write `text` to `path`; the parent directory must exist. */
static void write_file_at(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("FAIL: cannot write %s\n", path);
        failures++;
        return;
    }
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

/* ---- semantic tokens: one document, decoded back into spans ---- */

typedef struct {
    int line, character, length, type, mods;
} SemSpan;

/* The legend's order, as `initialize` advertises it. */
enum { SEM_TYPE, SEM_PARAMETER, SEM_VARIABLE, SEM_PROPERTY,
       SEM_FUNCTION, SEM_METHOD, SEM_ENUM_MEMBER, SEM_REGEXP, SEM_OPERATOR };
#define SEM_DECLARATION (1u << 0)
#define SEM_STATIC      (1u << 1)
#define SEM_DEFAULT_LIB (1u << 3)

/* Append `text` as a JSON string body: these documents are written inline, and
   a real newline inside a JSON string is not JSON. */
static void json_escape_into(char *out, size_t cap, const char *text) {
    size_t n = 0;
    for (; *text && n + 7 < cap; text++) {
        unsigned char c = (unsigned char)*text;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == '\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c == '\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else out[n++] = (char)c;
    }
    out[n] = '\0';
}

/* Decode a semanticTokens `data` array: the wire carries deltas, so run them
   back into absolute positions. Returns the token count. */
static size_t decode_tokens(const char *json, SemSpan *out, size_t cap) {
    const char *at = strstr(json, "\"data\":[");
    if (!at) return 0;
    at = strchr(at, '[');
    if (!at) return 0;
    at++;

    size_t n = 0;
    int line = 0, character = 0;
    while (n < cap) {
        while (*at == ' ' || *at == ',') at++;
        if (*at == ']' || !*at) break;
        int dl = 0, dc = 0, len = 0, type = 0, mods = 0, used = 0;
        if (sscanf(at, "%d,%d,%d,%d,%d%n", &dl, &dc, &len, &type, &mods, &used) != 5)
            break;
        line += dl;
        character = dl ? dc : character + dc;
        out[n].line = line;
        out[n].character = character;
        out[n].length = len;
        out[n].type = type;
        out[n].mods = mods;
        n++;
        at += used;
    }
    return n;
}

/* The text a decoded token covers (the documents here are ASCII, so a utf-16
   column is a byte offset). */
static void span_text(const char *doc, const SemSpan *t, char *out, size_t cap) {
    int line = 0;
    const char *at = doc;
    while (*at && line < t->line) {
        if (*at == '\n') line++;
        at++;
    }
    snprintf(out, cap, "%.*s", t->length, at + t->character);
}

int main(void) {
    const char *init_request =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"capabilities\":{}}}";
    char init_expected[640];
    snprintf(init_expected, sizeof init_expected,
             "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"capabilities\":{"
             "\"textDocumentSync\":1,\"hoverProvider\":true,\"definitionProvider\":true,"
             "\"completionProvider\":{\"triggerCharacters\":[\".\",\":\"]},"
             "\"documentSymbolProvider\":true,"
             "\"semanticTokensProvider\":{\"legend\":{"
             "\"tokenTypes\":[\"type\",\"parameter\",\"variable\",\"property\","
             "\"function\",\"method\",\"enumMember\",\"regexp\",\"operator\"],"
             "\"tokenModifiers\":[\"declaration\",\"static\",\"readonly\","
             "\"defaultLibrary\"]},\"full\":true},"
             "\"positionEncoding\":\"utf-16\"},"
             "\"serverInfo\":{\"name\":\"oby\",\"version\":\"%s\"}}}",
             oby_version_str);
    const char *publish_clean =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
        "\"params\":{\"uri\":\"file:///tmp/t.oby\",\"diagnostics\":[]}}";

    /* ---- the full handshake: documents sync silently, shutdown answers ---- */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/t.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"x:= 1\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/t.oby\",\"version\":2},\"contentChanges\":[{\"text\":\"x:= 2\\n\"}]}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didClose\",\"params\":"
                        "{\"textDocument\":{\"uri\":\"file:///tmp/t.oby\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/hover\",\"params\":{}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "exit after shutdown is status 0");
        check(array_length(frames) == 6, "open, change and close each publish once");
        expect_frame(frames, 0, init_expected, "the initialize response");
        expect_frame(frames, 1, publish_clean, "opening publishes the clean list");
        expect_frame(frames, 2, publish_clean, "a change publishes again");
        expect_frame(frames, 3, publish_clean, "closing clears them");
        expect_frame(frames, 4, "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":null}",
                     "shutdown responds null");
        expect_frame(frames, 5,
                     "{\"jsonrpc\":\"2.0\",\"id\":3,\"error\":{\"code\":-32600,"
                     "\"message\":\"server is shutting down\"}}",
                     "requests after shutdown are refused");
        free_frames(frames);
        free(s.data);
    }

    /* ---- diagnostics: an error appears, a fix clears it ---- */
    {
        Session s = {0};
        const char *publish_clear =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/bad.oby\",\"diagnostics\":[]}}";
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/bad.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"x:= nope\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/bad.oby\",\"version\":2},\"contentChanges\":[{\"text\":\"x:= 1\\n\"}]}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didClose\",\"params\":"
                        "{\"textDocument\":{\"uri\":\"file:///tmp/bad.oby\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the diagnostics session shuts down cleanly");
        check(array_length(frames) == 5, "diagnostics are published per change");
        expect_frame(frames, 0, init_expected, "the initialize response");
        expect_contains(frames, 1, "\"uri\":\"file:///tmp/bad.oby\"",
                        "the diagnostics name the document");
        expect_contains(frames, 1, "\"range\":{\"start\":{\"line\":0,\"character\":4},"
                                   "\"end\":{\"line\":0,\"character\":8}}",
                        "the range covers the token");
        expect_contains(frames, 1, "\"severity\":1", "the severity is error");
        expect_contains(frames, 1, "\"source\":\"oby\"", "the source is oby");
        expect_contains(frames, 1, "unknown name 'nope'", "the message survives");
        expect_frame(frames, 2, publish_clear, "a fix clears the diagnostics");
        expect_frame(frames, 3, publish_clear, "closing clears them too");
        free_frames(frames);
        free(s.data);
    }

    /* ---- unsaved imports: an open import is read as it is edited, and a
       change to it re-checks the documents that read it ---- */
    {
        write_file_at("/tmp/oby_lsp_dep.oby", "d:= nope\n");

        const char *dep_clean =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/oby_lsp_dep.oby\",\"diagnostics\":[]}}";
        const char *main_clean =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/oby_lsp_main.oby\",\"diagnostics\":[]}}";
        const char *brand_clean =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/oby_lsp_brand.oby\",\"diagnostics\":[]}}";
        const char *user_clean =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/oby_lsp_user.oby\",\"diagnostics\":[]}}";

        Session s = {0};
        session_add(&s, init_request);
        /* The importer's text is the buffer's; `oby_lsp_dep.oby` is on disk
           (with an error) and not open, so its diagnostics come with the
           importer's check. */
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":"
                        "{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_main.oby\","
                        "\"languageId\":\"oby\",\"version\":1,"
                        "\"text\":\"use \\\"oby_lsp_dep.oby\\\"\\n\"}}}");
        /* Opening the import with a fix: its own check is clean, and the
           importer is re-checked against the buffer. */
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_dep.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"d:= 1\\n\"}}}");
        /* Breaking it again: the import's own diagnostics return, and the
           importer is re-checked without wiping them (it is open). */
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_dep.oby\",\"version\":2},\"contentChanges\":[{\"text\":\"d:= nope\\n\"}]}}");
        /* An import that is open but not on disk at all resolves. */
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_brand.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"n:= 1\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":"
                        "{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_user.oby\","
                        "\"languageId\":\"oby\",\"version\":1,"
                        "\"text\":\"use \\\"oby_lsp_brand.oby\\\"\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the unsaved-import session shuts down cleanly");
        /* A check publishes its units in load order — imports first — so the
           importer's own frame follows the import's. */
        check(array_length(frames) == 10, "one frame per check plus the handshake");
        expect_contains(frames, 1, "file:///tmp/oby_lsp_dep.oby",
                        "the import's error is published with its URI");
        expect_contains(frames, 1, "unknown name 'nope'", "the import's error is reported");
        expect_frame(frames, 2, main_clean, "the importer itself is clean");
        expect_frame(frames, 3, dep_clean, "the opened import publishes its own clean list");
        expect_frame(frames, 4, main_clean, "the importer is re-checked against the buffer");
        expect_contains(frames, 5, "unknown name 'nope'",
                        "breaking the import republishes its error");
        expect_frame(frames, 6, main_clean,
                     "the importer is re-checked, and the open import is not wiped");
        expect_frame(frames, 7, brand_clean, "an open, never-saved file is a clean document");
        expect_frame(frames, 8, user_clean, "an import that only exists as a buffer resolves");
        expect_frame(frames, 9, "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":null}",
                     "shutdown responds null");
        remove("/tmp/oby_lsp_dep.oby");
        free_frames(frames);
        free(s.data);
    }

    /* ---- hover and definition through a real session ---- */
    {
        Session s = {0};
        const char *publish_clean_h =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/h.oby\",\"diagnostics\":[]}}";
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"f:= (int a) -> int {\\n\\treturn a\\n}\\nx:= f(1)\\nVec:= type {\\n\\tv:= 0\\n\\tdist:= (Vec b, int n) -> int { return 0 }\\n\\t::new:= () -> Vec { return {} }\\n}\\ny:= Vec()\\nz:= y.dist(y, 1)\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/hover\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":1,\"character\":8}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/hover\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":0,\"character\":1}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/definition\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":1,\"character\":8}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"textDocument/hover\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":3,\"character\":4}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"textDocument/definition\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":3,\"character\":4}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"textDocument/hover\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":10,\"character\":7}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"textDocument/hover\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"},"
                        "\"position\":{\"line\":2,\"character\":0}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the hover session shuts down cleanly");
        check(array_length(frames) == 10, "one frame per request");
        expect_frame(frames, 0, init_expected, "the initialize response names the providers");
        expect_frame(frames, 1, publish_clean_h, "the opened document is clean");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"contents\":{"
                     "\"kind\":\"markdown\",\"value\":\"```oby\\nint\\n```\"}}}",
                     "hover shows a parameter's type");
        expect_frame(frames, 3,
                     "{\"jsonrpc\":\"2.0\",\"id\":6,\"result\":{\"contents\":{"
                     "\"kind\":\"markdown\",\"value\":\"```oby\\n(int a) -> int\\n```\"}}}",
                     "hover at the declaration names its parameters too");
        expect_frame(frames, 4,
                     "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":"
                     "{\"uri\":\"file:///tmp/h.oby\",\"range\":{"
                     "\"start\":{\"line\":0,\"character\":9},"
                     "\"end\":{\"line\":0,\"character\":10}}}}",
                     "definition jumps to the parameter");
        expect_frame(frames, 5,
                     "{\"jsonrpc\":\"2.0\",\"id\":8,\"result\":{\"contents\":{"
                     "\"kind\":\"markdown\",\"value\":\"```oby\\n(int a) -> int\\n```\"}}}",
                     "hover shows a signature, its parameters named");
        expect_frame(frames, 6,
                     "{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":"
                     "{\"uri\":\"file:///tmp/h.oby\",\"range\":{"
                     "\"start\":{\"line\":0,\"character\":0},"
                     "\"end\":{\"line\":0,\"character\":1}}}}",
                     "definition jumps to the declaration");
        expect_frame(frames, 7,
                     "{\"jsonrpc\":\"2.0\",\"id\":10,\"result\":{\"contents\":{"
                     "\"kind\":\"markdown\",\"value\":\"```oby\\n(Vec b, int n) -> int\\n```\"}}}",
                     "hover shows a method's signature, receiver left out");
        expect_frame(frames, 8, "{\"jsonrpc\":\"2.0\",\"id\":11,\"result\":null}",
                     "hover over punctuation is null");
        expect_frame(frames, 9, "{\"jsonrpc\":\"2.0\",\"id\":12,\"result\":null}",
                     "shutdown responds null");
        free_frames(frames);
        free(s.data);
    }

    /* ---- completion: a bare name ---- */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"alpha:= 1\\nbeta:= 2\\nal\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c.oby\"},"
                        "\"position\":{\"line\":2,\"character\":2}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the completion session shuts down cleanly");
        check(array_length(frames) == 4, "one frame per request");
        expect_contains(frames, 1, "unknown name 'al'", "the incomplete name is diagnosed");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":[{\"label\":\"alpha\",\"kind\":6}]}",
                     "the prefix filters the candidates");
        free_frames(frames);
        free(s.data);
    }

    /* ---- completion: after `::` (a qualified enum's items) ---- */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c3.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Pad:= type {\\n\\theld:= 0\\n}\\nPad::Mode:= enum { UP = 0, DOWN = 1 }\\nk:= Pad::Mode::\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c3.oby\"},"
                        "\"position\":{\"line\":4,\"character\":15}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the static completion session shuts down cleanly");
        check(array_length(frames) == 4, "one frame per request");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":["
                     "{\"label\":\"DOWN\",\"kind\":20},"
                     "{\"label\":\"UP\",\"kind\":20}]}",
                     "a qualified enum's items complete after `::`");
        free_frames(frames);
        free(s.data);
    }

    /* ---- completion: after a `.` (the receiver is an array) ---- */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c2.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"xs:= [1, 2]\\nxs.\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c2.oby\"},"
                        "\"position\":{\"line\":1,\"character\":3}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the member session shuts down cleanly");
        check(array_length(frames) == 4, "one frame per request");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":["
                     "{\"label\":\"insert\",\"kind\":2},"
                     "{\"label\":\"pop\",\"kind\":2},"
                     "{\"label\":\"push\",\"kind\":2},"
                     "{\"label\":\"remove\",\"kind\":2}]}",
                     "an array receiver offers the intrinsics");
        free_frames(frames);
        free(s.data);
    }

    /* ---- completion: after `::` (an enum's constants) ---- */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c3.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Color:= enum {\\n\\tRED = 1\\n\\tGREEN = 2\\n}\\nColor::\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/c3.oby\"},"
                        "\"position\":{\"line\":4,\"character\":7}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the static session shuts down cleanly");
        check(array_length(frames) == 4, "one frame per request");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":["
                     "{\"label\":\"GREEN\",\"kind\":20},"
                     "{\"label\":\"RED\",\"kind\":20}]}",
                     "an enum's constants are its statics");
        free_frames(frames);
        free(s.data);
    }

    /* ---- document symbols: the flat shape ---- */
    {
        Session s = {0};
        const char *publish_clean_s =
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
            "\"params\":{\"uri\":\"file:///tmp/s.oby\",\"diagnostics\":[]}}";
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/s.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"f:= (int a) -> int {\\n\\treturn a\\n}\\ny:= 1\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/documentSymbol\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/s.oby\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the outline session shuts down cleanly");
        check(array_length(frames) == 4, "one frame per request");
        expect_frame(frames, 1, publish_clean_s, "the outline document is clean");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":["
                     "{\"name\":\"f\",\"kind\":12,\"location\":{\"uri\":\"file:///tmp/s.oby\","
                     "\"range\":{\"start\":{\"line\":0,\"character\":0},"
                     "\"end\":{\"line\":0,\"character\":1}}}},"
                     "{\"name\":\"y\",\"kind\":13,\"location\":{\"uri\":\"file:///tmp/s.oby\","
                     "\"range\":{\"start\":{\"line\":3,\"character\":0},"
                     "\"end\":{\"line\":3,\"character\":1}}}}]}",
                     "a flat outline without the hierarchy capability");
        free_frames(frames);
        free(s.data);
    }

    /* ---- document symbols: the hierarchical shape, with members ---- */
    {
        Session s = {0};
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":"
                        "{\"capabilities\":{\"textDocument\":{\"documentSymbol\":"
                        "{\"hierarchicalDocumentSymbolSupport\":true}}}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Point:= type {\\n\\tx:= 0\\n\\t::count:= 3\\n\\tget:= () -> int { return self.x }\\n}\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/documentSymbol\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/h.oby\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the hierarchical session shuts down cleanly");
        check(array_length(frames) == 4, "one frame per request");
        const char *body = frame_at(frames, 2);
        check(body && strstr(body, "\"name\":\"Point\",\"kind\":5") != NULL,
              "the type is a class");
        check(body && strstr(body, "\"children\":[{\"name\":\"x\",\"kind\":8") != NULL,
              "the fields are children");
        check(body && strstr(body, "{\"name\":\"count\",\"kind\":8") != NULL,
              "a static member is listed");
        check(body && strstr(body, "{\"name\":\"get\",\"kind\":6") != NULL,
              "a method is a method");
        check(body && strstr(body, "\"selectionRange\":{\"start\":{\"line\":3,\"character\":1},"
                                   "\"end\":{\"line\":3,\"character\":4}}") != NULL,
              "the method's selection covers its name");
        free_frames(frames);
        free(s.data);
    }

    /* ---- position encoding negotiation ---- */
    {
        Session s = {0};
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":"
                        "{\"capabilities\":{\"general\":{\"positionEncodings\":[\"utf-8\",\"utf-16\"]}}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        run_session(&s, &frames);
        expect_contains(frames, 0, "\"positionEncoding\":\"utf-8\"",
                        "utf-8 is chosen when the client offers it");
        free_frames(frames);
        free(s.data);
    }
    {
        Session s = {0};
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":"
                        "{\"capabilities\":{\"general\":{\"positionEncodings\":[\"utf-32\"]}}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        run_session(&s, &frames);
        expect_contains(frames, 0, "\"positionEncoding\":\"utf-16\"",
                        "an unsupported offer falls back to utf-16");
        free_frames(frames);
        free(s.data);
    }

    /* ---- before initialize: requests refused, notifications dropped ---- */
    {
        Session s = {0};
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":"
                        "{\"textDocument\":{}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/hover\",\"params\":{}}");
        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 1, "a session that never shuts down exits 1");
        check(array_length(frames) == 1, "the pre-initialize notification is dropped");
        expect_frame(frames, 0,
                     "{\"jsonrpc\":\"2.0\",\"id\":7,\"error\":{\"code\":-32002,"
                     "\"message\":\"server not initialized\"}}",
                     "a pre-initialize request is refused");
        free_frames(frames);
        free(s.data);
    }

    /* ---- unknown methods and `$`-prefixed ones ---- */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"foo/bar\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"$/setTrace\",\"params\":{\"value\":\"off\"}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":\"a\\\"b\",\"method\":\"foo/bar\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"$/setTrace\",\"params\":{\"value\":\"off\"}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"my/note\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "unknown methods do not disturb the session");
        check(array_length(frames) == 5, "unknown notifications are dropped");
        expect_frame(frames, 1,
                     "{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{\"code\":-32601,"
                     "\"message\":\"unknown method 'foo/bar'\"}}",
                     "an unknown request is MethodNotFound");
        expect_frame(frames, 2,
                     "{\"jsonrpc\":\"2.0\",\"id\":6,\"error\":{\"code\":-32601,"
                     "\"message\":\"unknown method '$/setTrace'\"}}",
                     "a `$/` request is MethodNotFound too");
        expect_frame(frames, 3,
                     "{\"jsonrpc\":\"2.0\",\"id\":\"a\\\"b\",\"error\":{\"code\":-32601,"
                     "\"message\":\"unknown method 'foo/bar'\"}}",
                     "a string id echoes back");
        free_frames(frames);
        free(s.data);
    }

    /* ---- a malformed frame is answered, and the session survives ---- */
    {
        Session s = {0};
        session_add(&s, "{\"jsonrpc\": \"2.0\", oops}");
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the session survives a malformed frame");
        check(array_length(frames) == 3, "the parse error is answered");
        expect_contains(frames, 0, "\"id\":null", "a parse error has a null id");
        expect_contains(frames, 0, "\"code\":-32700", "a parse error is -32700");
        expect_contains(frames, 0, "at byte ", "the parse error names the byte");
        expect_contains(frames, 0, "(line 1, column ", "the parse error names the place");
        expect_frame(frames, 1, init_expected, "initialize still works afterwards");
        free_frames(frames);
        free(s.data);
    }

    /* ---- exit without shutdown ---- */
    {
        Session s = {0};
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 1, "exit without shutdown is status 1");
        check(array_length(frames) == 0, "a bare exit writes nothing");
        free_frames(frames);
        free(s.data);
    }

    /* ---- the escaping and URI layers underneath ---- */
    {
        char escaped[64];
        json_escape(escaped, sizeof escaped, "a\"b\\c\nd");
        check(strcmp(escaped, "a\\\"b\\\\c\\nd") == 0, "escaping round-trips");

        char path[256];
        check(uri_to_path("file:///tmp/a%20b.oby", path, sizeof path) &&
              strcmp(path, "/tmp/a b.oby") == 0, "a %20 URI decodes");
        check(!uri_to_path("http://x/y", path, sizeof path), "a non-file URI is refused");
        check(path_to_uri("/tmp/a b.oby", path, sizeof path) &&
              strcmp(path, "file:///tmp/a%20b.oby") == 0, "a path becomes a URI");
    }

    /* ---- position conversion, both encodings ---- */
    {
        /* A 2-byte, 1-unit character: byte and unit columns diverge after it
           (`s = "ß"`, with the offset just past the ß). */
        const char *src = "s:= \"\303\237\"\n";
        size_t len = strlen(src);
        LspPosition p = lsp_position_of(src, len, 7, "utf-8");
        check(p.line == 0 && p.character == 7, "utf-8 counts bytes");
        p = lsp_position_of(src, len, 7, "utf-16");
        check(p.line == 0 && p.character == 6, "utf-16 counts code units");
        check(lsp_offset_of(src, len, p, "utf-16") == 7, "a utf-16 position converts back");
        p = lsp_position_of(src, len, len, "utf-8");
        check(p.line == 1 && p.character == 0, "the text's end is the next line");

        /* An emoji is one code point, four bytes, two UTF-16 units. */
        const char *emoji = "\xf0\x9f\x98\x80";
        size_t elen = strlen(emoji);
        p = lsp_position_of(emoji, elen, elen, "utf-16");
        check(p.line == 0 && p.character == 2, "an emoji is two utf-16 units");
        p = lsp_position_of(emoji, elen, elen, "utf-8");
        check(p.line == 0 && p.character == 4, "an emoji is four bytes");
        LspPosition pair = { 0, 2 };
        check(lsp_offset_of(emoji, elen, pair, "utf-16") == 4,
              "an emoji position converts back");
        LspPosition inside = { 0, 1 };
        check(lsp_offset_of(emoji, elen, inside, "utf-16") == 0,
              "a position inside a pair rounds down");

        /* A character past the line's content clamps to its end. */
        const char *short_line = "ab\n";
        size_t slen = strlen(short_line);
        p = lsp_position_of(short_line, slen, 2, "utf-8");
        check(p.line == 0 && p.character == 2, "a newline clamps to the line's end");
        LspPosition far = { 0, 9 };
        check(lsp_offset_of(short_line, slen, far, "utf-8") == 2,
              "an over-long character clamps");
        check(lsp_line_start(short_line, slen, 1) == 3, "line starts are found");
    }

    /* ---- the same-file test for tokens ---- */
    {
        const char *text = "abc";
        const char *other = "zzz";
        Token inside = {0};
        inside.start = text + 1;
        inside.length = 1;
        Token outside = {0};
        outside.start = other;
        outside.length = 1;
        check(lsp_token_in_source(text, 3, inside), "a token inside the source");
        check(!lsp_token_in_source(text, 3, outside),
              "a token from another buffer is refused");
    }

    /* ---- diagnostics for an imported file ---- */
    {
        const char *dir = "/tmp/oby_lsp_xfile";
        mkdir(dir, 0755);
        write_file_at("/tmp/oby_lsp_xfile/main.oby", "use \"lib.oby\"\n"
        "x:= 1\n");
        write_file_at("/tmp/oby_lsp_xfile/lib.oby", "y:= nope\n");

        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_xfile/main.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"use \\\"lib.oby\\\"\\nx:= 1\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the imported-diagnostics session shuts down cleanly");
        expect_any_frame(frames, "\"uri\":\"file:///tmp/oby_lsp_xfile/lib.oby\"",
                         "an import's diagnostics name its own URI");
        expect_any_frame(frames, "unknown name 'nope'", "the import's error survives");
        expect_any_frame(frames, "\"uri\":\"file:///tmp/oby_lsp_xfile/main.oby\"",
                         "the entry is still published");
        free_frames(frames);
        free(s.data);
    }

    /* ---- a definition that lives in an imported file ---- */
    {
        const char *dir = "/tmp/oby_lsp_xfile";
        mkdir(dir, 0755);
        write_file_at("/tmp/oby_lsp_xfile/def_main.oby", "use \"def_lib.oby\"\n"
        "x:= helper(1)\n");
        write_file_at("/tmp/oby_lsp_xfile/def_lib.oby", "helper:= (int a) -> int { return a }\n");

        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_xfile/def_main.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"use \\\"def_lib.oby\\\"\\nx:= helper(1)\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/definition\","
                        "\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_xfile/def_main.oby\"},"
                        "\"position\":{\"line\":1,\"character\":4}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the cross-file definition session shuts down cleanly");
        expect_any_frame(frames,
                         "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":"
                         "{\"uri\":\"file:///tmp/oby_lsp_xfile/def_lib.oby\",\"range\":{"
                         "\"start\":{\"line\":0,\"character\":0},"
                         "\"end\":{\"line\":0,\"character\":6}}}}",
                         "definition jumps into the imported file");
        free_frames(frames);
        free(s.data);
    }

    remove("/tmp/oby_lsp_xfile/main.oby");
    remove("/tmp/oby_lsp_xfile/lib.oby");
    remove("/tmp/oby_lsp_xfile/def_main.oby");
    remove("/tmp/oby_lsp_xfile/def_lib.oby");
    rmdir("/tmp/oby_lsp_xfile");

    /* ---- semantic tokens: the legend's types on real syntax, decoded ---- */
    {
        static const char *doc =
            "Point:= type {\n"
        "\tx:= 0\n"
        "\ty:= 0\n"
        "\t::new:= () -> Point { return {} }\n"
        "}\n"
        "Kind:= enum { A, B = 2 }\n"
        "add:= (int a, int b) -> int { return a + b }\n"
        "p:= Point::new()\n"
        "p.x = add(1, 2)\n"
        "switch p.x {\n"
        "\tcase 1 { print(\"one\") }\n"
        "\tdefault { print(\"other\") }\n"
        "}\n";
        char escaped[2048];
        json_escape_into(escaped, sizeof escaped, doc);

        char open[4096];
        snprintf(open, sizeof open,
                 "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":"
                 "{\"textDocument\":{\"uri\":\"file:///tmp/oby_lsp_sem.oby\","
                 "\"languageId\":\"oby\",\"version\":1,\"text\":\"%s\"}}}", escaped);

        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, open);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":7,"
                        "\"method\":\"textDocument/semanticTokens/full\","
                        "\"params\":{\"textDocument\":"
                        "{\"uri\":\"file:///tmp/oby_lsp_sem.oby\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

        Array *frames;
        int status = run_session(&s, &frames);
        check(status == 0, "the semantic tokens session shuts down cleanly");

        const char *answer = NULL;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *f = frame_at(frames, i);
            if (f && strstr(f, "\"id\":7")) { answer = f; break; }
        }
        check(answer != NULL, "semanticTokens/full is answered");

        SemSpan spans[128];
        size_t n = answer ? decode_tokens(answer, spans, 128) : 0;
        check(n >= 16, "the answer carries the identifiers");

        /* Sorted and non-overlapping: both are silent when broken. */
        int sorted = 1, disjoint = 1;
        for (size_t i = 0; i + 1 < n; i++) {
            const SemSpan *a = &spans[i], *b = &spans[i + 1];
            if (b->line < a->line || (b->line == a->line && b->character <= a->character))
                sorted = 0;
            if (a->line == b->line && a->character + a->length > b->character)
                disjoint = 0;
        }
        check(sorted, "the tokens are in document order");
        check(disjoint, "no token overlaps the next");

        /* A few spots, by the text they cover and what they are. */
        typedef struct {
            int line, col;
            const char *text;
            int type;
            int decl, is_static, lib;
        } Want;
        static const Want wants[] = {
            { 0, 0, "Point", SEM_TYPE, 1, 0, 0 },
            { 1, 1, "x", SEM_PROPERTY, 1, 0, 0 },
            { 3, 3, "new", SEM_METHOD, 1, 1, 0 },
            { 3, 15, "Point", SEM_TYPE, 0, 0, 0 },
            { 5, 0, "Kind", SEM_TYPE, 1, 0, 0 },
            { 5, 14, "A", SEM_ENUM_MEMBER, 1, 0, 0 },
            { 5, 17, "B", SEM_ENUM_MEMBER, 1, 0, 0 },
            { 6, 0, "add", SEM_FUNCTION, 1, 0, 0 },
            { 6, 7, "int", SEM_TYPE, 0, 0, 1 },
            { 6, 11, "a", SEM_PARAMETER, 1, 0, 0 },
            { 6, 18, "b", SEM_PARAMETER, 1, 0, 0 },
            { 6, 24, "int", SEM_TYPE, 0, 0, 1 },
            { 6, 37, "a", SEM_VARIABLE, 0, 0, 0 },
            { 7, 0, "p", SEM_VARIABLE, 1, 0, 0 },
            { 7, 4, "Point", SEM_TYPE, 0, 0, 0 },
            { 7, 11, "new", SEM_METHOD, 0, 1, 0 },
            { 8, 0, "p", SEM_VARIABLE, 0, 0, 0 },
            { 8, 2, "x", SEM_PROPERTY, 0, 0, 0 },
            { 8, 6, "add", SEM_FUNCTION, 0, 0, 0 },
            { 10, 10, "print", SEM_FUNCTION, 0, 0, 1 },
            { 11, 11, "print", SEM_FUNCTION, 0, 0, 1 },
        };
        for (size_t w = 0; w < sizeof wants / sizeof wants[0]; w++) {
            const SemSpan *found = NULL;
            for (size_t i = 0; i < n; i++) {
                if (spans[i].line == wants[w].line && spans[i].character == wants[w].col) {
                    found = &spans[i];
                    break;
                }
            }
            char got_text[64] = "(none)";
            char what[192];
            snprintf(what, sizeof what, "%d:%d is %s", wants[w].line, wants[w].col,
                     wants[w].text);
            if (!found) {
                printf("FAIL: %s has no token\n", what);
                failures++;
                continue;
            }
            span_text(doc, found, got_text, sizeof got_text);
            if (strcmp(got_text, wants[w].text) != 0 || found->type != wants[w].type ||
                ((found->mods & SEM_DECLARATION) != 0) != wants[w].decl ||
                ((found->mods & SEM_STATIC) != 0) != wants[w].is_static ||
                ((found->mods & SEM_DEFAULT_LIB) != 0) != wants[w].lib) {
                printf("FAIL: %s: covers '%s', type %d, mods %u\n", what, got_text,
                       found->type, found->mods);
                failures++;
            }
        }

        free_frames(frames);
        free(s.data);
    }

    /* ---- semantic tokens over real, complex code: the invariants only ---- */
    {
        const EmbeddedFile *file = embed_lookup("src/prelude/String.oby");
        check(file != NULL, "the prelude string kit is embedded");
        if (file) {
            char *text = (char *)malloc(file->len + 1);
            check(text != NULL, "room for the document");
            if (text) {
                memcpy(text, file->data, file->len);
                text[file->len] = '\0';
                char *escaped = (char *)malloc(file->len * 2 + 16);
                check(escaped != NULL, "room for the escaping");
                if (escaped) {
                    json_escape_into(escaped, file->len * 2 + 16, text);
                    size_t need = strlen(escaped) + 512;
                    char *open = (char *)malloc(need);
                    check(open != NULL, "room for the message");
                    if (open) {
                        snprintf(open, need,
                                 "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\","
                                 "\"params\":{\"textDocument\":{"
                                 "\"uri\":\"file:///tmp/src/prelude/String.oby\","
                                 "\"languageId\":\"oby\",\"version\":1,"
                                 "\"text\":\"%s\"}}}", escaped);

                        Session s = {0};
                        session_add(&s, init_request);
                        session_add(&s, open);
                        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":9,"
                                        "\"method\":\"textDocument/semanticTokens/full\","
                                        "\"params\":{\"textDocument\":"
                                        "{\"uri\":\"file:///tmp/src/prelude/String.oby\"}}}");
                        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"shutdown\"}");
                        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");

                        Array *frames;
                        check(run_session(&s, &frames) == 0,
                              "the prelude session shuts down cleanly");
                        const char *answer = NULL;
                        for (size_t i = 0; i < array_length(frames); i++) {
                            const char *f = frame_at(frames, i);
                            if (f && strstr(f, "\"id\":9")) { answer = f; break; }
                        }

                        SemSpan spans[512];
                        size_t n = answer ? decode_tokens(answer, spans, 512) : 0;
                        check(n >= 40, "the prelude's document carries many tokens");
                        int sorted = 1, disjoint = 1;
                        for (size_t i = 0; i + 1 < n; i++) {
                            const SemSpan *a = &spans[i], *b = &spans[i + 1];
                            if (b->line < a->line ||
                                (b->line == a->line && b->character <= a->character))
                                sorted = 0;
                            if (a->line == b->line && a->character + a->length > b->character)
                                disjoint = 0;
                        }
                        check(sorted, "the prelude's tokens are in document order");
                        check(disjoint, "the prelude's tokens do not overlap");

                        free_frames(frames);
                        free(s.data);
                        free(open);
                    }
                    free(escaped);
                }
                free(text);
            }
        }
    }

    /* Privacy completion: outside fields. */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Vault := type { private hidden := 0; shown := 0 }\\nVault v = {}\\nv.\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\"},\"position\":{\"line\":2,\"character\":2}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&s, &frames) == 0, "privacy completion session exits");
        const char *answer = NULL;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (frame && strstr(frame, "\"id\":5")) answer = frame;
        }
        check(answer && !strstr(answer, "\"label\":\"hidden\""), "outside fields private visibility");
        check(answer && strstr(answer, "\"label\":\"shown\""), "public member remains visible");
        free_frames(frames);
        free(s.data);
    }

    /* Privacy completion: inside fields. */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Vault := type {\\n private hidden := 0\\n shown := 0\\n read := () -> int { return self.\\n }\\n}\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\"},\"position\":{\"line\":3,\"character\":33}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&s, &frames) == 0, "privacy completion session exits");
        const char *answer = NULL;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (frame && strstr(frame, "\"id\":5")) answer = frame;
        }
        check(answer && strstr(answer, "\"label\":\"hidden\""), "inside fields private visibility");
        check(answer && strstr(answer, "\"label\":\"shown\""), "public member remains visible");
        free_frames(frames);
        free(s.data);
    }

    /* Privacy completion: outside statics. */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Vault := type { private int ::hidden = 0; int ::shown = 0 }\\nVault::\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\"},\"position\":{\"line\":1,\"character\":7}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&s, &frames) == 0, "privacy completion session exits");
        const char *answer = NULL;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (frame && strstr(frame, "\"id\":5")) answer = frame;
        }
        check(answer && !strstr(answer, "\"label\":\"hidden\""), "outside statics private visibility");
        check(answer && strstr(answer, "\"label\":\"shown\""), "public member remains visible");
        free_frames(frames);
        free(s.data);
    }

    /* Privacy completion: inside statics. */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Vault := type {\\n private int ::hidden = 0\\n int ::shown = 0\\n ::read := () -> int { return Vault::\\n }\\n}\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\"},\"position\":{\"line\":3,\"character\":37}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&s, &frames) == 0, "privacy completion session exits");
        const char *answer = NULL;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (frame && strstr(frame, "\"id\":5")) answer = frame;
        }
        check(answer && strstr(answer, "\"label\":\"hidden\""), "inside statics private visibility");
        check(answer && strstr(answer, "\"label\":\"shown\""), "public member remains visible");
        free_frames(frames);
        free(s.data);
    }

    /* Privacy completion: external method. */
    {
        Session s = {0};
        session_add(&s, init_request);
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"Vault := type { private hidden := 0; shown := 0 }\\nVault.read := () -> int { return self.\\n}\\n\"}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/private_completion.oby\"},\"position\":{\"line\":1,\"character\":38}}}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
        session_add(&s, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&s, &frames) == 0, "privacy completion session exits");
        const char *answer = NULL;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (frame && strstr(frame, "\"id\":5")) answer = frame;
        }
        check(answer && strstr(answer, "\"label\":\"hidden\""), "external method private visibility");
        check(answer && strstr(answer, "\"label\":\"shown\""), "public member remains visible");
        free_frames(frames);
        free(s.data);
    }

    /* Bare member completion and lexical shadowing, including cursor gaps. */
    {
        const struct { const char *name, *source, *label; int kind; } cases[] = {
            { "method fields", "Counter := type { private value := 0; get := () -> int { return val| } }\n", "value", 5 },
            { "method siblings", "Counter := type { increment := () {}; get := () { inc| } }\n", "increment", 2 },
            { "parameter shadows field", "Counter := type { value := 0; get := (int value) -> int { return val| } }\n", "value", 6 },
            { "closure receiver", "Counter := type { private value := 0; get := () -> () -> int { return () -> int { return val| } } }\n", "value", 5 },
            { "captured local shadows field", "Counter := type { value := 0; get := () -> () -> int { value := 4; return () -> int { return val| } } }\n", "value", 6 },
            { "external method", "Counter := type { private value := 0 }\nCounter.get := () -> int { return val| }\n", "value", 5 },
            { "global functions remain visible", "available := () -> int { return 1 }; Counter := type { get := () -> int { return ava| } }\n", "available", 3 },
            { "member shadows global function", "read := () -> int { return 99 }; Counter := type { read := () -> int { return 1 }; get := () -> int { return re| } }\n", "read", 2 },
            { "blank method body", "Counter := type { value := 0; get := () { | } }\n", "value", 5 },
            { "regex braces in method", "Counter := type { value := 0; get := () { r := /\\}/; | } }\n", "value", 5 },
            { "closed nested scope", "Counter := type { value := 0; get := () -> int { inner := (int value) -> int { return value }; val| } }\n", "value", 5 },
            { "static has no receiver", "Counter := type { value := 0; ::get := () -> int { return val| } }\n", "value", 0 },
        };
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char source[1024], escaped[3072], message[4096], expected[128];
            snprintf(source, sizeof source, "%s", cases[i].source);
            char *cursor = strchr(source, '|');
            if (!cursor) { check(0, "completion fixture has a cursor"); continue; }
            int line = 0, column = 0;
            for (const char *p = source; p < cursor; p++) {
                if (*p == '\n') { line++; column = 0; } else column++;
            }
            memmove(cursor, cursor + 1, strlen(cursor));
            json_escape_into(escaped, sizeof escaped, source);
            Session session = {0};
            session_add(&session, init_request);
            snprintf(message, sizeof message,
                "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{"
                "\"uri\":\"file:///tmp/implicit_self_completion.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"%s\"}}}", escaped);
            session_add(&session, message);
            snprintf(message, sizeof message,
                "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/completion\",\"params\":{"
                "\"textDocument\":{\"uri\":\"file:///tmp/implicit_self_completion.oby\"},"
                "\"position\":{\"line\":%d,\"character\":%d}}}", line, column);
            session_add(&session, message);
            session_add(&session, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}");
            session_add(&session, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
            Array *frames;
            check(run_session(&session, &frames) == 0, "implicit self completion session exits");
            const char *answer = NULL;
            for (size_t j = 0; j < array_length(frames); j++) {
                const char *frame = frame_at(frames, j);
                if (frame && strstr(frame, "\"id\":5")) answer = frame;
            }
            if (cases[i].kind) {
                snprintf(expected, sizeof expected, "\"label\":\"%s\",\"kind\":%d", cases[i].label, cases[i].kind);
                check(answer && strstr(answer, expected), cases[i].name);
            } else {
                snprintf(expected, sizeof expected, "\"label\":\"%s\"", cases[i].label);
                check(answer && !strstr(answer, expected), cases[i].name);
            }
            free_frames(frames);
            free(session.data);
        }
    }

    /* Regex sugar exposes its source type/tokens, not synthetic callee paths. */
    {
        const char *source = "r := /a\\}/i\nmatched := \"A}\" =~ r\n";
        char escaped[512], message[1024];
        json_escape_into(escaped, sizeof escaped, source);
        Session session = {0};
        session_add(&session, init_request);
        snprintf(message, sizeof message,
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{"
            "\"uri\":\"file:///tmp/regex.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"%s\"}}}", escaped);
        session_add(&session, message);
        session_add(&session, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/regex.oby\"},\"position\":{\"line\":0,\"character\":7}}}");
        session_add(&session, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/semanticTokens/full\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/regex.oby\"}}}");
        session_add(&session, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\"}");
        session_add(&session, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&session, &frames) == 0, "regex LSP session");
        bool hover = false, regex = false, op = false;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (strstr(frame, "\"id\":5") && strstr(frame, "Regex")) hover = true;
            if (!strstr(frame, "\"id\":6")) continue;
            SemSpan spans[32];
            size_t count = decode_tokens(frame, spans, 32);
            for (size_t j = 0; j < count; j++) {
                char token[64];
                span_text(source, &spans[j], token, sizeof token);
                if (!strcmp(token, "/a\\}/i") && spans[j].type == SEM_REGEXP) regex = true;
                if (!strcmp(token, "=~") && spans[j].type == SEM_OPERATOR) op = true;
            }
        }
        check(hover && regex && op, "regex hover and semantic highlighting");
        free_frames(frames);
        free(session.data);
    }

    /* Inherited members keep their source declarations; dispatch slots stay internal. */
    {
        const char *source =
            "type Base = { hp := 1; private hidden := 2; run := () -> int { return hp }; convert := <T>(T x) -> T { return x } }\n"
            "type Child extends Base = { own := 3; override run := () -> int { return super.run() + 1 } }\n"
            "Child child = {}\nref<Base> base = child\n"
            "result := base.convert<int>(3)\nanswer := child.hp\n";
        char escaped[2048], message[4096];
        json_escape_into(escaped, sizeof escaped, source);
        Session session = {0};
        session_add(&session, init_request);
        snprintf(message, sizeof message,
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{"
            "\"uri\":\"file:///tmp/inheritance.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"%s\"}}}", escaped);
        session_add(&session, message);
        const char *points[] = {strstr(source, "child.hp") + 6, strstr(source, "child.hp") + 7,
            strstr(source, "extends Base") + 8, strstr(source, "super.run") + 7, strstr(source, "super.run") + 6};
        const char *methods[] = {"completion", "definition", "definition", "definition", "completion"};
        for (size_t i = 0; i < 5; i++) {
            LspPosition pos = lsp_position_of(source, strlen(source), (size_t)(points[i] - source), "utf-8");
            snprintf(message, sizeof message,
                "{\"jsonrpc\":\"2.0\",\"id\":%zu,\"method\":\"textDocument/%s\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/inheritance.oby\"},\"position\":{\"line\":%d,\"character\":%d}}}",
                i + 5, methods[i], pos.line, pos.character);
            session_add(&session, message);
        }
        session_add(&session, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"shutdown\"}");
        session_add(&session, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;
        check(run_session(&session, &frames) == 0, "inheritance LSP session");
        bool completion = false, field = false, parent = false, super_definition = false, super_completion = false;
        for (size_t i = 0; i < array_length(frames); i++) {
            const char *frame = frame_at(frames, i);
            if (strstr(frame, "\"id\":5")) completion = strstr(frame, "\"label\":\"hp\"") && !strstr(frame, "hidden") && !strstr(frame, "@virtual");
            if (strstr(frame, "\"id\":6")) field = strstr(frame, "\"line\":0") != NULL;
            if (strstr(frame, "\"id\":7")) parent = strstr(frame, "\"line\":0") != NULL;
            if (strstr(frame, "\"id\":8")) super_definition = strstr(frame, "\"line\":0") != NULL;
            if (strstr(frame, "\"id\":9")) super_completion = strstr(frame, "\"label\":\"run\"") && !strstr(frame, "\"label\":\"own\"");
        }
        check(completion, "inherited member completion hides private and internal members");
        check(field, "inherited field definition");
        check(parent, "extends base definition");
        check(super_definition, "super method definition");
        check(super_completion, "super completion uses the base members");
        free_frames(frames);
        free(session.data);
    }

    /* Incomplete types retain source identities for navigation and hover. */
    {
        const char *source = "type Handle\ntype Alias = ref<Handle>\nAlias p = null\n";
        char escaped[512],message[1024];json_escape_into(escaped,sizeof escaped,source);
        Session session={0};session_add(&session,init_request);
        snprintf(message,sizeof message,"{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/incomplete.oby\",\"languageId\":\"oby\",\"version\":1,\"text\":\"%s\"}}}",escaped);
        session_add(&session,message);
        session_add(&session,"{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/hover\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/incomplete.oby\"},\"position\":{\"line\":1,\"character\":19}}}");
        session_add(&session,"{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"textDocument/definition\",\"params\":{\"textDocument\":{\"uri\":\"file:///tmp/incomplete.oby\"},\"position\":{\"line\":1,\"character\":19}}}");
        session_add(&session,"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"shutdown\"}");
        session_add(&session,"{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
        Array *frames;check(run_session(&session,&frames)==0,"incomplete type LSP session");
        bool hover=false,definition=false;
        for(size_t i=0;i<array_length(frames);i++) {
            const char *frame=frame_at(frames,i);
            if(strstr(frame,"\"id\":5") && strstr(frame,"Handle")) hover=true;
            if(strstr(frame,"\"id\":6") && strstr(frame,"\"line\":0") && strstr(frame,"\"character\":5")) definition=true;
        }
        check(hover && definition,"incomplete type hover and declaration navigation");
        free_frames(frames);free(session.data);
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("lsp ok\n");
    return 0;
}
