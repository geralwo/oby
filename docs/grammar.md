# The OBY grammar

**Frozen 2026-10-14.** The syntax is pinned by this file; a change to it goes
through this file first and is a breaking change. Three tests keep it that
way: `tests/parser_test.c` (one snippet per production, exact diagnostics for
the malformed ones), `tests/roundtrip_test.c` (parse → write out → parse must
give the same tree; the listed sources must reach every node kind) and
`tests/parser_fuzz_test.c` (random streams must not crash or hang the parser,
and a silent parse must produce a tree the grammar describes).

How deep an input may nest is bounded by memory, not by a number in the
compiler: the parse (and the checking and codegen that walk what it built)
run on a stack sized from the source, and the parser's guard measures what is
actually left, reporting `nested too deeply to parse` only when the stack is
nearly spent. `tests/deep_nesting_test.oby` nests 20000 levels;
`tests/stack_guard_test.c` pins the guard on a deliberately small stack.

The source of truth for OBY's **syntax**, derived from the implementation
(`src/compiler/lexer.c`, `src/compiler/parser.c`). `docs/oby.md` describes the
language in prose and links here for the exact grammar.

Notation is EBNF: `x?` optional, `x*` zero or more, `x+` one or more; `,` is
concatenation and `|` choice. Terminals are quoted (`'('`), rule names are
lowercase, and `NEWLINE` is a terminal.

## 1. Lexical grammar

    comment       ::= '//' { any-character-except-newline }
    identifier    ::= ( letter | '_' ) { letter | digit | '_' }
    letter        ::= 'A'..'Z' | 'a'..'z'
    digit         ::= '0'..'9'
    hex-digit     ::= digit | 'a'..'f' | 'A'..'F'

    number        ::= decimal | hex | binary
    decimal       ::= digit { '_'? digit }
    hex           ::= '0' ( 'x' | 'X' ) hex-digit { '_'? hex-digit }
    binary        ::= '0' ( 'b' | 'B' ) ( '0' | '1' ) { '_'? ( '0' | '1' ) }
    float         ::= decimal ( '.' decimal )? exponent? 'f'?   (* at least one of the
                       fraction, the exponent, or the suffix *)
    exponent      ::= ( 'e' | 'E' ) [ '+' | '-' ] decimal

    string        ::= '"' { string-char | escape | interpolation } '"'
    char          ::= '\'' ( string-char | escape ) '\''
    escape        ::= '\' ( '\' | '"' | '$' | 'n' | 't' | 'r' | '0' | 'e'
                          | 'x' hex-digit hex-digit )
    interpolation ::= '${' expr '}'

    terminator    ::= NEWLINE | ';'

Punctuation:

    ( ) { } [ ] , . .. $ : :: -> =
    == != < > <= >=
    + - * / % += -= *= /= %=
    & | ^ ~ << >> &= |= ^= <<= >>=

Notes:

- **Keywords are contextual.** The lexer emits plain identifiers; the parser
  reads these words only where the grammar expects them: `use`, `if`, `else`,
  `while`, `for`, `switch`, `case`, `default`, `return`, `break`, `continue`,
  `local`, `type`, `enum`, `packed`, `extern`, and `and`, `or`, `not`. `null`
  is an ordinary name bound by the prelude, not syntax.
- An identifier starts with a letter **or `_`**; a number never starts with
  `_`, so `_1` is a name (`1_000` keeps its separator).
- A float literal needs a fraction, an exponent, or the **lowercase `f`**
  suffix, and is a `float` (4-byte) — the suffix only says so out loud. A
  `double` is spelled out: `double d = 1.5` (the literal takes the declared
  type whole) or `double(x)` (§3, rule 10). A decimal number followed by any
  other identifier character is one malformed number (`1foo`, `1F`). The
  suffix is decimal-only: in hex and binary, `f`/`F` are digits (`0xFF` is
  255, `0xff` is 255 — not a float).
- A `.` only joins a number when a digit follows: `1.method` is `1` `.`
  `method`. A lone `:` is lexed but unused by the grammar.
- String escapes and `${…}` interpolation follow the handbook (§2.3); the
  interpolation body is ordinary code, and its braces balance outside nested
  string literals.
- `$` is punctuation: `$name` reads a global.

## 2. Syntactic grammar

### Statements

A statement list (a program, a block, a table body, a switch body) is a run of
statements separated by *terminators*; a run of terminators is skipped, like
blank lines.

    program       ::= { terminator } { stmt terminator } EOF
    block         ::= '{' { terminator } { stmt terminator } '}'

    stmt          ::= use | if | while | for | switch | return | break
                    | continue | local | externDef | staticMember
                    | binding | alias | typeDef | enumDef | packedDef
                    | exprStmt

    use           ::= 'use' STRING
    if            ::= 'if' expr block [ 'else' ( block | if ) ]
    while         ::= 'while' expr block
    for           ::= 'for' '(' [ stmt ] ';' [ expr ] ';' [ stmt ] ')' block
    switch        ::= 'switch' expr '{' { terminator | case } '}'
    case          ::= 'case' expr [ '..' expr ] [ 'if' expr ] block
                    | 'default' block
    return        ::= 'return' [ expr ]
    break         ::= 'break'
    continue      ::= 'continue'
    local         ::= 'local' [ typeRef ] name '=' expr
    externDef     ::= 'extern' name '(' [ param { ',' param } ] ')'
                      [ '->' typeRef ]

    staticMember  ::= '::' memberName '=' expr
    binding       ::= typeRef name '=' expr
    alias         ::= name [ '<' name { ',' name } '>' ] '=' funcType
                    | 'type' name [ '<' name { ',' name } '>' ] '=' typeRef

    exprStmt      ::= expr assignTail?
    assignTail    ::= compoundOp expr | '=' expr

    typeDef       ::= name [ '<' name { ',' name } '>' ] '=' 'type' tableLit
    enumDef       ::= name '=' 'enum' '{' { terminator | enumItem [ ',' ] } '}'
    enumItem      ::= name [ '=' expr ]
    packedDef     ::= name '=' 'packed' typeRef [ tableLit ]

Notes:

- The statement list of a **table body** accepts the member forms: a plain
  `name = expr` (a value or a method literal), a `binding` (`Type name = expr`),
  and a `staticMember` (`::memberName = expr`).
- The **keyword form of an alias** names any type; the keyword-free form names
  a function type only, because `name = <type>` could always be read as a value
  assignment (`type name = <type>` cannot). `type` is a keyword only when a
  name follows it, so a variable named `type` still reads as one. A
  `type Name = packed BASE[N]` (with an optional body) *defines* a packed type,
  exactly like `Name = packed BASE[N]`.
- `else` may start on the line after the block it belongs to.
- `local` is allowed in a `for` header even at file scope, and `use`, `type`,
  `packed`, `enum` and `extern` are accepted only at the top level (sema
  enforces that).
- `switch` has no fallthrough; `..` makes a half-open range.

### Types

    typeRef       ::= qname [ '<' typeRef { ',' typeRef } '>' ] [ '[' number? ']' ]
                    | funcType
    funcType      ::= '(' [ typeRef { ',' typeRef } ] ')' '->' typeRef
                    | '(' typeRef ')'                    (* a grouped type; suffixes apply *)
    qname         ::= name { ( '.' | '::' ) name }
    param         ::= [ typeRef ] name

`T[]` is a growable array, `T[N]` a fixed one. A parenthesised function type
takes the suffixes any type does, so `((int) -> int)[]` is an array of
functions. A `Name<>` (empty type-argument list) is an error, and so is a
list with a missing argument (`Name<int, >`); a function type needs a result
(`(int) ->` alone is not a type).

### Expressions

Loosest first:

    expr          ::= or
    or            ::= and { 'or' and }
    and           ::= cmp { 'and' cmp }
    cmp           ::= bitor [ ( '==' | '!=' | '<' | '>' | '<=' | '>=' ) bitor ]
    bitor         ::= bitxor { '|' bitxor }
    bitxor        ::= bitand { '^' bitand }
    bitand        ::= shift { '&' shift }
    shift         ::= sum { ( '<<' | '>>' ) sum }
    sum           ::= term { ( '+' | '-' ) term }
    term          ::= unary { ( '*' | '/' | '%' ) unary }
    unary         ::= ( '-' | '~' | 'not' ) unary | postfix
    postfix       ::= primary { '.' memberName | '::' memberName
                              | '(' [ expr { ',' expr } ] ')' | '[' expr ']' }

    primary       ::= NUMBER | FLOAT | STRING | CHAR
                    | '$' name
                    | qname
                    | '(' expr ')'            (* when it is not a function literal *)
                    | funcLit
                    | tableLit
                    | arrayLit

    funcLit       ::= '(' [ param { ',' param } ] ')' [ '->' typeRef ] block
    tableLit      ::= '{' { terminator } { tableMember terminator } '}'
    arrayLit      ::= '[' [ expr { ',' expr } | expr ';' expr ] ']'

    memberName    ::= identifier | operator
    operator      ::= '+' | '-' | '*' | '/' | '%' | '&' | '|' | '^' | '~'
                    | '<<' | '>>' | '==' | '!=' | '<' | '>' | '<=' | '>='

Notes:

- A **comparison is non-associative**: `a < b < c` is not a chain.
- The `[expr; n]` form of an array literal is `n` copies of `expr`; inside the
  brackets `;` is that separator, not a statement terminator.
- A member name is an identifier or an operator, so `vec2i::+`, `::==` and
  `xs.map<int>(f)` are written as they read; `x.` and `x.5` are errors.
- `(params) { … }` is a function literal; `(expr)` is a group. See §3.

## 3. Disambiguation

The parser is hand-written recursive descent with a few bounded trials; the
rules below are what those trials implement, stated once, and a change to any
of them is a change to the grammar.

1. **Line continuation.** A `NEWLINE` ends a statement unless the previous
   token cannot end one: a comma, a binary or unary operator (`+ - * / % & | ^
   ~ << >> == != < > <= >=`), an assignment or compound-assignment operator
   (`=` `+=` … `>>=`), an opening bracket (`(` `[`), `.` or `::`, `->`, `;`, or
   the words `and`, `or`, `not`.
2. **`Name<…>` vs a comparison.** After a path, a `<` starts type arguments
   only when the list closes and the closing `>` is immediately followed by
   `::` or `(`. Otherwise the parser rewinds and reads a comparison, so
   `a < b`, `i < n()` and `xs.map<int>(f)` all work with no whitespace rule.
3. **`(params) {…}` vs `(expr)`.** A `(` is tried as a function literal first;
   if what follows is not a parameter list ending in `)`, an optional `->`, and
   a `{` block, it is a parenthesised expression.
4. **`Type name` without `=`.** The parser reports the missing `=` at once
   (the message names the binding form). Two bare names on one line are not a
   reading — that shape is the mistake. `local Type name` without `=` reports
   the same.
5. **`T[n]` type vs index.** In a type position `[` suffixes a type (`T[]`,
   `T[16]`); in an expression it indexes the value before it.
6. **An alias vs an assignment.** `name = (T) -> R` is an alias only when the
   right side is a complete function type (an arrow and a result) that ends the
   statement; otherwise the right side is an expression.
7. **`>>` closing two lists.** `>>` closes one `>` of the inner list and owes a
   second `>` to the enclosing one; `Box<Box<int>>` needs no space.
8. **`;` and terminators.** A statement ends at a newline or `;`; both are
   optional and a run is skipped. The `for` header and `[expr; n]` keep their
   own `;` (they are not statement lists).
9. **`extern NAME(…)`** is dispatched before the binding trial, because it has
   the shape of `Type name` without `=` (`extern f() -> R`).
10. **A float literal takes the context's float type.** `1.5` is a `float`
    (4-byte); in a `double` context — a binding, parameter, return, case, or a
    `double(x)` conversion — the literal *is* that `double`, taken whole (the
    constant is stored 64-bit, so nothing rounds through `float`).
    `float(x)` narrows explicitly, and `T()` on a packed type stays its zero
    value.

## 4. Open questions

- **Type arguments (decision 3, option A)** are implemented as rule 2 above.
  If the alternative (type arguments only when `<` touches the name) is ever
  adopted, `i<5` becomes an error and rule 2 changes.
- **General type aliases** (`type Name = <any type>`, so `type Bytes = byte[]`)
  are not part of the grammar; the keyword-free aliases cover function types
  only. See the backlog.
- This file covers **syntax only** — types, scopes, overload resolution and the
  prelude are the handbook's subject (`docs/oby.md`).
