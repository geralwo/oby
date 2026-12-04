; Syntax highlighting for OBY (Zed capture names).
;
; More specific patterns come later: when two patterns claim the same node, the
; later one wins.

; ------------------------------------------------------------------ comments
(comment) @comment

; ------------------------------------------------------------------ keywords
[
  "use"
  "type"
  "struct"
  "enum"
  "extern"
  "return" "move" "private"
  "extends" "override"
  "if"
  "else"
  "switch"
  "case"
  "default"
  "while"
  "for"
  "break"
  "continue"
] @keyword

["and" "or" "not"] @keyword.operator
((identifier) @type.builtin (#eq? @type.builtin "ref"))
(inheritance_clause base: (_) @type)

"null" @constant.builtin

; ------------------------------------------------------------------ literals
(number) @number
(char_literal) @string.special
(escape_sequence) @string.escape
(string) @string
(regex_literal) @string.regex

(interpolation
  "${" @punctuation.special
  "}" @punctuation.special)

; ------------------------------------------------------------------ names
(global_variable
  "$" @punctuation.special
  (identifier) @variable.special)

; The name being declared.
(parameter name: (identifier) @variable.parameter)
(binding name: (identifier) @variable)
(static_member name: (_) @property)
(static_member type: (identifier) @type)
(enum_item name: (identifier) @constant)
(extern_definition name: (identifier) @function)
(extern_block name: (identifier) @type)
(function_literal (type_parameters (identifier) @type))
(type_literal (type_parameters (identifier) @type))

; Whichever side of a name is a type, wherever a type can be written.
(binding type: (_) @type)
(parameter type: (_) @type)
(function_type parameter: (_) @type)
(function_type result: (_) @type)
(function_literal result: (_) @type)
(extern_definition result: (_) @type)
(struct_literal element: (_) @type)
(generic_expression name: (identifier) @type)

; Members and calls.
(member_expression property: (_) @property)
(call_expression function: (identifier) @function)

; The lexical base receiver uses the keyword colour, including generic calls.
((member_expression object: (identifier) @keyword)
  (#eq? @keyword "super"))

; ------------------------------------------------------------------ operators
[
  "+"
  "-"
  "*"
  "/"
  "%"
  "&"
  "|"
  "^"
  "~"
  "<<"
  ">>"
  "and"
  "or"
  "not"
  "=="
  "!="
  "=~"
  "<"
  ">"
  "<="
  ">="
  "="
  ":="
  "+="
  "-="
  "*="
  "/="
  "%="
  "&="
  "|="
  "^="
  "<<="
  ">>="
  "->"
  "..."
  "."
  "::"
  "?"
  ":"
] @operator

; ------------------------------------------------------------------ punctuation
["(" ")" "[" "]" "{" "}"] @punctuation.bracket
["," ";"] @punctuation.delimiter

; ------------------------------------------------------------------ last
; The language's own types are also its constructors (`int(2)`, `byte(65)`),
; and `true`/`false` are contextual boolean literals. Both go
; last so they beat the variable and function captures above.
((identifier) @boolean
  (#any-of? @boolean "true" "false"))

((identifier) @type.builtin
  (#any-of? @type.builtin
     "CVaList" "cfunc" "bool" "int" "int64" "int8" "uint16" "uint" "uint64" "byte" "float" "double"
     "String" "object" "void" "vec2" "vec3" "vec2i" "vec3i"))

((identifier) @variable.special
  (#eq? @variable.special "self"))

(type_alias name: (identifier) @type)

(struct_field name: (identifier) @property)
(struct_field type: (_) @type)

(unary_expression operator: "ref" @keyword)
