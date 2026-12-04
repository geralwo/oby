#define _GNU_SOURCE   /* `pthread_getattr_np`, for the recursion guard's floor */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/lexer.h"
#include "compiler/parser.h"
#include "compiler/ast_printer.h"
#include "compiler/diag.h"
#include "core/arena.h"
#include "util.h"

/* ------------------------------------------------------------------ */
/* Parser state helpers                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *current;
    const char *start;
    int line;
    Token cur_tok;
    Token prev_tok;
    size_t deferred_len;   /* length of `p->deferred` when saved */
} ParserState;

static ParserState save_state(Parser *p) {
    ParserState s;
    s.current = p->lexer->current;
    s.start = p->lexer->start;
    s.line = p->lexer->line;
    s.cur_tok = p->current;
    s.prev_tok = p->previous;
    s.deferred_len = p->deferred ? array_length(p->deferred) : 0;
    return s;
}

static void restore_state(Parser *p, ParserState s) {
    p->lexer->current = s.current;
    p->lexer->start = s.start;
    p->lexer->line = s.line;
    p->current = s.cur_tok;
    p->previous = s.prev_tok;
    /* A rewound guess drops the reports it suppressed: they only become real
       if the guess commits (`parser_flush`). */
    if (p->deferred && s.deferred_len <= array_length(p->deferred))
        array_set_length(p->deferred, s.deferred_len);
}

static void parser_report(Parser *p, Token tok, const char *fmt, ...);

/* Keywords are contextual: the lexer emits plain identifiers. */
static bool is_keyword(Token t, const char *kw) {
    size_t len = strlen(kw);
    return t.kind == TOKEN_IDENTIFIER && t.length == len && memcmp(t.start, kw, len) == 0;
}

/* A member name after `.` or `::`: an identifier or an operator (the
   overloadable set — `plans/parser_ast_stabilization.md`, Decision 2). */
static bool is_member_name(Token t) {
    switch (t.kind) {
        case TOKEN_IDENTIFIER:
        case TOKEN_LEFT_BRACKET:  /* the two-token member name `[]` */
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:
        case TOKEN_AMP:
        case TOKEN_PIPE:
        case TOKEN_CARET:
        case TOKEN_TILDE:
        case TOKEN_SHIFT_LEFT:
        case TOKEN_SHIFT_RIGHT:
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:
        case TOKEN_LT:
        case TOKEN_GT:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL:
            return true;
        default:
            return false;
    }
}

/* True if a statement cannot end on `t`, so a following newline continues it.
   This is the only place newlines are ignored: after a comma, a binary/unary
   operator, an opening bracket, or a member-access/assignment operator. */
static bool continues_line(Token t) {
    switch (t.kind) {
        case TOKEN_REGEX_MATCH:
        case TOKEN_COMMA:
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:
        case TOKEN_SEMICOLON:
        case TOKEN_PLUS_EQUAL:
        case TOKEN_MINUS_EQUAL:
        case TOKEN_STAR_EQUAL:
        case TOKEN_SLASH_EQUAL:
        case TOKEN_PERCENT_EQUAL:
        case TOKEN_AMP:
        case TOKEN_PIPE:
        case TOKEN_CARET:
        case TOKEN_TILDE:
        case TOKEN_SHIFT_LEFT:
        case TOKEN_SHIFT_RIGHT:
        case TOKEN_AMP_EQUAL:
        case TOKEN_PIPE_EQUAL:
        case TOKEN_CARET_EQUAL:
        case TOKEN_SHIFT_LEFT_EQUAL:
        case TOKEN_SHIFT_RIGHT_EQUAL:
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL:
        case TOKEN_LT:
        case TOKEN_GT:
        case TOKEN_LEFT_PAREN:
        case TOKEN_LEFT_BRACKET:
        case TOKEN_DOT:
        case TOKEN_COLON_COLON:
        case TOKEN_QUESTION:
        case TOKEN_COLON:
        case TOKEN_ARROW:
        case TOKEN_EQUAL:
        case TOKEN_DECLARE:
            return true;
        case TOKEN_IDENTIFIER:
            return is_keyword(t, "and") || is_keyword(t, "or") || is_keyword(t, "not");
        default:
            return false;
    }
}

static void advance(Parser *p) {
    p->previous = p->current;
    p->current = scan_token(p->lexer);
    /* A newline after a token that cannot end a statement is just whitespace. */
    while (p->current.kind == TOKEN_NEWLINE && continues_line(p->previous)) {
        p->current = scan_token(p->lexer);
    }
    if (p->current.kind == TOKEN_ERROR) {
        parser_report(p, p->current, "%s",
                      p->current.message ? p->current.message : "invalid token");
    }
}

/* Consume any newline tokens (used at statement boundaries). */
static void skip_newlines(Parser *p) {
    while (p->current.kind == TOKEN_NEWLINE) advance(p);
}

/* Statement terminators: a newline or a `;`. Both are optional — a statement
   ends at either — and a run of them is skipped, like blank lines. Only the
   statement lists use this; the `for` header and `[expr; n]` keep their own
   `;` (Decision 6). */
static void skip_terminators(Parser *p) {
    while (p->current.kind == TOKEN_NEWLINE || p->current.kind == TOKEN_SEMICOLON)
        advance(p);
}

static bool check(Parser *p, TokenKind kind) {
    return p->current.kind == kind;
}

static bool match(Parser *p, TokenKind kind) {
    if (p->current.kind == kind) {
        advance(p);
        return true;
    }
    return false;
}

/* Consume `kind` or report an error. `what` describes the construct, e.g.
   "to close the argument list". */
/* One deferred report: a diagnostic a speculative parse suppressed. */
typedef struct {
    Token tok;
    const char *msg;
} DeferredReport;

/* The one diagnostic entry for the parser. Under `quiet` a report is *held*
   rather than dropped: if the guess commits, `parser_flush` emits it; if the
   guess rewinds, `restore_state` truncates it. */
static void parser_report(Parser *p, Token tok, const char *fmt, ...) {
    if (p->depth_exceeded) return;   /* the guard already reported this one */

    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (p->quiet) {
        if (p->deferred) {
            DeferredReport d = { tok, arena_strndup(p->arena, buf, strlen(buf)) };
            array_push(p->deferred, &d);
        }
        return;
    }
    diag_error(p->diag, tok, "%s", buf);
    p->had_error = true;
}

/* A speculative parse that commits must surface what it suppressed (`Box<>`
   in a binding, say). Emitting is the outermost loud boundary's job: while an
   enclosing guess is still running the reports stay deferred. */
static void parser_flush(Parser *p) {
    if (p->quiet || !p->deferred) return;
    size_t n = array_length(p->deferred);
    for (size_t i = 0; i < n; i++) {
        DeferredReport *d = (DeferredReport *)array_get(p->deferred, i);
        diag_error(p->diag, d->tok, "%s", d->msg);
    }
    if (n > 0) {
        p->had_error = true;
        array_set_length(p->deferred, 0);
    }
}

static void expect(Parser *p, TokenKind kind, const char *what) {
    if (match(p, kind)) return;
    parser_report(p, p->current, "expected %s %s, found %s",
                  token_kind_name(kind), what, token_kind_name(p->current.kind));
}

/* Consume a member name, keeping its source span for tooling. `[]` is two
   tokens but one canonical name, even when whitespace separates them. */
static void advance_member_name(Parser *p, Token *name) {
    advance(p);
    if (name->kind == TOKEN_LEFT_BRACKET) {
        if (check(p, TOKEN_RIGHT_BRACKET)) {
            name->length = (size_t)(p->current.start + p->current.length - name->start);
        }
        expect(p, TOKEN_RIGHT_BRACKET, "to close the '[]' member name");
    }
}

static char *member_name_text(Parser *p, Token name) {
    if (name.kind == TOKEN_LEFT_BRACKET) return arena_strndup(p->arena, "[]", 2);
    return arena_strndup(p->arena, name.start, name.length);
}

/* A recursive descent parser recurses with the nesting it reads, and the
   stack is finite — but how far it can go is the stack's business, not a
   number here. The guard measures what is left of the thread's stack (Linux
   reports its bounds) and reports `nested too deeply to parse` when only a
   margin is left, so a parser change that costs more stack per level nests a
   little less far instead of crashing, and no constant needs retuning.
   Where the bounds are not available, a conservative depth cap stands in. */
#define PARSE_STACK_MARGIN (512u * 1024)
#define PARSE_FALLBACK_DEPTH 512

/* The address the stack must not pass, or NULL when this platform does not
   say. Cached per thread: bounds do not move, and every parser on a thread
   shares them. */
static const char *stack_floor(void) {
#ifdef __linux__
    static _Thread_local const char *cached;
    static _Thread_local bool known;
    if (!known) {
        known = true;
        pthread_attr_t attr;
        void *base = NULL;
        size_t size = 0;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            if (pthread_attr_getstack(&attr, &base, &size) == 0 &&
                base && size > PARSE_STACK_MARGIN)
                cached = (const char *)base + PARSE_STACK_MARGIN;
            pthread_attr_destroy(&attr);
        }
    }
    return cached;
#else
    return NULL;
#endif
}

/* Enter a construct that recurses with the source's nesting. Every `enter`
   pairs with a `leave`, whether it answered true or false; the first
   crossing reports, and the reports the unwinding would make are dropped
   (`parser_report`) until the whole statement is unwound. */
static bool enter_nested(Parser *p) {
    p->nest_depth++;

    char probe;
    bool too_deep = p->stack_floor
                        ? (uintptr_t)&probe <= (uintptr_t)p->stack_floor
                        : p->nest_depth > PARSE_FALLBACK_DEPTH;
    if (too_deep) {
        if (!p->depth_exceeded) {
            /* Loud even inside a trial: how deep the stream nests is a
               property of the stream, not of the guess — every reading of
               it recurses as far. One report per statement: the depth can
               dip below the limit and cross again as recovery proceeds. */
            diag_error(p->diag, p->current, "nested too deeply to parse");
            p->had_error = true;
            p->depth_exceeded = true;
        }
        return false;
    }
    return true;
}

static void leave_nested(Parser *p) {
    p->nest_depth--;
    if (p->nest_depth == 0) p->depth_exceeded = false;   /* a fresh statement */
}

/* Error recovery: skip the rest of the current line so one mistake does not
   cascade into a flood of follow-on errors. Stops before a `}` or `;` so a
   table's closing brace and the line's terminator both survive. */
static void synchronize(Parser *p) {
    while (p->current.kind != TOKEN_EOF && p->current.kind != TOKEN_NEWLINE &&
           p->current.kind != TOKEN_RIGHT_BRACE &&
           p->current.kind != TOKEN_SEMICOLON) {
        advance(p);
    }
    if (p->current.kind == TOKEN_NEWLINE) advance(p);
}

/* ------------------------------------------------------------------ */
/* String literals & interpolation                                    */
/* ------------------------------------------------------------------ */

static ASTNode *parse_expr(Parser *p);
static ASTNode *parse_type_ref(Parser *p);

/* Consume the `>` that closes a type-argument list. A `>>` token closes two
   nested lists at once: it is consumed once and the second `>` is owed to the
   enclosing list (`pending_gt`), so it is only valid when one exists. */
static bool consume_type_close(Parser *p) {
    if (p->pending_gt) {
        p->pending_gt = false;
        return true;
    }
    if (match(p, TOKEN_GT)) return true;
    if (check(p, TOKEN_SHIFT_RIGHT) && p->type_arg_depth >= 2) {
        advance(p);
        p->pending_gt = true;
        return true;
    }
    return false;
}

/* `< typeRef { ',' typeRef } '>'` after a path segment. A segment with no list
   keeps `type_args` NULL. Arguments parse wherever a type name is written;
   what they mean is sema's job (`plans/done/generics.md`). */
static void parse_type_args(Parser *p, PathSegment *seg) {
    if (!check(p, TOKEN_LT)) return;
    p->type_arg_depth++;
    advance(p);                      /* '<' */
    Array *args = arena_array_new(p->arena, sizeof(ASTNode *));
    if (!check(p, TOKEN_GT) && !check(p, TOKEN_EOF)) {
        for (;;) {
            ASTNode *arg = parse_type_ref(p);
            if (!arg) {
                /* `Name<, ...>` or `Name<int, >`: a comma with no argument
                   after it. Silently reading a shorter list would invent a
                   type the source never named. */
                if (!check(p, TOKEN_EOF))
                    parser_report(p, p->current, "expected a type argument");
                break;
            }
            array_push(args, &arg);
            if (!match(p, TOKEN_COMMA)) break;
        }
    }
    bool closed = consume_type_close(p);
    if (!closed) {
        parser_report(p, p->current,
                      "expected '>' to close the type arguments, found %s",
                      token_kind_name(p->current.kind));
    }
    p->type_arg_depth--;
    if (p->type_arg_depth == 0) p->pending_gt = false;
    /* Only a list that actually closed is a type argument list: `i < size()`
       must stay a comparison, not become `i<...>` because of the `(`. */
    seg->type_args = closed ? args : NULL;
}

/* `<T, K, ...>` after `type`: the parameter names of a generic declaration. */
static Array *parse_type_params(Parser *p, bool *has_pack) {
    Array *names = arena_array_new(p->arena, sizeof(char *));
    advance(p);                      /* '<' */
    for (;;) {
        if (!check(p, TOKEN_IDENTIFIER)) {
            parser_report(p, p->current,
                          "expected a type parameter name, found %s",
                          token_kind_name(p->current.kind));
            break;
        }
        Token n = p->current;
        advance(p);
        char *name = arena_strndup(p->arena, n.start, n.length);
        array_push(names, &name);
        if (match(p, TOKEN_ELLIPSIS)) {
            *has_pack = true;
            if (check(p, TOKEN_COMMA))
                parser_report(p, p->current, "a type parameter pack must be last");
            break;
        }
        if (!match(p, TOKEN_COMMA)) break;
    }
    if (!match(p, TOKEN_GT)) {
        parser_report(p, p->current,
                      "expected '>' to close the type parameters, found %s",
                      token_kind_name(p->current.kind));
    }
    return names;
}

static ASTNode *parse_pack_suffix(Parser *p, ASTNode *operand) {
    if (!operand || !match(p, TOKEN_ELLIPSIS)) return operand;
    ASTNode *node = ast_node_new(p->arena, AST_PACK_EXPANSION, p->previous);
    node->as.unary.operand = operand;
    return node;
}

bool contains_interpolation(Token t) {
    for (size_t i = 0; i + 1 < t.length; i++) {
        if (t.start[i] == '$' && t.start[i + 1] == '{') {
            return true;
        }
    }
    return false;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Expand escape sequences in `len` bytes of `src` into a fresh arena buffer. */
static char *unescape(Arena *arena, const char *src, size_t len, size_t *out_len) {
    char *buf = (char *)arena_alloc(arena, len + 1);
    if (!buf) { *out_len = 0; return NULL; }
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] != '\\' || i + 1 >= len) {
            buf[j++] = src[i];
            continue;
        }
        i++;
        switch (src[i]) {
            case 'n':  buf[j++] = '\n';  break;
            case 't':  buf[j++] = '\t';  break;
            case 'r':  buf[j++] = '\r';  break;
            case '0':  buf[j++] = '\0';  break;
            case 'e':  buf[j++] = '\x1b'; break;
            case '\\': buf[j++] = '\\';  break;
            case '"':  buf[j++] = '"';  break;
            case '$':  buf[j++] = '$';   break;
            case 'x': {
                int hi = hex_digit(i + 1 < len ? src[i + 1] : '\0');
                int lo = hex_digit(i + 2 < len ? src[i + 2] : '\0');
                if (hi >= 0 && lo >= 0) { buf[j++] = (char)((hi << 4) | lo); i += 2; }
                else buf[j++] = 'x';
                break;
            }
            default: buf[j++] = src[i]; break;
        }
    }
    buf[j] = '\0';
    *out_len = j;
    return buf;
}

static ASTNode *make_string_literal(Parser *p, Token t, const char *src, size_t len) {
    ASTNode *node = ast_node_new(p->arena, AST_STRING_LITERAL, t);
    size_t out = 0;
    node->as.literal.value = unescape(p->arena, src, len, &out);
    node->as.literal.len = out;
    return node;
}

/* A character literal is one byte. Like a number literal, the value is kept as
   decimal text in the node, so codegen loads it as a `byte` constant. */
static ASTNode *make_char_literal(Parser *p, Token t) {
    size_t out = 0;
    char *bytes = unescape(p->arena, t.start + 1, t.length >= 2 ? t.length - 2 : 0, &out);
    if (out != 1) {
        parser_report(p, t, "a character literal holds exactly one character, found %zu",
                   out);
        p->had_error = true;
    }
    char *digits = (char *)arena_alloc(p->arena, 8);
    snprintf(digits, 8, "%d", (int)(unsigned char)(out ? bytes[0] : 0));
    ASTNode *node = ast_node_new(p->arena, AST_CHAR_LITERAL, t);
    node->as.literal.value = digits;
    node->as.literal.len = strlen(digits);
    return node;
}

/* Parse one `${ ... }` body. The text is ordinary code: the enclosing literal's
   escapes do not apply inside it, so it goes to the sub-lexer verbatim, bounded
   to the `}` and keeping diagnostics on the real line. */
static ASTNode *parse_interp_expr(Parser *p, Token at, const char *text, size_t len) {
    Lexer sub;
    lexer_init(&sub, text);
    sub.end = text + len;
    sub.line = at.line;

    Parser sp;
    parser_init(&sp, &sub, p->arena, p->diag);
    sp.quiet = p->quiet;         /* a guess stays a guess inside `${...}` */
    sp.deferred = p->deferred;   /* and its reports join the same list */
    ASTNode *expr = parse_expr(&sp);
    if (sp.had_error) { p->had_error = true; return NULL; }
    if (sp.current.kind != TOKEN_EOF || expr == NULL) {
        parser_report(p, at, "invalid interpolation expression");
        p->had_error = true;
        return NULL;
    }
    return expr;
}

ASTNode *parse_string(Parser *p) {
    Token t = p->previous;
    if (!contains_interpolation(t)) {
        return make_string_literal(p, t, t.start + 1, t.length >= 2 ? t.length - 2 : 0);
    }

    ASTNode *node = ast_node_new(p->arena, AST_INTERPOLATED_STRING, t);
    node->as.interpolated.parts = arena_array_new(p->arena, sizeof(ASTNode *));

    const char *src = t.start + 1;
    size_t n = t.length >= 2 ? t.length - 2 : 0;
    size_t seg = 0;
    size_t i = 0;
    while (i < n) {
        if (src[i] == '\\' && i + 1 < n) { i += 2; continue; }
        if (src[i] != '$' || i + 1 >= n || src[i + 1] != '{') { i++; continue; }

        if (i > seg) {
            ASTNode *lit = make_string_literal(p, t, src + seg, i - seg);
            array_push(node->as.interpolated.parts, &lit);
        }

        const char *body = src + i + 2;
        /* No `bad` out-param here: the lexer scans the same text with the same
           helper, so it has already reported a stray backslash. */
        const char *close = interp_body_end(body, src + n, NULL);
        if (!close) {
            parser_report(p, t, "unterminated '${' in string");
            p->had_error = true;
            return node;
        }

        ASTNode *expr = parse_interp_expr(p, t, body, (size_t)(close - body));
        if (expr) array_push(node->as.interpolated.parts, &expr);
        i = (size_t)(close - src) + 1;
        seg = i;
    }

    if (n > seg) {
        ASTNode *lit = make_string_literal(p, t, src + seg, n - seg);
        array_push(node->as.interpolated.parts, &lit);
    }
    return node;
}

/* ------------------------------------------------------------------ */
/* Expressions (precedence climbing)                                  */
/* ------------------------------------------------------------------ */

static ASTNode *parse_expr(Parser *p);
static ASTNode *parse_stmt(Parser *p);
static ASTNode *parse_block(Parser *p);
static ASTNode *parse_type_ref(Parser *p);
static ASTNode *try_parse_func_literal(Parser *p);
static ASTNode *try_parse_type_alias(Parser *p);
static ASTNode *parse_extern_def(Parser *p);
static ASTNode *parse_extern_signature(Parser *p, Token start);



/* primary ::= INT | STRING | NAME | '(' expr ')' | '{' ... '}' */
static ASTNode *make_binary(Parser *p, ASTNode *left, Token op, ASTNode *right) {
    ASTNode *node = ast_node_new(p->arena, AST_BINARY_EXPR, op);
    node->as.binary.left = left;
    node->as.binary.op = op;
    node->as.binary.right = right;
    return node;
}
/* Regex sugar stays an ordinary call throughout checking and code generation.
   Its source token lets source emission preserve the literal/operator. */
static ASTNode *regex_call(Parser *p, Token source, const char *method) {
    ASTNode *path = ast_node_new(p->arena, AST_PATH, source);
    path->as.path.parts = arena_array_new(p->arena, sizeof(PathSegment));
    PathSegment type = { "Regex", false, NULL, source };
    PathSegment member = { arena_strndup(p->arena, method, strlen(method)), true, NULL, source };
    array_push(path->as.path.parts, &type);
    array_push(path->as.path.parts, &member);
    ASTNode *call = ast_node_new(p->arena, AST_CALL, source);
    call->as.call.callee = path;
    call->as.call.args = arena_array_new(p->arena, sizeof(ASTNode *));
    return call;
}

static ASTNode *regex_text(Parser *p, Token source, const char *text, size_t len) {
    Token token = source;
    token.kind = TOKEN_STRING;
    ASTNode *s = ast_node_new(p->arena, AST_STRING_LITERAL, token);
    s->as.literal.value = arena_strndup(p->arena, text, len);
    s->as.literal.len = len;
    return s;
}

static ASTNode *parse_primary(Parser *p) {
    Token t = p->current;

    if (t.kind == TOKEN_SLASH || t.kind == TOKEN_SLASH_EQUAL) {
        t = scan_regex(p->lexer, t);
        p->current = t;
        if (t.kind == TOKEN_ERROR) {
            parser_report(p, t, "%s", t.message);
            advance(p);
            return NULL;
        }
        size_t closing = t.length - 1;
        while (closing > 0 && t.start[closing] != '/') closing--;
        ASTNode *call = regex_call(p, t, "literal");
        ASTNode *pattern = regex_text(p, t, t.start + 1, closing - 1);
        ASTNode *flags = regex_text(p, t, t.start + closing + 1, t.length - closing - 1);
        array_push(call->as.call.args, &pattern);
        array_push(call->as.call.args, &flags);
        advance(p);
        return call;
    }

    if (t.kind == TOKEN_NUMBER || t.kind == TOKEN_FLOAT) {
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_NUMBER_LITERAL, t);
        /* The lexer validated the digit separators; drop them so everything
           downstream sees a plain number. */
        char *text = arena_strndup(p->arena, t.start, t.length);
        strip_digit_separators(text, 0);
        node->as.literal.value = text;
        node->as.literal.len = strlen(text);
        return node;
    }

    if (t.kind == TOKEN_STRING) {
        advance(p);
        return parse_string(p);
    }

    if (t.kind == TOKEN_CHAR) {
        advance(p);
        return make_char_literal(p, t);
    }

    /* `$name` is an explicit global reference; the rest of the chain (`$x.y`,
       `$f()`, `$a[i]`) is parsed as usual by `parse_postfix`. */
    if (t.kind == TOKEN_DOLLAR) {
        advance(p);
        if (!check(p, TOKEN_IDENTIFIER)) {
            parser_report(p, p->current, "expected a name after '$', found %s",
                       token_kind_name(p->current.kind));
            p->had_error = true;
            return NULL;
        }
        Token name = p->current;
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_PATH, t);
        node->as.path.parts = arena_array_new(p->arena, sizeof(PathSegment));
        node->as.path.is_global = true;
        PathSegment seg = { arena_strndup(p->arena, name.start, name.length), false, NULL, name };
        array_push(node->as.path.parts, &seg);
        return node;
    }

    if (t.kind == TOKEN_IDENTIFIER) {
        if (is_keyword(t, "true") || is_keyword(t, "false")) {
            advance(p);
            ASTNode *node = ast_node_new(p->arena, AST_BOOL_LITERAL, t);
            node->as.literal.value = arena_strndup(p->arena, t.start, t.length);
            node->as.literal.len = t.length;
            return node;
        }
        /* `extern NAME(...)` is a native function declaration. */
        if (is_keyword(t, "extern")) {
            return parse_extern_def(p);
        }

        /* `null` is the one value with no data; it is a literal. */
        if (is_keyword(t, "null")) {
            advance(p);
            return ast_node_new(p->arena, AST_NULL, t);
        }

        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_PATH, t);
        node->as.path.parts = arena_array_new(p->arena, sizeof(PathSegment));
        PathSegment seg = { arena_strndup(p->arena, t.start, t.length), false, NULL, t };
        array_push(node->as.path.parts, &seg);
        return node;
    }

    if (t.kind == TOKEN_LEFT_PAREN) {
        /* Ambiguous: could be a function literal `(params) { ... }`
           or a parenthesised expression. Try the function literal first. */
        ASTNode *func = try_parse_func_literal(p);
        if (func) return func;

        advance(p);
        ASTNode *expr = parse_expr(p);
        expect(p, TOKEN_RIGHT_PAREN, "to close the group");
        return expr;
    }

    if (t.kind == TOKEN_LEFT_BRACE) {
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_TABLE_LITERAL, t);
        node->as.table.fields = arena_array_new(p->arena, sizeof(ASTNode *));
        skip_newlines(p);
        while (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF)) {
            int before = p->diag ? p->diag->error_count : 0;
            p->in_table_stmt = true;
            ASTNode *field = parse_stmt(p);
            if (field) {
                /* A table body holds member forms only (`docs/grammar.md`):
                   `name = value`, `Type name = value`, the static
                   `::name = value`, and the initializer
                   `member.member = value`, and member enum declarations.
                   A bare expression or any other
                   statement used to be passed on for sema to complain about;
                   it is a parse mistake. */
                bool member_form =
                    field->kind == AST_ASSIGN || field->kind == AST_BIND ||
                    field->kind == AST_MEMBER_ASSIGN || field->kind == AST_ENUM_DEF;
                if (member_form) {
                    array_push(node->as.table.fields, &field);
                } else {
                    parser_report(p, field->token,
                                  "expected 'name = value', 'Type name = value', "
                                  "'::name = value' or 'member.member = value' "
                                  "in a table member");
                }
            }
            if (p->diag && p->diag->error_count > before) synchronize(p);
            skip_terminators(p);
        }
        expect(p, TOKEN_RIGHT_BRACE, "to close the table literal");
        return node;
    }

    if (t.kind == TOKEN_LEFT_BRACKET) {
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_ARRAY_LITERAL, t);
        node->as.array.elements = arena_array_new(p->arena, sizeof(ASTNode *));
        node->as.array.repeat = NULL;
        node->as.array.count_expr = NULL;
        if (!check(p, TOKEN_RIGHT_BRACKET) && !check(p, TOKEN_EOF)) {
            /* Elements are expressions, not statements: `[x = 1]` used to
               parse and then be dropped silently. */
            ASTNode *first = parse_expr(p);
            /* `[expr; n]` is n copies of expr. */
            if (match(p, TOKEN_SEMICOLON)) {
                node->as.array.repeat = first;
                node->as.array.count_expr = parse_expr(p);
                expect(p, TOKEN_RIGHT_BRACKET, "to close the repeat literal");
                return node;
            }
            if (first) array_push(node->as.array.elements, &first);
            while (match(p, TOKEN_COMMA)) {
                ASTNode *elem = parse_expr(p);
                if (elem) array_push(node->as.array.elements, &elem);
            }
        }
        expect(p, TOKEN_RIGHT_BRACKET, "to close the array literal");
        return node;
    }

    if (t.kind == TOKEN_COLON_COLON) {
        parser_report(p, t,
                   "'::' cannot start an expression; reference a static member "
                   "with 'Type::name'");
        p->had_error = true;
        advance(p);
        return NULL;
    }

    /* Error: unexpected token. Consume it to make progress. A bad character
       was already named by the lexer (`advance` reports TOKEN_ERROR), so it
       is not reported twice. */
    if (t.kind != TOKEN_ERROR) parser_report(p, t, "unexpected %s", token_kind_name(t.kind));
    advance(p);
    return NULL;
}

/* `Name<...>` in an expression: type arguments are kept only when the closing
   `>` is followed by `::` (static access) or `(` (a call). Parsed speculatively
   so a comparison chain such as `a < b` is untouched; `> ::` is a syntax error
   today, so committing on `::` reinterprets nothing. The arguments attach to the
   last segment: `Box<int>()` names a type, `xs.map<int>(f)` a generic method. */


static void try_expression_type_args(Parser *p, ASTNode *left) {
    if (!left || left->kind != AST_PATH || left->as.path.is_global) return;
    if (array_length(left->as.path.parts) == 0 || !check(p, TOKEN_LT)) return;
    ParserState st = save_state(p);
    bool saved_quiet = p->quiet;
    p->quiet = true;
    PathSegment *seg = (PathSegment *)array_get(left->as.path.parts,
                                                array_length(left->as.path.parts) - 1);
    parse_type_args(p, seg);
    bool method_value = array_length(left->as.path.parts) > 1 && !seg->is_static &&
        (p->current.line > p->previous.line || check(p, TOKEN_NEWLINE) || check(p, TOKEN_SEMICOLON) || check(p, TOKEN_EOF) ||
         check(p, TOKEN_COMMA) || check(p, TOKEN_RIGHT_PAREN) || check(p, TOKEN_RIGHT_BRACE) || check(p, TOKEN_RIGHT_BRACKET));
    bool committed = seg->type_args &&
                     (check(p, TOKEN_COLON_COLON) || check(p, TOKEN_LEFT_PAREN) || method_value);
    p->quiet = saved_quiet;
    if (!committed) {
        seg->type_args = NULL;
        restore_state(p, st);   /* drops the guess's deferred reports */
    } else {
        parser_flush(p);
    }
}
/* postfix ::= primary { '.' NAME | '::' NAME | '(' args ')' | '[' expr ']' } */
static ASTNode *parse_postfix(Parser *p) {
    ASTNode *left = parse_primary(p);

    /* A function literal is a closed primary: it does not take postfix
       member access. A following `::` therefore starts a new statement
       (a static member of the enclosing scope), not a postfix chain. */
    if (left && left->kind == AST_FUNC_LITERAL) return left;

    /* `Name<...>` in an expression (see `try_expression_type_args`). */
    try_expression_type_args(p, left);

    for (;;) {
        if (check(p, TOKEN_DOT) || check(p, TOKEN_COLON_COLON)) {
            bool is_static = check(p, TOKEN_COLON_COLON);
            advance(p);
            Token name = p->current;
            if (!is_member_name(name)) {
                parser_report(p, name, "expected a member name after '%s'",
                              is_static ? "::" : ".");
                break;
            }
            advance_member_name(p, &name);
            if (left && left->kind == AST_PATH) {
                PathSegment seg = { member_name_text(p, name), is_static, NULL, name };
                array_push(left->as.path.parts, &seg);
                /* `xs.map<int>(f)`: the arguments follow the last segment. */
                try_expression_type_args(p, left);
            } else if (left) {
                /* Member access on a non-path expression, e.g. `1.to_str`. */
                ASTNode *node = ast_node_new(p->arena, AST_MEMBER_ACCESS, name);
                node->as.member_access.object = left;
                node->as.member_access.member = member_name_text(p, name);
                node->as.member_access.member_tok = name;
                node->as.member_access.is_static = is_static;
                left = node;
            }
        } else if (match(p, TOKEN_LEFT_PAREN)) {
            ASTNode *node = ast_node_new(p->arena, AST_CALL, p->previous);
            node->as.call.callee = left;
            node->as.call.args = arena_array_new(p->arena, sizeof(ASTNode *));
            while (!check(p, TOKEN_RIGHT_PAREN) && !check(p, TOKEN_EOF)) {
                ASTNode *arg = parse_pack_suffix(p, parse_expr(p));
                if (arg) array_push(node->as.call.args, &arg);
                if (!match(p, TOKEN_COMMA)) break; /* trailing comma allowed */
            }
            expect(p, TOKEN_RIGHT_PAREN, "to close the argument list");
            left = node;
        } else if (match(p, TOKEN_LEFT_BRACKET)) {
            if (check(p, TOKEN_RIGHT_BRACKET)) {
                /* `xs[]`: an empty index. Report once and read the target on
                   its own — with a parse error the AST is never checked, and
                   no node is left with a missing index. */
                parser_report(p, p->current, "expected an expression in the index");
                advance(p);
            } else {
                ASTNode *node = ast_node_new(p->arena, AST_INDEX, p->previous);
                node->as.index.target = left;
                node->as.index.index = parse_expr(p);
                expect(p, TOKEN_RIGHT_BRACKET, "to close the index");
                left = node;
            }
        } else {
            break;
        }
    }

    return left;
}

/* The `op=` spelling for an operator that cannot start an expression, or NULL.
   `x =* 2` is a compound assignment typed the wrong way around. */
static const char *compound_assignment_spelling(TokenKind kind) {
    switch (kind) {
        case TOKEN_STAR:        return "*=";
        case TOKEN_SLASH:       return "/=";
        case TOKEN_PERCENT:     return "%=";
        case TOKEN_AMP:         return "&=";
        case TOKEN_PIPE:        return "|=";
        case TOKEN_CARET:       return "^=";
        case TOKEN_SHIFT_LEFT:  return "<<=";
        case TOKEN_SHIFT_RIGHT: return ">>=";
        default:                return NULL;
    }
}

/* True when the current token starts right where the previous one ended, so
   `=-1` (adjacent) can be told from `= -1` (spaced). */
static bool tokens_touch(const Parser *p) {
    return p->previous.start && p->current.start &&
           p->current.start == p->previous.start + p->previous.length;
}

/* `- - - x` recurses here rather than through `parse_expr`, so this path
   carries the guard too. */
static ASTNode *parse_unary_inner(Parser *p);
static ASTNode *parse_unary(Parser *p) {
    bool ok = enter_nested(p);
    ASTNode *node = ok ? parse_unary_inner(p) : NULL;
    leave_nested(p);
    return node;
}

/* unary ::= ( '-' | '~' | 'not' ) unary | postfix
   Unary '+' is not part of the language: `x =+ 1` would read as `= (+1)`,
   and `+=` is what such a line means. The same goes for the other reversed
   assignment spellings (`=*`, `=/`, ...): no operator but `-` can start an
   expression, and `=-` is flagged because `-=` is almost always meant. */
static bool move_prefix(Parser *p) {
    if (!is_keyword(p->current, "move")) return false;
    Lexer look = *p->lexer;
    Token next = scan_token(&look);
    if (next.kind == TOKEN_IDENTIFIER || next.kind == TOKEN_DOLLAR) return true;
    return next.kind == TOKEN_LEFT_PAREN && next.start > p->current.start + p->current.length;
}

static ASTNode *parse_unary_inner(Parser *p) {
    /* A typed reference construction is a generic call, while `ref value`
       remains the address-taking prefix operator. */
    if (is_keyword(p->current, "ref")) {
        Lexer look = *p->lexer;
        if (scan_token(&look).kind == TOKEN_LT) return parse_postfix(p);
    }
    if (check(p, TOKEN_MINUS) && p->previous.kind == TOKEN_EQUAL && tokens_touch(p)) {
        if (!p->quiet)
            diag_warning(p->diag, p->current,
                         "'=-' assigns the negation; to subtract in place, write '-='");
    }
    if (check(p, TOKEN_PLUS)) {
        parser_report(p, p->current,
                      p->previous.kind == TOKEN_EQUAL
                          ? "'+' cannot start an expression; did you mean '+='?"
                          : "'+' cannot start an expression");
        advance(p);
        return parse_unary(p);
    }
    const char *compound = compound_assignment_spelling(p->current.kind);
    if (compound && !check(p, TOKEN_SLASH)) {
        if (p->previous.kind == TOKEN_EQUAL)
            parser_report(p, p->current,
                          "%s cannot start an expression; did you mean '%s'?",
                          token_kind_name(p->current.kind), compound);
        else
            parser_report(p, p->current, "%s cannot start an expression",
                          token_kind_name(p->current.kind));
        advance(p);
        return parse_unary(p);
    }
    if (check(p, TOKEN_MINUS) || check(p, TOKEN_TILDE) ||
        is_keyword(p->current, "not") || is_keyword(p->current, "ref") || move_prefix(p)) {
        Token op = p->current;
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_UNARY_EXPR, op);
        node->as.unary.op = op;
        node->as.unary.operand = parse_unary(p);
        return node;
    }
    return parse_postfix(p);
}

/* sum ::= term { ( '+' | '-' ) term } */
static ASTNode *parse_term(Parser *p);
static ASTNode *parse_sum(Parser *p) {
    ASTNode *left = parse_term(p);
    while (check(p, TOKEN_PLUS) || check(p, TOKEN_MINUS)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_term(p));
    }
    return left;
}

/* term ::= unary { ( '*' | '/' | '%' ) unary } */


static ASTNode *parse_term(Parser *p) {
    ASTNode *left = parse_unary(p);
    while (check(p, TOKEN_STAR) || check(p, TOKEN_SLASH) || check(p, TOKEN_PERCENT)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_unary(p));
    }
    return left;
}
/* shift ::= sum { ( '<<' | '>>' ) sum } */
static ASTNode *parse_shift(Parser *p) {
    ASTNode *left = parse_sum(p);
    while (check(p, TOKEN_SHIFT_LEFT) || check(p, TOKEN_SHIFT_RIGHT)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_sum(p));
    }
    return left;
}

/* The bitwise levels sit tighter than comparisons (Rust-style), so
   `flags & MASK != 0` is `(flags & MASK) != 0`, not C's `flags & (MASK != 0)`. */
static ASTNode *parse_bitand(Parser *p) {
    ASTNode *left = parse_shift(p);
    while (check(p, TOKEN_AMP)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_shift(p));
    }
    return left;
}

static ASTNode *parse_bitxor(Parser *p) {
    ASTNode *left = parse_bitand(p);
    while (check(p, TOKEN_CARET)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_bitand(p));
    }
    return left;
}

static ASTNode *parse_bitor(Parser *p) {
    ASTNode *left = parse_bitxor(p);
    while (check(p, TOKEN_PIPE)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_bitxor(p));
    }
    return left;
}

/* cmp ::= bitor [ ( '==' | '!=' | '<' | '>' | '<=' | '>=' ) bitor ] */
static ASTNode *parse_cmp(Parser *p) {
    ASTNode *left = parse_bitor(p);
    if (check(p, TOKEN_REGEX_MATCH)) {
        Token op = p->current;
        advance(p);
        ASTNode *right = parse_bitor(p);
        if (!left || !right) return NULL;
        ASTNode *call = regex_call(p, op, "test");
        array_push(call->as.call.args, &left);
        array_push(call->as.call.args, &right);
        return call;
    }
    if (check(p, TOKEN_EQUAL_EQUAL) || check(p, TOKEN_BANG_EQUAL) ||
        check(p, TOKEN_LT) || check(p, TOKEN_GT) ||
        check(p, TOKEN_LESS_EQUAL) || check(p, TOKEN_GREATER_EQUAL)) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_bitor(p));
    }
    return left;
}

/* and ::= cmp { 'and' cmp } */
static ASTNode *parse_and(Parser *p) {
    ASTNode *left = parse_cmp(p);
    while (is_keyword(p->current, "and")) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_cmp(p));
    }
    return left;
}

/* or ::= and { 'or' and } */
static ASTNode *parse_or(Parser *p) {
    ASTNode *left = parse_and(p);
    while (is_keyword(p->current, "or")) {
        Token op = p->current;
        advance(p);
        left = make_binary(p, left, op, parse_and(p));
    }
    return left;
}

static ASTNode *parse_expr(Parser *p) {
    bool ok = enter_nested(p);
    ASTNode *node = ok ? parse_or(p) : NULL;
    if (ok && match(p, TOKEN_QUESTION)) {
        ASTNode *conditional = ast_node_new(p->arena, AST_CONDITIONAL_EXPR, p->previous);
        conditional->as.conditional.cond = node;
        conditional->as.conditional.then_expr = parse_expr(p);
        expect(p, TOKEN_COLON, "in a conditional expression");
        conditional->as.conditional.else_expr = parse_expr(p);
        node = conditional;
    }
    leave_nested(p);
    return node;
}

/* ------------------------------------------------------------------ */
/* Statements                                                         */
/* ------------------------------------------------------------------ */

/* Mixed inline fields use the same type/name spelling as parameters. */
static TokenKind token_after_paren(Parser *p, Token open);

/* Recognize a declaration modifier without reserving an identifier. In a
   struct, `private name` can still name a field whose type is called private. */
static bool take_private_modifier(Parser *p, bool struct_field) {
    if (!is_keyword(p->current, "private")) return false;
    ParserState st = save_state(p);
    Token word = p->current;
    advance(p);
    bool modifier = false;
    if (check(p, TOKEN_IDENTIFIER)) {
        advance(p);
        modifier = !check(p, TOKEN_EQUAL);
        if (struct_field && (check(p, TOKEN_NEWLINE) || check(p, TOKEN_SEMICOLON) ||
                             check(p, TOKEN_RIGHT_BRACE))) modifier = false;
    } else if (check(p, TOKEN_COLON_COLON) && p->current.start > word.start + word.length) {
        advance(p);
        if (is_member_name(p->current)) {
            advance(p);
            modifier = check(p, TOKEN_DECLARE) || check(p, TOKEN_EQUAL);
        }
    } else if (check(p, TOKEN_LEFT_PAREN)) {
        modifier = token_after_paren(p, p->current) == TOKEN_ARROW;
    } else if (check(p, TOKEN_LEFT_BRACKET)) {
        advance(p);
        modifier = match(p, TOKEN_RIGHT_BRACKET) && check(p, TOKEN_DECLARE);
    }
    restore_state(p, st);
    if (modifier) advance(p);
    return modifier;
}

static ASTNode *try_parse_explicit_bind(Parser *p, bool in_table);

static Array *parse_packed_fields(Parser *p, ASTNode **body) {
    expect(p, TOKEN_LEFT_BRACE, "to open the struct fields");
    Array *fields = arena_array_new(p->arena, sizeof(ASTNode *));
    skip_terminators(p);
    while (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF)) {
        bool privacy = take_private_modifier(p, true);
        ASTNode *member = NULL;
        if (check(p, TOKEN_COLON_COLON)) {
            p->in_table_stmt = true;
            member = parse_stmt(p);
        } else {
            member = try_parse_explicit_bind(p, true);
        }
        if (member) {
            if (member->kind != AST_MEMBER_ASSIGN || !member->as.member_assign.is_static) {
                parser_report(p, member->token, "struct fields use 'Type name'; only static members have initializers");
                return fields;
            }
            member->is_private = privacy;
            if (!*body) {
                *body = ast_node_new(p->arena, AST_TABLE_LITERAL, member->token);
                (*body)->as.table.fields = arena_array_new(p->arena, sizeof(ASTNode *));
            }
            array_push((*body)->as.table.fields, &member);
            skip_terminators(p);
            continue;
        }
        ASTNode *type = parse_type_ref(p);
        if (!type || !check(p, TOKEN_IDENTIFIER)) {
            parser_report(p, p->current, "expected 'Type name' in a struct field");
            p->had_error = true;
            return fields;
        }
        Token name = p->current;
        advance(p);
        ASTNode *field = ast_node_new(p->arena, AST_PARAM, name);
        field->is_private = privacy;
        field->as.param.type = type;
        field->as.param.name = arena_strndup(p->arena, name.start, name.length);
        array_push(fields, &field);
        if (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_NEWLINE) &&
            !check(p, TOKEN_SEMICOLON)) {
            parser_report(p, p->current, "expected a newline or ';' after the struct field");
            p->had_error = true;
            return fields;
        }
        skip_terminators(p);
    }
    expect(p, TOKEN_RIGHT_BRACE, "to close the struct fields");
    return fields;
}

/* Try to parse an explicit binding: `Type name = value`.
   Distinguished from `name = value` by the extra identifier. A `(` can start a
   function type (`(int) -> int f = ...`), so it is tried too; the guess is
   restored if it does not pan out. */
static ASTNode *try_parse_explicit_bind(Parser *p, bool in_table) {
    if (!check(p, TOKEN_IDENTIFIER) && !check(p, TOKEN_LEFT_PAREN)) return NULL;

    ParserState s = save_state(p);
    bool saved_quiet = p->quiet;
    size_t deferred_before = p->deferred ? array_length(p->deferred) : 0;
    p->quiet = true;   /* a failed guess must not report diagnostics */
    ASTNode *type = parse_type_ref(p);
    p->quiet = saved_quiet;
    bool clean = (p->deferred ? array_length(p->deferred) : 0) == deferred_before;
    if (in_table && type && check(p, TOKEN_COLON_COLON)) {
        advance(p);
        Token name = p->current;
        if (is_member_name(name)) {
            advance_member_name(p, &name);
            if (match(p, TOKEN_EQUAL)) {
                ASTNode *node = ast_node_new(p->arena, AST_MEMBER_ASSIGN, name);
                node->as.member_assign.member = member_name_text(p, name);
                node->as.member_assign.member_tok = name;
                node->as.member_assign.declared_type = type;
                node->as.member_assign.value = parse_expr(p);
                node->as.member_assign.is_static = true;
                node->as.member_assign.is_declaration = true;
                parser_flush(p);
                return node;
            }
        }
        restore_state(p, s);
        return NULL;
    }
    if (!type || !check(p, TOKEN_IDENTIFIER)) {
        restore_state(p, s);
        return NULL;
    }

    Token name = p->current;
    advance(p);
    if (!match(p, TOKEN_EQUAL)) {
        /* A near miss: `Type name` with no `=`. Reported at once — `x` then
           `y` is no longer a reading (see parse_stmt). Only a guess that
           parsed cleanly counts: `items[i] = x` makes the type parse report
           (an `i` is not a length), and that reading is the expression, not
           a binding. */
        if (clean) {
            p->near_miss_tok = name;
            p->near_miss_msg = in_table
                ? "expected 'name = value' or 'Type name = value' in a table member"
                : "expected '=' after the name (an explicit binding is 'Type name = value')";
        }
        restore_state(p, s);
        return NULL;
    }

    ASTNode *value = parse_expr(p);
    ASTNode *node = ast_node_new(p->arena, AST_BIND, name);
    node->as.bind.type = type;
    node->as.bind.name = arena_strndup(p->arena, name.start, name.length);
    node->as.bind.value = value;
    parser_flush(p);   /* a committed guess surfaces what it suppressed */
    return node;
}

/* The guard also advances a token: a caller's loop that gets NULL must not
   spin on the token that overflowed. */
static ASTNode *parse_stmt_inner(Parser *p);
/* A one-segment path node for `name`, the way `parse_primary` builds one. */
static ASTNode *make_name_path(Parser *p, Token name) {
    ASTNode *node = ast_node_new(p->arena, AST_PATH, name);
    node->as.path.parts = arena_array_new(p->arena, sizeof(PathSegment));
    PathSegment seg = { member_name_text(p, name), false, NULL, name };
    array_push(node->as.path.parts, &seg);
    return node;
}

static ASTNode *parse_stmt(Parser *p) {
    if (!enter_nested(p)) {
        leave_nested(p);
        advance(p);
        return NULL;
    }
    bool privacy = take_private_modifier(p, false);
    bool overriding = is_keyword(p->current, "override");
    if (overriding) {
        ParserState st = save_state(p);
        advance(p);
        overriding = check(p, TOKEN_IDENTIFIER) || check(p, TOKEN_LEFT_BRACKET);
        restore_state(p, st);
        if (overriding) advance(p);
    }
    ASTNode *node = parse_stmt_inner(p);
    if (node) node->is_override = overriding;
    if (node && privacy) {
        node->is_private = true;
        bool decl = node->kind == AST_BIND || node->kind == AST_TYPE_DEF ||
                    node->kind == AST_PACKED_DEF || node->kind == AST_ENUM_DEF ||
                    (node->kind == AST_ASSIGN && node->as.assign.is_declaration) ||
                    (node->kind == AST_MEMBER_ASSIGN && node->as.member_assign.is_declaration);
        if (!decl) parser_report(p, node->token, "'private' requires a member declaration");
    }
    leave_nested(p);
    return node;
}

static ASTNode *parse_stmt_inner(Parser *p) {
    bool in_table = p->in_table_stmt;   /* a table field, for this call only */
    p->in_table_stmt = false;
    p->near_miss_msg = NULL;            /* no stale near miss from a failed guess */

    /* An instance indexing method in a type body: `[] = (K key) -> V { ... }`.
       Outside this declaration, `[]` keeps its array-literal meaning. */
    if (in_table && check(p, TOKEN_LEFT_BRACKET)) {
        ParserState st = save_state(p);
        Token name = p->current;
        advance(p);
        if (check(p, TOKEN_RIGHT_BRACKET)) {
            name.length = (size_t)(p->current.start + p->current.length - name.start);
            advance(p);
            if (match(p, TOKEN_DECLARE)) {
                ASTNode *node = ast_node_new(p->arena, AST_ASSIGN, name);
                node->as.assign.is_declaration = true;
                node->as.assign.target = make_name_path(p, name);
                node->as.assign.value = parse_expr(p);
                return node;
            }
        }
        restore_state(p, st);
    }

    /* Static member declaration inside a table literal: `::name = value` */
    if (check(p, TOKEN_COLON_COLON)) {
        Token t = p->current;
        advance(p);
        Token name = p->current;
        if (!is_member_name(name)) {
            parser_report(p, name, "expected a member name after '::'");
            return NULL;
        }
        advance_member_name(p, &name);
        bool declaration = match(p, TOKEN_DECLARE);
        if (!declaration && !match(p, TOKEN_EQUAL)) {
            parser_report(p, p->current,
                          "expected '=' after static member name (to reference a static "
                          "member use 'Type::name'), found %s",
                          token_kind_name(p->current.kind));
            return NULL;
        }
        ASTNode *value = parse_expr(p);
        ASTNode *node = ast_node_new(p->arena, AST_MEMBER_ASSIGN, t);
        node->as.member_assign.target = NULL;
        node->as.member_assign.member = member_name_text(p, name);
        node->as.member_assign.member_tok = name;
        node->as.member_assign.value = value;
        node->as.member_assign.is_static = true;
        node->as.member_assign.is_declaration = declaration;
        return node;
    }

    /* use "path" */
    if (is_keyword(p->current, "use")) {
        Token t = p->current;
        advance(p);
        if (!check(p, TOKEN_STRING)) {
            parser_report(p, p->current, "expected a string after 'use', found %s",
                       token_kind_name(p->current.kind));
            p->had_error = true;
            return NULL;
        }
        Token path = p->current;
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_USE, t);
        /* Strip the surrounding quotes from the string token. */
        node->as.use.path = arena_strndup(p->arena, path.start + 1, path.length - 2);
        return node;
    }

    /* if expr block [ else ( if ... | block ) ] */
    if (is_keyword(p->current, "if")) {
        Token t = p->current;
        advance(p);
        ASTNode *cond = parse_expr(p);
        ASTNode *then_branch = parse_block(p);
        ASTNode *else_branch = NULL;
        skip_newlines(p);
        if (is_keyword(p->current, "else")) {
            advance(p);
            if (is_keyword(p->current, "if")) {
                else_branch = parse_stmt(p); /* else if */
            } else {
                else_branch = parse_block(p);
            }
        }
        ASTNode *node = ast_node_new(p->arena, AST_IF, t);
        node->as.if_stmt.cond = cond;
        node->as.if_stmt.then_branch = then_branch;
        node->as.if_stmt.else_branch = else_branch;
        return node;
    }

    /* while expr block */
    if (is_keyword(p->current, "while")) {
        Token t = p->current;
        advance(p);
        ASTNode *cond = parse_expr(p);
        ASTNode *body = parse_block(p);
        ASTNode *node = ast_node_new(p->arena, AST_WHILE, t);
        node->as.while_stmt.cond = cond;
        node->as.while_stmt.body = body;
        return node;
    }

    /* for ( [init] ; [cond] ; [step] ) block — C-style. Every header part is
       optional: `for (;;)` is an unbounded loop (Decision 5). */
    if (is_keyword(p->current, "for")) {
        Token t = p->current;
        advance(p);
        expect(p, TOKEN_LEFT_PAREN, "after 'for'");
        ASTNode *init = check(p, TOKEN_SEMICOLON) ? NULL : parse_stmt(p);
        expect(p, TOKEN_SEMICOLON, "after the for-loop initializer");
        ASTNode *cond = check(p, TOKEN_SEMICOLON) ? NULL : parse_expr(p);
        expect(p, TOKEN_SEMICOLON, "after the for-loop condition");
        ASTNode *step = check(p, TOKEN_RIGHT_PAREN) ? NULL : parse_stmt(p);
        expect(p, TOKEN_RIGHT_PAREN, "to close the for-loop header");
        ASTNode *body = parse_block(p);
        ASTNode *node = ast_node_new(p->arena, AST_FOR, t);
        node->as.for_stmt.init = init;
        node->as.for_stmt.cond = cond;
        node->as.for_stmt.step = step;
        node->as.for_stmt.body = body;
        return node;
    }

    /* switch expr { case value block ... default block } — no fallthrough. */
    if (is_keyword(p->current, "switch")) {
        Token t = p->current;
        advance(p);
        ASTNode *expr = parse_expr(p);
        skip_newlines(p);
        expect(p, TOKEN_LEFT_BRACE, "to open the switch body");
        ASTNode *node = ast_node_new(p->arena, AST_SWITCH, t);
        node->as.switch_stmt.expr = expr;
        node->as.switch_stmt.cases = arena_array_new(p->arena, sizeof(ASTNode *));
        node->as.switch_stmt.default_body = NULL;
        skip_terminators(p);
        while (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF)) {
            if (is_keyword(p->current, "case")) {
                Token ct = p->current;
                advance(p);
                ASTNode *value = parse_expr(p);
                ASTNode *range_hi = NULL;
                if (match(p, TOKEN_DOT_DOT)) range_hi = parse_expr(p);
                ASTNode *guard = NULL;
                if (is_keyword(p->current, "if")) {
                    advance(p);
                    guard = parse_expr(p);
                }
                ASTNode *body = parse_block(p);
                ASTNode *c = ast_node_new(p->arena, AST_CASE, ct);
                c->as.case_stmt.value = value;
                c->as.case_stmt.range_hi = range_hi;
                c->as.case_stmt.guard = guard;
                c->as.case_stmt.body = body;
                array_push(node->as.switch_stmt.cases, &c);
            } else if (is_keyword(p->current, "default")) {
                Token dt = p->current;
                advance(p);
                if (node->as.switch_stmt.default_body) {
                    parser_report(p, dt, "duplicate 'default' in a switch body");
                    p->had_error = true;
                }
                ASTNode *dbody = parse_block(p);
                if (!node->as.switch_stmt.default_body)
                    node->as.switch_stmt.default_body = dbody;
            } else {
                parser_report(p, p->current,
                           "expected 'case' or 'default' in a switch body, found %s",
                           token_kind_name(p->current.kind));
                p->had_error = true;
                advance(p);
            }
            skip_terminators(p);
        }
        expect(p, TOKEN_RIGHT_BRACE, "to close the switch body");
        return node;
    }

    /* return [ expr ] */
    if (is_keyword(p->current, "return")) {
        Token t = p->current;
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_RETURN, t);
        node->as.ret.value = NULL;
        if (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF) &&
            !check(p, TOKEN_NEWLINE)) {

            node->as.ret.value = parse_expr(p);
        }
        return node;
    }

    /* break */
    if (is_keyword(p->current, "break")) {
        Token t = p->current;
        advance(p);
        return ast_node_new(p->arena, AST_BREAK, t);
    }

    /* continue */
    if (is_keyword(p->current, "continue")) {
        Token t = p->current;
        advance(p);
        return ast_node_new(p->arena, AST_CONTINUE, t);
    }

    /* local [ Type ] name = value — declares in the current block scope. */
    if (is_keyword(p->current, "local")) {
        parser_report(p, p->current, "'local' was removed; use 'name := value' or 'Type name = value'");
        synchronize(p);
        return NULL;
    }

    /* `extern NAME(...)` — a native declaration. Tried before the binding
       guess: `extern f() -> R` has the shape of `Type name` without `=`, and
       only parsed through the expression fallback because of it. */
    if (is_keyword(p->current, "extern")) return parse_extern_def(p);

    /* `type Name [<T, ...>] = { ... }` defines a nominal type. A type reference
       on the right declares an alias, or a packed definition when
       the right side is `struct BASE[N]`. The keyword-free form
       (`Name = (T) -> R`) stays. A `type` that is not followed by a name is a
       plain name (`type = 5`), so the trial rewinds. */
    if (is_keyword(p->current, "type")) {
        ParserState st = save_state(p);
        advance(p);
        if (!check(p, TOKEN_IDENTIFIER)) {
            restore_state(p, st);
        } else {
            Token name = p->current;
            advance(p);
            bool has_pack = false;
            Array *params = check(p, TOKEN_LT) ? parse_type_params(p, &has_pack) : NULL;
            ASTNode *super_type = NULL;
            if (is_keyword(p->current, "extends")) {
                advance(p);
                super_type = parse_type_ref(p);
            }
            if (!params && !super_type && (check(p, TOKEN_NEWLINE) || check(p, TOKEN_SEMICOLON) || check(p, TOKEN_EOF) || check(p, TOKEN_RIGHT_BRACE))) {
                ASTNode *decl = ast_node_new(p->arena, AST_TYPE_ALIAS, name);
                decl->as.type_alias.name = arena_strndup(p->arena, name.start, name.length);
                decl->as.type_alias.incomplete = true;
                return decl;
            }
            if (!match(p, TOKEN_EQUAL)) {
                parser_report(p, p->current,
                              "expected '=' after the type name, found %s",
                              token_kind_name(p->current.kind));
                p->had_error = true;
                return NULL;
            }
            if (check(p, TOKEN_LEFT_BRACE)) {
                ASTNode *body = parse_primary(p);
                ASTNode *node = ast_node_new(p->arena, AST_TYPE_DEF, st.cur_tok);
                node->as.type_def.target = make_name_path(p, name);
                node->as.type_def.body = body;
                node->as.type_def.type_params = params;
                node->has_type_pack = has_pack;
                node->as.type_def.super_type = super_type;
                return node;
            }
            if (super_type) {
                parser_report(p, p->current, "an inherited type requires a table body");
                return NULL;
            }
            if (is_keyword(p->current, "struct")) {
                Token pt = p->current;
                advance(p);
                if (params) {
                    parser_report(p, pt, "a struct type takes no type parameters");
                    p->had_error = true;
                    return NULL;
                }
                if (check(p, TOKEN_LEFT_BRACE)) {
                    ASTNode *node = ast_node_new(p->arena, AST_PACKED_DEF, pt);
                    node->as.packed_def.target = make_name_path(p, name);
                    node->as.packed_def.fields = parse_packed_fields(p, &node->as.packed_def.body);
                    return node;
                }
                ASTNode *typeref = parse_type_ref(p);
                if (!typeref || typeref->kind != AST_ARRAY_TYPE ||
                    !typeref->as.array_type.has_length) {
                    parser_report(p, pt, "expected 'BASE[N]' after 'struct', found %s",
                                  token_kind_name(p->current.kind));
                    p->had_error = true;
                    return NULL;
                }
                ASTNode *body = NULL;
                if (check(p, TOKEN_LEFT_BRACE)) body = parse_primary(p);
                ASTNode *node = ast_node_new(p->arena, AST_PACKED_DEF, pt);
                node->as.packed_def.target = make_name_path(p, name);
                node->as.packed_def.element = typeref->as.array_type.element;
                node->as.packed_def.count = typeref->as.array_type.length;
                node->as.packed_def.body = body;
                return node;
            }
            ASTNode *type = parse_type_ref(p);
            if (!type) {
                parser_report(p, p->current, "expected a type after '=', found %s",
                              token_kind_name(p->current.kind));
                p->had_error = true;
                return NULL;
            }
            ASTNode *alias = ast_node_new(p->arena, AST_TYPE_ALIAS, name);
            alias->as.type_alias.name = arena_strndup(p->arena, name.start, name.length);
            alias->as.type_alias.type = type;
            alias->as.type_alias.type_params = params;
            alias->has_type_pack = has_pack;
            return alias;
        }
    }

    /* Explicit binding: `Type name = value`. */
    ASTNode *explicit_bind = try_parse_explicit_bind(p, in_table);
    if (explicit_bind) return explicit_bind;

    /* A near miss — `Type name` with no `=` — is reported at once: two bare
       paths on one line are no longer a reading (`x` then `y` needs a
       separator, and the pair is almost always a binding missing its `=`). */
    Token nm_tok = p->near_miss_tok;
    const char *nm_msg = p->near_miss_msg;
    p->near_miss_msg = NULL;

    /* Function-type alias: `Name = <function type>`, or `Name<T> = ...` for a
       generic one (`plans/done/function_type_aliases.md`). */
    ASTNode *type_alias = try_parse_type_alias(p);
    if (type_alias) return type_alias;
    if (!nm_msg && p->near_miss_msg) {
        nm_tok = p->near_miss_tok;
        nm_msg = p->near_miss_msg;
        p->near_miss_msg = NULL;
    }
    if (nm_msg) {
        parser_report(p, nm_tok, "%s", nm_msg);
        synchronize(p);
        return NULL;
    }

    /* Otherwise: an expression, optionally followed by '=' (assignment). */
    ASTNode *expr = parse_expr(p);
    if (expr == NULL) return NULL;

    /* Compound assignment: `target op= value`. Sema rewrites it into an
       assignment whose value is `T::op=(target, value)` when the target's type
       defines that operator, else `target op value`. */
    if (check(p, TOKEN_PLUS_EQUAL) || check(p, TOKEN_MINUS_EQUAL) ||
        check(p, TOKEN_STAR_EQUAL) || check(p, TOKEN_SLASH_EQUAL) ||
        check(p, TOKEN_PERCENT_EQUAL) || check(p, TOKEN_AMP_EQUAL) ||
        check(p, TOKEN_PIPE_EQUAL) || check(p, TOKEN_CARET_EQUAL) ||
        check(p, TOKEN_SHIFT_LEFT_EQUAL) || check(p, TOKEN_SHIFT_RIGHT_EQUAL)) {
        Token op = p->current;
        advance(p);
        ASTNode *value = parse_expr(p);
        ASTNode *node = ast_node_new(p->arena, AST_COMPOUND_ASSIGN, expr->token);
        node->as.compound.target = expr;
        node->as.compound.op = op;
        node->as.compound.value = value;
        return node;
    }

    bool declaration = match(p, TOKEN_DECLARE);
    if (declaration || match(p, TOKEN_EQUAL)) {
        /* `name = <T, ...>(params) -> ret { ... }` defines a generic function
           (`plans/done/generics.md` Phase 7). */
        bool fn_has_pack = false;
        Array *fn_type_params = check(p, TOKEN_LT) ? parse_type_params(p, &fn_has_pack) : NULL;

        /* `name = type { ... }` defines a nominal obj type; `name = type<T>` a
           generic one (parsed here, resolved in `plans/done/generics.md` Phase 3). */
        if (is_keyword(p->current, "type")) {
            if (!declaration) parser_report(p, expr->token, "use ':=' to declare a type");
            Token t = p->current;
            advance(p);
            bool type_has_pack = false;
            Array *type_params = check(p, TOKEN_LT) ? parse_type_params(p, &type_has_pack) : NULL;
            ASTNode *super_type = NULL;
            if (is_keyword(p->current, "extends")) {
                advance(p);
                super_type = parse_type_ref(p);
            }
            if (!check(p, TOKEN_LEFT_BRACE)) {
                parser_report(p, p->current, "expected '{' after 'type', found %s",
                           token_kind_name(p->current.kind));
                p->had_error = true;
                return NULL;
            }
            ASTNode *body = parse_primary(p);
            ASTNode *node = ast_node_new(p->arena, AST_TYPE_DEF, t);
            node->as.type_def.target = expr;
            node->as.type_def.body = body;
            node->as.type_def.type_params = type_params;
            node->has_type_pack = type_has_pack;
            node->as.type_def.super_type = super_type;
            return node;
        }

        /* `name = enum { ... }` defines an enum type. */
        if (is_keyword(p->current, "enum")) {
            if (!declaration) parser_report(p, expr->token, "use ':=' to declare a type");
            Token t = p->current;
            advance(p);
            if (!check(p, TOKEN_LEFT_BRACE)) {
                parser_report(p, p->current, "expected '{' after 'enum', found %s",
                           token_kind_name(p->current.kind));
                p->had_error = true;
                return NULL;
            }
            advance(p); /* '{' */
            Array *items = arena_array_new(p->arena, sizeof(EnumItem));
            skip_newlines(p);
            while (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF)) {
                if (!check(p, TOKEN_IDENTIFIER)) {
                    parser_report(p, p->current,
                               "expected an enum constant name, found %s",
                               token_kind_name(p->current.kind));
                    p->had_error = true;
                    break;
                }
                Token name = p->current;
                advance(p);
                EnumItem item;
                item.name = arena_strndup(p->arena, name.start, name.length);
                item.value = NULL;
                item.auto_value = 0;
                item.tok = name;
                if (match(p, TOKEN_EQUAL)) {
                    item.value = parse_expr(p);
                }
                array_push(items, &item);
                match(p, TOKEN_COMMA); /* optional comma */
                skip_newlines(p);
            }
            expect(p, TOKEN_RIGHT_BRACE, "to close the enum");
            ASTNode *node = ast_node_new(p->arena, AST_ENUM_DEF, t);
            node->as.enum_def.target = expr;
            node->as.enum_def.items = items;
            return node;
        }

        /* `name = struct BASE[N] { ... }` defines a packed type. */
        if (is_keyword(p->current, "struct")) {
            if (!declaration) parser_report(p, expr->token, "use ':=' to declare a type");
            Token t = p->current;
            advance(p);
            if (check(p, TOKEN_LEFT_BRACE)) {
                ASTNode *node = ast_node_new(p->arena, AST_PACKED_DEF, t);
                node->as.packed_def.target = expr;
                node->as.packed_def.fields = parse_packed_fields(p, &node->as.packed_def.body);
                return node;
            }
            ASTNode *typeref = parse_type_ref(p);
            if (!typeref || typeref->kind != AST_ARRAY_TYPE ||
                !typeref->as.array_type.has_length) {
                parser_report(p, t, "expected 'BASE[N]' after 'struct', found %s",
                           token_kind_name(p->current.kind));
                p->had_error = true;
                return NULL;
            }
            ASTNode *body = NULL;
            if (check(p, TOKEN_LEFT_BRACE)) body = parse_primary(p);
            ASTNode *node = ast_node_new(p->arena, AST_PACKED_DEF, t);
            node->as.packed_def.target = expr;
            node->as.packed_def.element = typeref->as.array_type.element;
            node->as.packed_def.count = typeref->as.array_type.length;
            node->as.packed_def.body = body;
            return node;
        }

        ASTNode *value = parse_expr(p);

        if (value && value->kind == AST_EXTERN_BLOCK) {
            if (!declaration || fn_type_params || expr->kind != AST_PATH ||
                expr->as.path.is_global || array_length(expr->as.path.parts) != 1) {
                parser_report(p, expr->token, "a named extern block requires 'Name := extern ...'");
                return value;
            }
            PathSegment *name = array_get(expr->as.path.parts, 0);
            value->as.extern_block.name = name->name;
            value->token = name->tok;
            return value;
        }
        if (fn_type_params) {
            if (!value || value->kind != AST_FUNC_LITERAL) {
                parser_report(p, p->current,
                           "expected a function literal after the type parameters, found %s",
                           token_kind_name(p->current.kind));
                p->had_error = true;
                return NULL;
            }
            value->as.func.type_params = fn_type_params;
            value->has_type_pack = fn_has_pack;
        }

        if (expr->kind == AST_PATH && array_length(expr->as.path.parts) > 1) {
            /* Member assignment: target.member = value */
            PathSegment seg = { 0 };
            array_pop(expr->as.path.parts, &seg);
            ASTNode *node = ast_node_new(p->arena, AST_MEMBER_ASSIGN, expr->token);
            node->as.member_assign.target = expr;
            node->as.member_assign.member = seg.name ? seg.name : "unknown";
            node->as.member_assign.member_tok = seg.tok;
            node->as.member_assign.value = value;
            node->as.member_assign.is_static = seg.is_static;
            node->as.member_assign.is_declaration = declaration;
            return node;
        }

        if (expr->kind == AST_MEMBER_ACCESS) {
            /* Member assignment on a non-path target: `expr.member = value`. */
            ASTNode *node = ast_node_new(p->arena, AST_MEMBER_ASSIGN, expr->token);
            node->as.member_assign.target = expr->as.member_access.object;
            node->as.member_assign.member = expr->as.member_access.member;
            node->as.member_assign.member_tok = expr->as.member_access.member_tok;
            node->as.member_assign.value = value;
            node->as.member_assign.is_static = expr->as.member_access.is_static;
            node->as.member_assign.is_declaration = declaration;
            return node;
        }

        /* Simple assignment: name = value */
        ASTNode *node = ast_node_new(p->arena, AST_ASSIGN, expr->token);
        node->as.assign.target = expr;
        node->as.assign.value = value;
        node->as.assign.is_declaration = declaration;
        if (declaration && (expr->kind != AST_PATH || expr->as.path.is_global))
            parser_report(p, expr->token, "':=' requires a declaration name");
        return node;
    }

    return expr;
}

/* ------------------------------------------------------------------ */
/* Function literals                                                  */
/* ------------------------------------------------------------------ */

static void cache_paren(Parser *p, const char *at, TokenKind after) {
    if (!p->paren_cache) return;
    size_t slot = (size_t)(at - p->lexer->source) & (PAREN_CACHE - 1);
    p->paren_cache[slot].at = at;
    p->paren_cache[slot].after = after;
}

/* The kind of the token just after the `)` matching the `(` token `open`,
   or TOKEN_EOF when the parens never close. A function literal needs exactly
   this shape — a parameter list followed by `{`, or by `-> R {` — so asking
   first keeps nested groups linear: the trial would otherwise re-read its
   whole tail at every level, and `((((1))))` used to cost O(n^2). The scan is
   a flat token walk (no nodes, no diagnostics), and it caches the answer for
   every `(` it passes, so the deeper levels are answered from the cache. */
static TokenKind token_after_paren(Parser *p, Token open) {
    if (p->paren_cache) {
        size_t slot = (size_t)(open.start - p->lexer->source) & (PAREN_CACHE - 1);
        if (p->paren_cache[slot].at == open.start)
            return p->paren_cache[slot].after;
    }

    Lexer *l = p->lexer;
    Lexer saved = *l;
    Array *stack = p->scan_stack;
    array_set_length(stack, 0);
    const char *start = open.start;
    array_push(stack, &start);

    TokenKind after = TOKEN_EOF;
    const char *closed = NULL;
    for (;;) {
        Token t = scan_token(l);
        if (closed) {
            cache_paren(p, closed, t.kind);
            if (closed == open.start) { after = t.kind; break; }
            closed = NULL;
        }
        if (t.kind == TOKEN_EOF) break;
        if (t.kind == TOKEN_LEFT_PAREN) {
            array_push(stack, &t.start);
        } else if (t.kind == TOKEN_RIGHT_PAREN) {
            const char *at = NULL;
            if (array_pop(stack, &at)) closed = at;
        }
    }
    *l = saved;   /* only the lexer moved; `current`/`previous` are untouched */
    return after;
}

/* typeRef ::= qname [ '<' typeRef { ',' typeRef } '>' ] [ '[' NUMBER? ']' ]
             | '(' [ typeRef { ',' typeRef } ] ')' '->' typeRef   (a function type)

   Deliberately NOT parse_postfix: a type reference must not swallow calls,
   literals or `extern` declarations, or `try_parse_explicit_bind` would
   misread `extern foo()` as the type of a binding. */
/* Array type suffix: `T[n]` (fixed) or `T[]` (growable). Shared by the path and
   grouped-type readings so a parenthesized function type can be suffixed
   (`((int) -> int)[]`). */
/* Decode the length of a fixed array type: decimal, `0x` hex, `0b` binary,
   with `_` separators (the lexer validated them). Reports and yields 0 when a
   digit is out of range for the base or the value does not fit a size_t; the
   parse has failed either way, so the shape is still an array. */
static size_t parse_type_length(Parser *p, Token num) {
    const char *s = num.start;
    const char *end = num.start + num.length;
    unsigned base = 10;
    if (num.length > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    else if (num.length > 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) { base = 2; s += 2; }

    size_t value = 0;
    for (; s < end; s++) {
        if (*s == '_') continue;
        unsigned d;
        if (*s >= '0' && *s <= '9') d = (unsigned)(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = (unsigned)(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = (unsigned)(*s - 'A' + 10);
        else d = base;   /* not a digit at all */
        if (d >= base) {
            parser_report(p, num, "invalid array length");
            return 0;
        }
        if (value > (SIZE_MAX - d) / base) {
            parser_report(p, num, "array length is too large");
            return 0;
        }
        value = value * base + d;
    }
    return value;
}

static ASTNode *parse_type_suffix(Parser *p, ASTNode *element) {
    if (!check(p, TOKEN_LEFT_BRACKET)) return element;
    Token lb = p->current;
    advance(p);
    ASTNode *arr = ast_node_new(p->arena, AST_ARRAY_TYPE, lb);
    arr->as.array_type.element = element;
    arr->as.array_type.length = 0;
    arr->as.array_type.has_length = false;
    if (check(p, TOKEN_NUMBER)) {
        Token num = p->current;
        advance(p);
        arr->as.array_type.length = parse_type_length(p, num);
        arr->as.array_type.has_length = true;
    }
    expect(p, TOKEN_RIGHT_BRACKET, "to close the array type");
    return arr;
}

/* Types nest too: `((((int))))`, `Foo<Foo<Foo<...>>>`. */
static ASTNode *parse_type_ref_inner(Parser *p);

/* Contextual result contract; a type named `borrow` is still a normal type. */

static ASTNode *parse_type_ref(Parser *p) {
    bool ok = enter_nested(p);
    ASTNode *node = ok ? parse_type_ref_inner(p) : NULL;
    leave_nested(p);
    return parse_pack_suffix(p, node);
}

static ASTNode *parse_type_ref_inner(Parser *p) {
    /* Function type: `(T, U) -> R`. Parens not followed by an arrow group one
       type instead, so a function type can be parenthesized and suffixed. */
    if (check(p, TOKEN_LEFT_PAREN)) {
        Token lp = p->current;
        advance(p);
        ASTNode *node = ast_node_new(p->arena, AST_FUNC_TYPE, lp);
        node->as.func_type.params = arena_array_new(p->arena, sizeof(ASTNode *));
        node->as.func_type.param_moves = arena_array_new(p->arena, sizeof(bool));
        node->as.func_type.ret = NULL;
        bool saw_comma = false;
        if (!check(p, TOKEN_RIGHT_PAREN) && !check(p, TOKEN_EOF)) {
            for (;;) {
                bool owns = is_keyword(p->current, "move");
                if (owns) advance(p);
                ASTNode *pt = parse_type_ref(p);
                if (!pt) break;
                array_push(node->as.func_type.params, &pt);
                array_push(node->as.func_type.param_moves, &owns);
                if (!match(p, TOKEN_COMMA)) break;
                saw_comma = true;
            }
        }
        expect(p, TOKEN_RIGHT_PAREN, "to close the function type");
        if (!check(p, TOKEN_ARROW) && !saw_comma &&
            array_length(node->as.func_type.params) == 1) {
            /* No arrow: these parens grouped a single type. */
            ASTNode *inner = *(ASTNode **)array_get(node->as.func_type.params, 0);
            return parse_type_suffix(p, inner);
        }
        bool had_arrow = match(p, TOKEN_ARROW);
        if (!had_arrow)
            parser_report(p, p->current,
                          "expected '->' before the function type's return type, found %s",
                          token_kind_name(p->current.kind));

        if (false) advance(p);

        node->as.func_type.ret = parse_type_ref(p);
        /* A function type without a result is not a type: `(int) -> >`
           used to keep a node with no return type. */
        if (had_arrow && !node->as.func_type.ret)
            parser_report(p, p->current, "expected a return type after '->'");
        return node;
    }

    if (!check(p, TOKEN_IDENTIFIER)) return NULL;

    Token t = p->current;
    advance(p);
    ASTNode *node = ast_node_new(p->arena, AST_PATH, t);
    node->as.path.parts = arena_array_new(p->arena, sizeof(PathSegment));
    PathSegment seg = { arena_strndup(p->arena, t.start, t.length), false, NULL, t };
    parse_type_args(p, &seg);
    array_push(node->as.path.parts, &seg);

    while (check(p, TOKEN_COLON_COLON) || check(p, TOKEN_DOT)) {
        /* `T ::member = value` ends the type before its static name. This
           also handles operator names and function types' return types. */
        if (check(p, TOKEN_COLON_COLON)) {
            ParserState st = save_state(p);
            advance(p);
            bool static_name = is_member_name(p->current);
            if (static_name) {
                Token member = p->current;
                advance_member_name(p, &member);
            }
            bool declaration = static_name && check(p, TOKEN_EQUAL);
            restore_state(p, st);
            if (declaration) break;
        }
        bool is_static = check(p, TOKEN_COLON_COLON);
        Token sep = p->current;
        advance(p);
        if (!check(p, TOKEN_IDENTIFIER)) {
            parser_report(p, sep, "expected a type name after '%s'",
                          is_static ? "::" : ".");
            break;
        }
        Token n = p->current;
        advance(p);
        PathSegment s = { arena_strndup(p->arena, n.start, n.length), is_static, NULL, n };
        parse_type_args(p, &s);
        array_push(node->as.path.parts, &s);
    }

    /* Array type: `T[n]` (fixed) or `T[]` (growable). */
    return parse_type_suffix(p, node);
}

/* typeAlias ::= NAME [ '<' TYPE_PARAM { ',' TYPE_PARAM } '>' ] '=' funcType
   The right side must be a full function type — an arrow and a result — that
   ends the statement. No expression can look like that (a parenthesised value
   cannot hold a top-level comma, and `->` is not an operator), and a function
   literal has a `{` body, so an alias is unambiguous
   (`plans/done/function_type_aliases.md`). */
static ASTNode *try_parse_type_alias(Parser *p) {
    if (!check(p, TOKEN_IDENTIFIER)) return NULL;

    ParserState s = save_state(p);
    bool saved_quiet = p->quiet;
    p->quiet = true;

    Token name = p->current;
    advance(p);
    Array *params = NULL;
    bool has_pack = false;
    if (check(p, TOKEN_LT)) params = parse_type_params(p, &has_pack);

    ASTNode *typeref = NULL;
    bool ok = params == NULL || array_length(params) > 0;
    bool ends = false;
    size_t deferred_before = p->deferred ? array_length(p->deferred) : 0;
    if (ok && match(p, TOKEN_DECLARE)) {
        typeref = parse_type_ref(p);
        ends = check(p, TOKEN_NEWLINE) || check(p, TOKEN_RIGHT_BRACE) ||
               check(p, TOKEN_EOF);
        ok = typeref && typeref->kind == AST_FUNC_TYPE &&
             typeref->as.func_type.ret && ends;
    } else {
        ok = false;
    }
    p->quiet = saved_quiet;
    if (!ok) {
        /* A generic alias cannot be anything else — `Name<T> = ...` never
           reads as an expression — so a complete right side that is not a
           function type is reported at once. A right side whose own parse
           reported is not a near miss. */
        bool clean = (p->deferred ? array_length(p->deferred) : 0) == deferred_before;
        if (clean && params && typeref && ends && typeref->kind != AST_FUNC_TYPE) {
            p->near_miss_tok = name;
            p->near_miss_msg = "a type alias can only name a function type";
        }
        restore_state(p, s);
        return NULL;
    }

    ASTNode *alias = ast_node_new(p->arena, AST_TYPE_ALIAS, name);
    alias->as.type_alias.name = arena_strndup(p->arena, name.start, name.length);
    alias->as.type_alias.type = typeref;
    alias->as.type_alias.type_params = params;
    alias->has_type_pack = has_pack;
    parser_flush(p);
    return alias;
}

/* param ::= [ typeRef ] NAME [ '=' expr ] */
static ASTNode *parse_param(Parser *p) {
    bool owns = is_keyword(p->current, "move");
    if (owns) advance(p);
    ASTNode *first = parse_type_ref(p);
    if (!first) return NULL;

    const char *name = NULL;
    ASTNode *type = NULL;
    /* The node anchors at the parameter's name when it has one — that is what
       diagnostics and tooling point at — else at the type it is. */
    Token at = first->token;

    if (check(p, TOKEN_IDENTIFIER)) {
        /* `type name` */
        Token n = p->current;
        advance(p);
        name = arena_strndup(p->arena, n.start, n.length);
        type = first;
        at = n;
    } else if (first->kind == AST_PATH && array_length(first->as.path.parts) == 1) {
        /* bare `name` */
        PathSegment *seg = (PathSegment *)array_get(first->as.path.parts, 0);
        name = seg->name;
        at = seg->tok;
    } else {
        /* receiver type only, e.g. `(int)` */
        type = first;
    }

    ASTNode *node = ast_node_new(p->arena, AST_PARAM, at);
    node->as.param.type = type;
    node->as.param.name = name;
    node->as.param.moves = owns;


    if (match(p, TOKEN_EQUAL)) node->as.param.default_value = parse_expr(p);
    return node;
}

/* block ::= '{' { stmt } '}' */
static ASTNode *parse_block(Parser *p) {
    skip_newlines(p);
    Token t = p->current;
    if (!match(p, TOKEN_LEFT_BRACE)) {
        parser_report(p, t, "expected '{' to open a block");
        return NULL;
    }

    ASTNode *node = ast_node_new(p->arena, AST_BLOCK, t);
    node->as.block.stmts = arena_array_new(p->arena, sizeof(ASTNode *));

    skip_terminators(p);
    while (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF)) {
        int before = p->diag ? p->diag->error_count : 0;
        ASTNode *stmt = parse_stmt(p);
        if (stmt) array_push(node->as.block.stmts, &stmt);
        if (p->diag && p->diag->error_count > before) synchronize(p);
        skip_terminators(p);
    }
    expect(p, TOKEN_RIGHT_BRACE, "to close the block");
    return node;
}

/* funcDef ::= '(' [ param { ',' param } ] ')' [ '->' typeRef ] block */
static ASTNode *try_parse_func_literal(Parser *p) {
    if (!check(p, TOKEN_LEFT_PAREN)) return NULL;

    /* Only this shape can be a function literal. Checking it first keeps
       nested groups linear; if it fails, the same parens read as a group. */
    TokenKind after = token_after_paren(p, p->current);
    if (after != TOKEN_LEFT_BRACE && after != TOKEN_ARROW && after != TOKEN_LEFT_BRACKET) return NULL;

    ParserState s = save_state(p);
    bool saved_quiet = p->quiet;
    size_t deferred_before = p->deferred ? array_length(p->deferred) : 0;
    p->quiet = true;   /* a failed guess must not report diagnostics */
    Token start = p->current;
    advance(p); /* '(' */

    Array *params = arena_array_new(p->arena, sizeof(ASTNode *));
    if (!check(p, TOKEN_RIGHT_PAREN)) {
        do {
            ASTNode *param = parse_param(p);
            if (!param) { p->quiet = saved_quiet; restore_state(p, s); return NULL; }
            array_push(params, &param);
        } while (match(p, TOKEN_COMMA));
    }

    if (!match(p, TOKEN_RIGHT_PAREN)) { p->quiet = saved_quiet; restore_state(p, s); return NULL; }

    Array *captures = NULL;
    if (match(p, TOKEN_LEFT_BRACKET)) {
        captures = arena_array_new(p->arena, sizeof(ASTNode *));
        do {
            if (!is_keyword(p->current, "move")) {
                parser_report(p, p->current, "an owning capture is 'move name'");
                break;
            }
            advance(p);
            if (!check(p, TOKEN_IDENTIFIER)) {
                parser_report(p, p->current, "expected a captured local name");
                break;
            }
            Token name = p->current;
            advance(p);
            ASTNode *capture = ast_node_new(p->arena, AST_PATH, name);
            capture->as.path.parts = arena_array_new(p->arena, sizeof(PathSegment));
            PathSegment part = {arena_strndup(p->arena, name.start, name.length), false, NULL, name};
            array_push(capture->as.path.parts, &part);
            array_push(captures, &capture);
        } while (match(p, TOKEN_COMMA));
        expect(p, TOKEN_RIGHT_BRACKET, "to close owning captures");
    }

    ASTNode *ret_type = NULL;


    if (match(p, TOKEN_ARROW)) {



        ret_type = parse_type_ref(p);
    }

    if (!check(p, TOKEN_LEFT_BRACE)) { p->quiet = saved_quiet; restore_state(p, s); return NULL; }

    /* A guess that only parsed by swallowing a report is not this reading:
       `while (j < n) { ... }` must stay a parenthesized comparison, not a
       parameter list that dropped `< n`. */
    if ((p->deferred ? array_length(p->deferred) : 0) != deferred_before) {
        p->quiet = saved_quiet;
        restore_state(p, s);
        return NULL;
    }

    p->quiet = saved_quiet;
    parser_flush(p);   /* committed: the parameter and return types are real now */
    ASTNode *body = parse_block(p);

    ASTNode *node = ast_node_new(p->arena, AST_FUNC_LITERAL, start);
    node->as.func.params = params;
    node->as.func.move_captures = captures;
    node->as.func.ret_type = ret_type;


    node->as.func.body = body;
    return node;
}

/* externDef ::= 'extern' NAME '(' [ param { ',' param } ] ')' [ '->' typeRef ] */
static ASTNode *parse_extern_def(Parser *p) {
    Token start = p->current; /* 'extern' */
    advance(p);

    if (check(p, TOKEN_STRING)) {
        advance(p);
        ASTNode *abi = parse_string(p);
        if (abi->kind != AST_STRING_LITERAL || abi->as.literal.len != 1 ||
            memcmp(abi->as.literal.value, "C", 1))
            parser_report(p, abi->token, "only the C calling convention is supported");
        if (!check(p, TOKEN_STRING)) {
            parser_report(p, p->current, "expected a library path after extern calling convention");
            return NULL;
        }
        advance(p);
        ASTNode *path = parse_string(p);
        if (path->kind != AST_STRING_LITERAL || !path->as.literal.len ||
            memchr(path->as.literal.value, 0, path->as.literal.len)) {
            parser_report(p, path->token, "extern library path must be a nonempty literal without NUL bytes");
            return NULL;
        }
        ASTNode *block = ast_node_new(p->arena, AST_EXTERN_BLOCK, start);
        block->as.extern_block.library = path->as.literal.value;
        block->as.extern_block.declarations = arena_array_new(p->arena, sizeof(ASTNode *));
        skip_terminators(p);
        if (!check(p, TOKEN_LEFT_BRACE)) {
            expect(p, TOKEN_LEFT_BRACE, "to open extern declarations");
            return block;
        }
        advance(p);
        skip_terminators(p);
        while (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_EOF)) {
            Lexer look = *p->lexer;
            bool signature = check(p, TOKEN_IDENTIFIER) && scan_token(&look).kind == TOKEN_LEFT_PAREN;
            ASTNode *decl = signature ? parse_extern_signature(p, p->current) : parse_stmt(p);
            if (!decl) break;
            if (decl->kind == AST_EXTERN_DEF) decl->as.extern_def.library = block->as.extern_block.library;
            else if (decl->kind != AST_PACKED_DEF && decl->kind != AST_TYPE_ALIAS && decl->kind != AST_ENUM_DEF) {
                parser_report(p, decl->token, "extern blocks contain struct/type/enum declarations and C function signatures");
                break;
            }
            array_push(block->as.extern_block.declarations, &decl);
            if (!check(p, TOKEN_RIGHT_BRACE) && !check(p, TOKEN_NEWLINE) &&
                !check(p, TOKEN_SEMICOLON) && p->current.line <= decl->token.line) {
                parser_report(p, p->current, "expected a separator after C function declaration");
                break;
            }
            skip_terminators(p);
        }
        expect(p, TOKEN_RIGHT_BRACE, "to close extern declarations");
        return block;
    }
    return parse_extern_signature(p, start);
}

static ASTNode *parse_extern_signature(Parser *p, Token start) {
    if (!check(p, TOKEN_IDENTIFIER)) {
        parser_report(p, p->current, "expected a name after 'extern', found %s",
                   token_kind_name(p->current.kind));
        p->had_error = true;
        return NULL;
    }
    Token name = p->current;
    advance(p);

    if (!match(p, TOKEN_LEFT_PAREN)) {
        parser_report(p, p->current, "expected '(' after extern name, found %s",
                   token_kind_name(p->current.kind));
        p->had_error = true;
        return NULL;
    }

    bool variadic = false;
    Array *params = arena_array_new(p->arena, sizeof(ASTNode *));
    if (!check(p, TOKEN_RIGHT_PAREN)) {
        do {
            if (match(p, TOKEN_ELLIPSIS)) {
                variadic = true;
                if (!check(p, TOKEN_RIGHT_PAREN)) parser_report(p, p->current, "C variadic '...' must be the final parameter");
                break;
            }
            ASTNode *param = parse_param(p);
            if (!param) break;
            if (param->as.param.default_value)
                parser_report(p, param->token, "extern parameters cannot have defaults");
            array_push(params, &param);
        } while (match(p, TOKEN_COMMA));
    }
    expect(p, TOKEN_RIGHT_PAREN, "to close the parameter list");

    ASTNode *ret_type = NULL;
    if (match(p, TOKEN_ARROW)) {
        ret_type = parse_type_ref(p);
    }

    ASTNode *node = ast_node_new(p->arena, AST_EXTERN_DEF, start);
    node->as.extern_def.name = arena_strndup(p->arena, name.start, name.length);
    node->as.extern_def.params = params;
    node->as.extern_def.c_variadic = variadic;
    node->as.extern_def.ret_type = ret_type;
    return node;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                        */
/* ------------------------------------------------------------------ */

void parser_init(Parser *p, Lexer *lexer, Arena *arena, Diagnostics *diag) {
    p->lexer = lexer;
    p->arena = arena;
    p->diag = diag;
    p->had_error = false;
    p->quiet = false;
    p->type_arg_depth = 0;
    p->pending_gt = false;
    p->in_table_stmt = false;
    p->near_miss_msg = NULL;
    p->nest_depth = 0;
    p->depth_exceeded = false;
    p->stack_floor = stack_floor();
    p->deferred = arena_array_new(p->arena, sizeof(DeferredReport));
    p->scan_stack = arena_array_new(p->arena, sizeof(const char *));
    p->paren_cache = (ParenMatch *)arena_alloc(p->arena, sizeof(ParenMatch) * PAREN_CACHE);
    if (p->paren_cache) memset(p->paren_cache, 0, sizeof(ParenMatch) * PAREN_CACHE);
    /* Seed both tokens with a safe sentinel: the first advance copies
       `current` into `previous`, so `current` must not be garbage. */
    Token sentinel;
    sentinel.kind = TOKEN_EOF;
    sentinel.start = NULL;
    sentinel.length = 0;
    sentinel.line = 0;
    sentinel.message = NULL;
    p->current = sentinel;
    p->previous = sentinel;
    advance(p); /* Load first token */
}

ASTNode *parse_program(Parser *p) {
    ASTNode *program = ast_node_new(p->arena, AST_PROGRAM, p->current);
    program->as.program.stmts = arena_array_new(p->arena, sizeof(ASTNode *));

    skip_terminators(p);
    while (p->current.kind != TOKEN_EOF) {
        int before = p->diag ? p->diag->error_count : 0;
        ASTNode *stmt = parse_stmt(p);
        if (stmt) {
            array_push(program->as.program.stmts, &stmt);
        }
        if (p->diag && p->diag->error_count > before) {
            synchronize(p);
        }
        skip_terminators(p);
    }
    return program;
}
