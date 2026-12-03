# Regular expressions

Regex parsing, compilation, and matching are implemented in `src/prelude/Regex.oby`.
The frontend translates literals and `=~` into ordinary prelude calls; compiled
images and standalone applications require no native regex engine.

## Patterns and matching

```oby
digits := /\d+/
contains_digits := "abc123" =~ digits // 1
only_digits := digits.full_match("123") // 1
not_only_digits := digits.full_match("abc123") // 0
```

`=~` has comparison precedence and evaluates its operands once, left before
right. Its left operand is a `String`, its right operand a `Regex`; the result
is int 0 or 1. It searches anywhere in the input and sets no implicit capture
variables. Use `not (text =~ pattern)` to negate it.

Literal patterns preserve backslashes and do not interpolate `${...}`. Physical
newlines are not allowed inside literals; write `\n` instead. Escape the slash
delimiter with `\/`, or put it in a class: `/a\/b/`, `/[/]/`. To match a literal
closing bracket inside a class, escape it: `/[\]]/`.
Division and `/=` remain arithmetic operators. `//` remains a comment; an
empty pattern is `/(?:)/`, or `Regex::compile("")`.

Trailing flags are optional and may appear in any order, once each:

| Flag | Behavior |
| --- | --- |
| `i` | ASCII case-insensitive matching, including character ranges |
| `m` | `^` and `$` also recognize boundaries immediately after/before LF |
| `s` | Dot also matches LF |

Literals compile when evaluated. Invalid literal patterns panic at runtime.
Bind a pattern outside a loop to reuse its compiled program; literals are not
implicitly cached. Patterns constructed at runtime use the same parser:

```oby
pattern := Regex::compile("\\d+", "i")
if pattern == null { print(Regex::last_error()) }
```

`Regex::compile(String pattern, String flags = "") -> Regex` returns null for
invalid syntax, unsupported constructs, resource-limit violations, null input,
or invalid flags. `Regex::last_error() -> String` returns an independent copy
of the last compilation diagnostic, including a zero-based byte offset. A
successful compilation clears the error. Error state belongs to the VM instance;
an unsuccessful search does not change it. Syntax errors such as an unclosed
literal delimiter are diagnosed by the language frontend.

## Regex syntax

| Syntax | Meaning |
| --- | --- |
| `abc` | Literal text; escaped punctuation matches literally |
| `a\|b` | Ordered alternatives, trying the left one first |
| `(expr)`, `(?:expr)` | Capturing and noncapturing groups |
| `[abc]`, `[a-z]`, `[^a-z]` | Byte classes, inclusive ranges, negated classes |
| `.` | Any byte except LF, unless `s` is enabled |
| `\d`, `\D` | ASCII digit / its complement |
| `\w`, `\W` | ASCII letter, digit, or underscore / its complement |
| `\s`, `\S` | Space, tab, LF, VT, FF, CR / their complement |
| `\b`, `\B` | ASCII word boundary / nonboundary |
| `^`, `$` | Absolute start/end, or line boundaries with `m` |
| `\A`, `\z` | Absolute input start/end, regardless of `m` |
| `\n`, `\r`, `\t`, `\0`, `\xHH` | LF, CR, tab, NUL, and a byte in hex |
| `*`, `+`, `?` | Zero or more, one or more, zero or one |
| `{n}`, `{n,}`, `{n,m}` | Exact, minimum, or inclusive bounded repetition |
| `*?`, `+?`, `??`, `{n,m}?` | Lazy rather than greedy repetition |

Shorthand classes also work inside brackets. Inside a class, `\b` means
backspace. Backreferences, lookaround, named captures, inline flags, Unicode
properties, possessive quantifiers, and unknown alphanumeric escapes are errors.
There are no replacement, regex split, or iteration APIs yet.

Matching is leftmost-first: the earliest start wins, then alternatives and
greedy/lazy choices determine the result. For example, `/a|aa/` finds `"a"`
in `"aa"`, while `/aa|a/` finds `"aa"`. `full_match` applies the whole-input
constraint during matching, so `/a|aa/.full_match("aa")` succeeds.
Without `m`, `$` means the absolute end; it does not match before a trailing LF.

## Captures and ownership

```oby
date := /(\d{4})-(\d{2})-(\d{2})/
match := date.find("Date: 2026-11-30")
if match != null {
    print(match.group(0)) // "2026-11-30"
    print(match.group(1)) // "2026"
    print("${match.start()} ${match.end()}") // 6 16
}
```

Groups are numbered by their opening parenthesis, starting at 1; group 0 is
the whole match. `(?:...)` does not receive a number. Repeated groups retain
their last successful capture, including an empty final iteration. A nested
group that does not participate in a later iteration retains its earlier
capture. An optional group that never participates is unmatched.

| Method | Result |
| --- | --- |
| `Regex.is_match(String text) -> int` | Whether a substring matches |
| `Regex.full_match(String text) -> int` | Whether all input matches |
| `Regex.find(String text, int from = 0) -> RegexMatch` | First match at/after `from`, or null |
| `RegexMatch.group(int index) -> String` | Independent string copy; null for an unmatched/invalid group |
| `RegexMatch.start(int index = 0) -> int` | Absolute byte start; -1 for unmatched/invalid groups |
| `RegexMatch.end(int index = 0) -> int` | Absolute exclusive byte end; -1 for unmatched/invalid groups |
| `RegexMatch.group_count() -> int` | Capture count excluding group 0 |

Negative search offsets are clamped to zero. An offset past the input length
returns no match; an empty match at the input length is allowed. Anchors and
boundaries inspect the original input, not a sliced suffix. Null text or a null
regex operand yields no match. A matched empty group returns `""`, not null.

A match owns a copy of the complete matched substring and its offsets. It
outlives both input and regex; strings returned by `group` also outlive the
match. Ordinary Oby lexical cleanup releases regex programs, search scratch,
matches, and capture strings.

## Bytes, limits, and performance

Strings may contain any bytes, including NUL. Literal UTF-8 text such as
`/café/` matches its encoded bytes. Dot and classes consume bytes, not Unicode
code points: `.` can split a UTF-8 character, and `\w` and `i` use ASCII rules.
Offsets consistently use bytes. Unicode decoding, properties, normalization,
and grapheme segmentation are separate future features.

Compilation uses explicit stacks and bounded expansion: at most 256 group
nesting levels, 128 captures, and 65,536 instructions. A conservative compilation
budget can reject a pattern before that instruction count is reached. Large
counted repetitions are checked before expansion. The ordered Pike VM merges
equivalent states instead of exploring exponentially many backtracking paths.
Boolean search costs O(m × n) for compiled program size m and input length n;
capture searches additionally copy capture histories, costing O(m × n × g) time
and O(m × g) scratch for g capture slots. Boolean searches skip capture tracking.

`python3 tools/regex_differential.py` compares deterministic generated patterns,
captures, offsets, and full matching with Python's ASCII regex subset.
`oby benchmarks/regex.oby N` measures failing nested/nullable repetitions and
capture matching at increasing input sizes; compile patterns outside timed loops.
