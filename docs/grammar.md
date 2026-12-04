# The OBY grammar

## Syntax revision (2026-11-19)

This breaking revision supersedes older declaration and receiver examples:
`name := value` declares an inferred binding in the current scope; `Type name =
value` declares a typed one. `=` and compound assignment update existing
bindings. `local` is removed. Type, enum, struct, function and inferred member
declarations use `:=`; `type Name = { ... }` also declares a nominal type,
and `type Name = Type` declares an alias.
`=` within an object literal initializes a named field rather than declaring a
lexical binding. Duplicate bindings in one scope are errors, except function
overloads with distinct signatures.

Instance methods receive an implicit `self`. `self.` is optional for instance
fields and sibling methods: parameters and lexical locals take precedence,
then instance members, then the existing outer/global lookup rules. Explicit
`self.member` always selects the receiver member. `:=` still declares a local.
Nested closures inherit the lexical receiver; static functions and anonymous
object callbacks without a lexical receiver cannot use this shorthand.
External instance declarations use `Type.method
:= ...`; static declarations use `Type::function := ...` and are called with
`::`, never inferred as instance methods from a parameter's type. Parameters
must be named and typed; bare type-name receiver parameters are removed.
Inside functions, global value bindings require `$` on reads and writes.
Types and named global functions remain accessible without `$`.

**Revised 2026-11-19 (breaking revision).** The syntax is pinned by this file; a change to it goes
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

    regex         ::= '/' regex-body '/' { 'i' | 'm' | 's' }

Regex literals are primary expressions producing `Regex` values. Their bodies
preserve backslashes, have no interpolation, and cannot span physical lines.
An escaped slash or a slash inside a character class does not close the literal.
`//` remains a comment; use `/(?:)/` for an empty pattern. A slash in a primary
expression position opens a regex; after an operand it remains division.
`String =~ Regex` is a non-associative comparison, returning int 0/1 for a
substring match. Literal patterns are compiled when evaluated and invalid
patterns panic; dynamic `Regex::compile` returns null and sets `last_error()`.

    terminator    ::= NEWLINE | ';'

Punctuation:

    ( ) { } [ ] , . .. $ ? : :: -> =
    == != =~ < > <= >=
    + - * / % += -= *= /= %=
    & | ^ ~ << >> &= |= ^= <<= >>=

Notes:

Private declarations belong to named types and structs. Unmarked members are
public. `private` is contextual; ordinary identifiers named `private` remain
valid. Qualified member declarations may also carry the modifier. Only the
declaring type definition (including generic instantiations), its methods,
initializers and lexical closures may access a private member. Nested types
have independent access. Explicit literal writes obey privacy; omitted defaults
and zero construction do not require access. Global and anonymous-object
privacy are unsupported. Typed statics use `T ::name = value` inside a named
type or struct body. Mixed struct fields may use `private T name`.


- **Keywords are contextual.** The lexer emits plain identifiers; the parser
  reads these words only where the grammar expects them: `use`, `if`, `else`,
  `while`, `for`, `switch`, `case`, `default`, `return`, `break`, `continue`,
  `type`, `enum`, `struct`, `extern`, `private`, and `and`, `or`, `not`. `null`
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
                    | continue | inferred | externDef | externBlock | staticMember
                    | binding | alias | typeDef | enumDef | structDef
                    | privateMember | overrideMember | exprStmt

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
    inferred      ::= declarationName ':=' expr
    declarationName ::= name | qname ( '.' | '::' ) memberName
    externDef     ::= 'extern' name '(' [ param { ',' param } ] ')'
                      [ '->' typeRef ]

    externBlock   ::= [ name ':=' ] 'extern' '"C"' STRING
                      '{' { ( cDeclaration | structDef | enumDef | alias ) terminator } '}'
    cDeclaration  ::= name '(' [ param { ',' param } [ ',' '...' ] ] ')' [ '->' typeRef ]

    staticMember  ::= '::' memberName ':=' expr
                    | typeRef '::' memberName '=' expr
    privateMember ::= 'private' ( inferred | binding | staticMember | enumDef
                                  | typeDef | structDef | overrideMember )
    overrideMember ::= 'override' inferred

    initializer   ::= memberName '.' memberName '=' expr
    binding       ::= typeRef name '=' bindingValue
    bindingValue  ::= expr
    alias         ::= name [ '<' name { ',' name } '>' ] ':=' funcType
                    | 'type' name [ '<' name { ',' name } '>' ] '=' typeRef
                    | 'type' name

    exprStmt      ::= expr assignTail?
    assignTail    ::= compoundOp expr | '=' expr | ':=' bindingValue

    typeDef       ::= name ':=' 'type' [ '<' name { ',' name } '>' ] [ extends ] tableLit
                    | 'type' name [ '<' name { ',' name } '>' ] [ extends ] '=' tableLit
    extends       ::= 'extends' typeRef
    enumDef       ::= name ':=' 'enum' '{' { terminator | enumItem [ ',' ] } '}'
    enumItem      ::= name [ '=' expr ]
    structDef     ::= name ':=' 'struct' ( typeRef [ tableLit ]
                                         | '{' { [ 'private' ] typeRef name terminator
                                               | [ 'private' ] staticMember } '}' )

Notes:

- Fresh heap values receive generated lexical cleanup. Ordinary parameters and
  aliases do not acquire ownership. `move T name` parameters take ownership;
  calls use ordinary argument syntax. Function types preserve move modes.
- `ref<T>(value)` explicitly constructs a reference by taking the address of
  exact target storage, copying a matching reference, or accepting null. It uses
  ordinary generic-call syntax and allocates nothing. `ref value` remains the
  untyped address-taking operator.
- `-> T` heap results own; `-> ref<T>` results reference existing storage.
- `T` aggregate/global slots own; `ref<T>` slots reference. `move parent.child`
  and `move array[index]` extract and clear the slot. `move global` clears it;
  `move local` transfers cleanup and preserves the source alias pointer.
- `malloc<T>()` creates initialized manual storage; `free(value)` performs typed
  destruction. An arbitrary alias free cannot cancel another binding's cleanup.
- Heap captures reference by default. `(params) [move state] -> R { ... }`
  takes ownership of named captures when constructing the closure. Inline
  captures copy; bound receivers reference their object.
- `move` is contextual: `move := ...` and `move(...)` remain ordinary names.
  There is no borrow/lifetime checker. Keep references valid and owners acyclic.
  See [memory](memory.md) for constants, generic read views and native contracts.

Parameter defaults must form a trailing suffix and match the declared type.
Supported defaults are literals (including negative numeric literals and `null`)
and compile-time enum constants. Computed expressions, references to other
parameters, and aggregate defaults are rejected. Defaults resolve in the
declaration's scope. Extern parameters cannot have defaults.

Direct calls to declared functions, methods, and constructors may omit trailing
arguments with defaults. Calls through aliases, callbacks, bound method values,
and explicitly typed function variables require every argument; defaults are
not part of a function type. Overloads matching without defaults take priority.
Otherwise supplied argument types select the overload, with ties reported as
ambiguous. Generic inference uses supplied arguments only; type parameters that
cannot be inferred must be written explicitly.

A struct type is callable with one argument per inline field, in declaration
order. A matching explicit `::new` takes precedence. Without a matching
constructor, `Struct()` zero-initializes and `Struct(a, b, ...)` initializes all
fields; partial field lists are rejected. This uses ordinary call syntax.

`T[]` is a growable array, `T[N]` a fixed one. A parenthesised function type
takes the suffixes any type does, so `((int) -> int)[]` is an array of
functions. `Name<>` may supply an empty type pack; fixed generic parameters
still require their arguments. A list with a missing argument (`Name<int, >`)
is an error; a function type needs a result
(`(int) ->` alone is not a type).

Typed packs use `<R, Args...>`, `Args... inputs`, and `inputs...` at a call.
Type expansions are also allowed in function signatures and type-argument
lists. A type pack must be last in its generic declaration; a value pack may
precede fixed parameters. Packs are compile-time lists, not runtime values.
See [parameter packs](parameter-packs.md) for inference and ownership rules.

### Expressions

Loosest first:

    expr          ::= or [ '?' expr ':' expr ]
    or            ::= and { 'or' and }
    and           ::= cmp { 'and' cmp }
    cmp           ::= bitor [ ( '==' | '!=' | '=~' | '<' | '>' | '<=' | '>=' ) bitor ]
    bitor         ::= bitxor { '|' bitxor }
    bitxor        ::= bitand { '^' bitand }
    bitand        ::= shift { '&' shift }
    shift         ::= sum { ( '<<' | '>>' ) sum }
    sum           ::= term { ( '+' | '-' ) term }
    term          ::= unary { ( '*' | '/' | '%' ) unary }
    unary         ::= ( '-' | '~' | 'not' | 'move' ) unary | postfix
    postfix       ::= primary { '.' memberName | '::' memberName
                              | '(' [ expr { ',' expr } ] ')' | '[' expr ']' }

    primary       ::= NUMBER | FLOAT | STRING | CHAR | regex
                    | '$' name
                    | qname
                    | '(' expr ')'            (* when it is not a function literal *)
                    | funcLit
                    | tableLit
                    | arrayLit

    param         ::= [ 'move' ] typeRef name [ '=' expr ]
    funcType      ::= '(' [ [ 'move' ] typeRef { ',' [ 'move' ] typeRef } ] ')' '->' typeRef
    captureList   ::= '[' 'move' name { ',' 'move' name } ']'
    funcLit       ::= '(' [ param { ',' param } ] ')' [ captureList ] [ '->' resultType ] block
    tableLit      ::= '{' { terminator } { tableMember terminator } '}'
    tableMember   ::= inferred | binding | staticMember | privateMember
                    | initializer | enumDef
    arrayLit      ::= '[' [ expr { ',' expr } | expr ';' expr ] ']'

    memberName    ::= identifier | operator
    operator      ::= '+' | '-' | '*' | '/' | '%' | '&' | '|' | '^' | '~'
                    | '<<' | '>>' | '==' | '!=' | '<' | '>' | '<=' | '>=' | '[' ']'

Notes:

- `condition ? yes : no` is a conditional expression. It binds more loosely
  than `or` and associates to the right. The condition follows `if` truthiness;
  only the selected branch is evaluated. Both branches must produce compatible
  values: the same type, numeric types with a common promotion, or a tagged
  value and `null`. An expected type from a binding or return applies to both
  branches. Neither branch may be `void`. Newlines may follow `?` and `:`.
- A **comparison is non-associative**: `a < b < c` is not a chain.
- The `[expr; n]` form of an array literal is `n` copies of `expr`; inside the
  brackets `;` is that separator, not a statement terminator.
- A member name is an identifier or an operator, so `vec2i::+`, `::==` and
  `xs.map<int>(f)` are written as they read; `x.` and `x.5` are errors.
- `[]` is a read-only indexing operator: `T::[] = (T value, K key) -> V`
  defines `value[key]`. An instance method `[] = (K key) -> V` inside a
  type body receives the owner implicitly. Arrays and structs keep
  their intrinsic indexing. Indexed assignment through an overload is rejected.
- `(params) { … }` is a function literal; `(expr)` is a group. See §3.

## 3. Disambiguation

The parser is hand-written recursive descent with a few bounded trials; the
rules below are what those trials implement, stated once, and a change to any
of them is a change to the grammar.

1. **Line continuation.** A `NEWLINE` ends a statement unless the previous
   token cannot end one: a comma, a binary or unary operator (`+ - * / % & | ^
   ~ << >> == != < > <= >=`), an assignment or compound-assignment operator
   (`=` `+=` … `>>=`), an opening bracket (`(` `[`), `.` or `::`, `->`, `;`, or
   `?`, `:`, or the words `and`, `or`, `not`.
2. **`Name<…>` vs a comparison.** After a path, a `<` starts type arguments
   only when the list closes and the closing `>` is immediately followed by
   `::` or `(`. For a dotted instance member, a closed list before a statement
   boundary, comma or closing delimiter also selects a bound generic method
   value (`callback := value.convert<int>`). Otherwise the parser rewinds and reads a comparison, so
   `a < b`, `i < n()` and `xs.map<int>(f)` all work with no whitespace rule.
3. **`(params) {…}` vs `(expr)`.** A `(` is tried as a function literal first;
   if what follows is not a parameter list ending in `)`, an optional move capture list, an optional `->`, and
   a `{` block, it is a parenthesised expression.
4. **`Type name` without `=`.** The parser reports the missing `=` at once
   (the message names the binding form). Two bare names on one line are not a
   reading; that shape is a missing declaration operator.
5. **`T[n]` type vs index.** In a type position `[` suffixes a type (`T[]`,
   `T[16]`); in an expression it indexes the value before it.
6. **An alias vs an assignment.** `name := (T) -> R` is an alias only when the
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
- **Type-first declarations** distinguish definitions from aliases by the right
  side: `type Name = { ... }` defines a nominal type; `type Name = OtherType`
  declares an alias. Both may have generic parameters after the name.
- This file covers **syntax only** — types, scopes, overload resolution and the
  prelude are the handbook's subject (`docs/oby.md`).
