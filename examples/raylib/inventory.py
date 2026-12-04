"""Inventory a raylib header, shared-library exports, and current Oby coverage.

This author tool parses declarations without loading native code. Its feature
classifications describe the current bindgen subset, not ABI compatibility or
an assertion that a particular native call is safe.
"""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
TARGET = "x86_64-linux-gnu"


def load_clang(python_path):
    if python_path:
        sys.path.insert(0, str(Path(python_path).resolve()))
    try:
        from clang import cindex
    except ImportError as error:
        raise ValueError("install libclang==18.1.1 or set OBY_LIBCLANG_PYTHON_PATH") from error
    return cindex


def exports(library):
    """Read defined dynamic symbols; do not dlopen an untrusted library."""
    result = subprocess.run(
        ["nm", "--dynamic", "--defined-only", "--format=posix", str(library)],
        capture_output=True, text=True, check=True,
    )
    return {line.split()[0].split("@", 1)[0] for line in result.stdout.splitlines()
            if line.split()}


def macro_kind(name, tokens, function_like):
    if function_like:
        return "function_like_macro"
    if not tokens:
        return "configuration_marker"
    if "CLITERAL" in tokens and "Color" in tokens:
        return "color_constant"
    if tokens[0].startswith('"'):
        return "string_constant"
    if len(tokens) == 1 and re.fullmatch(r"[A-Za-z_]\w*", tokens[0]):
        return "alias"
    number = r"(?:0[xX][0-9A-Fa-f]+|(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?)[uUlLfF]*"
    if (name in {"PI", "DEG2RAD", "RAD2DEG"} or
            tokens and all(re.fullmatch(number, t) or t in {"(", ")", "+", "-", "*", "/", "%", "~", "|", "&", "^", "<<", ">>"}
                           for t in tokens)):
        return "numeric_constant"
    return "configuration_macro"


def binding_functions(source):
    """Recognize declarations directly inside a C extern block, not helpers.

    This is deliberately not an Oby type checker. Tokenizing strings/comments
    and tracking nesting prevents helper calls or constructor bodies from
    inflating coverage, while permitting both named and unnamed extern blocks.
    """
    tokens = re.findall(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|'
                        r"'(?:\\.|[^'\\])*'|[A-Za-z_]\w*|::|:=|[^\s]",
                        source, flags=re.DOTALL)
    tokens = [t for t in tokens if not t.startswith(("//", "/*"))]
    found = set()
    depth, parentheses, extern_depth = 0, 0, None
    starts = {i + 3 for i, t in enumerate(tokens[:-3])
              if t == "extern" and tokens[i + 1] == '"C"' and
              tokens[i + 2].startswith('"') and tokens[i + 3] == "{"}
    for i, token in enumerate(tokens):
        if token == "{":
            depth += 1
            if i in starts:
                extern_depth = depth
        elif token == "}":
            if depth == extern_depth:
                extern_depth = None
            depth -= 1
        elif (extern_depth == depth and parentheses == 0 and
              re.fullmatch(r"[A-Za-z_]\w*", token) and
              i + 1 < len(tokens) and tokens[i + 1] == "(" and
              (i == 0 or tokens[i - 1] not in {"::", ".", ":="})):
            found.add(token)
        if token == "(":
            parentheses += 1
        elif token == ")":
            parentheses -= 1
    return found


def inventory(header, library, binding=None, target=TARGET, clang_args=(), clang_python_path=None):
    ci = load_clang(clang_python_path)
    header = Path(header).resolve()
    library = Path(library).resolve()
    args = ["-x", "c", "-std=c17", "-target", target, *clang_args]
    if platform.system() == "Linux" and platform.machine() == "x86_64" and target == TARGET:
        if shutil.which("gcc"):
            resource = subprocess.check_output(["gcc", "-print-file-name=include"], text=True).strip()
            args += ["-isystem", resource]
    tu = ci.Index.create().parse(str(header), args=args,
                               options=ci.TranslationUnit.PARSE_DETAILED_PROCESSING_RECORD)
    errors = [str(d) for d in tu.diagnostics if d.severity >= ci.Diagnostic.Error]
    if errors:
        raise ValueError("\n".join(errors))
    own = [c for c in tu.cursor.get_children()
           if c.location.file and Path(c.location.file.name).resolve() == header]

    def requirements(type_, result=False, seen=frozenset()):
        """Report all reachable blockers instead of stopping at the first one."""
        type_ = type_.get_canonical()
        kind = type_.kind
        if kind == ci.TypeKind.BOOL:
            return set() if type_.get_size() == 1 and type_.get_align() == 1 else {"c_bool"}
        if kind == ci.TypeKind.ENUM:
            return {"enum_type"}
        if kind == ci.TypeKind.FUNCTIONNOPROTO:
            return {"function_pointer"}
        if kind == ci.TypeKind.FUNCTIONPROTO:
            needed = requirements(type_.get_result(), result=True, seen=seen)
            if type_.is_function_variadic(): needed.add("variadic_callback")
            args = list(type_.argument_types())
            if len(args) > 64: needed.add("callback_argument_count")
            for argument in args: needed |= requirements(argument, seen=seen)
            return needed
        if kind == ci.TypeKind.POINTER:
            inner = type_.get_pointee().get_canonical()
            if inner.kind == ci.TypeKind.RECORD and inner.get_declaration().spelling == "__va_list_tag":
                return set()
            if inner.kind in {ci.TypeKind.CHAR_S, ci.TypeKind.CHAR_U, ci.TypeKind.SCHAR}:
                return set()
            if inner.kind == ci.TypeKind.RECORD and inner.get_size() < 0:
                return set()
            return requirements(inner, seen=seen)
        if kind == ci.TypeKind.CONSTANTARRAY:
            element = type_.element_type.get_canonical()
            if type_.element_count <= 0 or type_.element_count > 16384:
                return {"inline_array"}
            if element.kind == ci.TypeKind.POINTER:
                return {"inline_array_pointer"} | requirements(element, seen=seen)
            if element.kind in {ci.TypeKind.CHAR_S, ci.TypeKind.CHAR_U} and element.get_size() == 1:
                return set()
            return requirements(element, seen=seen)
        if kind in {ci.TypeKind.INCOMPLETEARRAY, ci.TypeKind.VARIABLEARRAY,
                    ci.TypeKind.DEPENDENTSIZEDARRAY}:
            return {"inline_array"} | requirements(type_.element_type, seen=seen)
        if kind == ci.TypeKind.RECORD:
            declaration = type_.get_declaration()
            if declaration.spelling == "__va_list_tag": return {"va_list_storage"}
            identity = declaration.get_usr()
            if identity in seen:
                return set()
            needed = set()
            if declaration.kind == ci.CursorKind.UNION_DECL:
                needed.add("union")
            if type_.get_size() < 0:
                needed.add("incomplete_value")
            for field in declaration.get_children():
                if field.kind == ci.CursorKind.FIELD_DECL:
                    if field.is_bitfield():
                        needed.add("bitfield")
                    needed |= requirements(field.type, seen=seen | {identity})
                elif field.kind in {ci.CursorKind.PACKED_ATTR, ci.CursorKind.ALIGNED_ATTR}:
                    needed.add("explicit_layout")
            return needed
        if kind in {ci.TypeKind.UCHAR, ci.TypeKind.CHAR_U, ci.TypeKind.SCHAR, ci.TypeKind.CHAR_S} and type_.get_size() == 1:
            return set()
        if kind == ci.TypeKind.USHORT and type_.get_size() == 2 and type_.get_align() == 2:
            return set()
        if kind in {ci.TypeKind.INT, ci.TypeKind.UINT, ci.TypeKind.LONG,
                    ci.TypeKind.ULONG, ci.TypeKind.LONGLONG, ci.TypeKind.ULONGLONG}:
            return set() if type_.get_size() in (4, 8) else {"integer_width"}
        if kind in {ci.TypeKind.CHAR_S, ci.TypeKind.CHAR_U, ci.TypeKind.SCHAR,
                    ci.TypeKind.SHORT, ci.TypeKind.USHORT}:
            return {"integer_width"}
        if kind in {ci.TypeKind.FLOAT, ci.TypeKind.DOUBLE, ci.TypeKind.VOID}:
            return set()
        return {"unsupported_type:" + type_.spelling}

    symbols = exports(library)
    bound = set()
    if binding is not None:
        source = Path(binding).read_text(encoding="utf-8")
        bound = binding_functions(source)
    functions, types, enums, macros = [], [], [], []
    for cursor in own:
        if cursor.kind == ci.CursorKind.FUNCTION_DECL:
            needed = requirements(cursor.result_type, result=True)
            parameters = []
            for param, abi_type in zip(cursor.get_arguments(), cursor.type.get_canonical().argument_types()):
                blockers = requirements(abi_type)
                needed |= blockers
                parameters.append({"name": param.spelling, "type": param.type.spelling, "abi_type": abi_type.spelling,
                                   "requires": sorted(blockers)})
            if cursor.type.is_function_variadic() and not parameters:
                needed.add("variadic_fixed_parameter")
            if cursor.storage_class == ci.StorageClass.STATIC or cursor.is_definition():
                needed.add("not_exported_declaration")
            functions.append({"name": cursor.spelling, "result": cursor.result_type.spelling,
                              "parameters": parameters, "variadic": cursor.type.is_function_variadic(),
                              "requires": sorted(needed), "exported": cursor.spelling in symbols,
                              "bound": cursor.spelling in bound})
        elif cursor.kind == ci.CursorKind.TYPEDEF_DECL:
            underlying = cursor.underlying_typedef_type
            canonical = underlying.get_canonical()
            entry = {"name": cursor.spelling, "underlying": underlying.spelling,
                     "kind": canonical.kind.name, "size": canonical.get_size(),
                     "alignment": canonical.get_align(),
                     "requires": sorted(requirements(underlying))}
            if canonical.kind == ci.TypeKind.RECORD:
                entry["fields"] = [
                    {"name": f.spelling, "type": f.type.spelling,
                     "offset_bits": f.get_field_offsetof(), "requires": sorted(requirements(f.type))}
                    for f in canonical.get_declaration().get_children()
                    if f.kind == ci.CursorKind.FIELD_DECL]
            types.append(entry)
        elif cursor.kind == ci.CursorKind.ENUM_DECL:
            enums.append({"name": cursor.spelling,
                          "underlying": cursor.enum_type.spelling,
                          "members": [{"name": member.spelling, "value": member.enum_value}
                                      for member in cursor.get_children()
                                      if member.kind == ci.CursorKind.ENUM_CONSTANT_DECL]})
        elif cursor.kind == ci.CursorKind.MACRO_DEFINITION:
            raw_tokens = list(cursor.get_tokens())
            tokens = [t.spelling for t in raw_tokens]
            # Function-like macro parentheses must immediately follow the name.
            function_like = (len(tokens) > 1 and tokens[1] == "(" and
                             raw_tokens[1].extent.start.offset == raw_tokens[0].extent.end.offset)
            macros.append({"name": cursor.spelling, "tokens": tokens[1:],
                           "kind": macro_kind(cursor.spelling, tokens[1:], function_like)})

    for entries in (functions, types, enums, macros):
        entries.sort(key=lambda e: e["name"])
    features = Counter(feature for f in functions for feature in f["requires"])
    function_names = {f["name"] for f in functions}
    return {
        "schema": 1, "target": target, "clang_arguments": list(clang_args),
        "header": {"name": header.name, "sha256": hashlib.sha256(header.read_bytes()).hexdigest()},
        "library": {"name": library.name, "sha256": hashlib.sha256(library.read_bytes()).hexdigest()},
        "binding_sha256": hashlib.sha256(Path(binding).read_bytes()).hexdigest() if binding else None,
        "summary": {"functions": len(functions), "bound_functions": sum(f["bound"] for f in functions),
                    "typedefs": len(types), "enums": len(enums),
                    "enum_members": sum(len(e["members"]) for e in enums), "macros": len(macros),
                    "missing_exports": sorted(function_names - symbols),
                    "unknown_bindings": sorted(bound - function_names),
                    "functions_requiring": dict(sorted(features.items())),
                    "functions_without_known_type_blockers": sum(not f["requires"] for f in functions)},
        "functions": functions, "types": types, "enums": enums, "macros": macros,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--header", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--binding", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--target", default=TARGET)
    parser.add_argument("--clang-arg", action="append", default=[])
    parser.add_argument("--clang-python-path", default=os.environ.get("OBY_LIBCLANG_PYTHON_PATH") or
                        (str(ROOT / "build/native-tools") if (ROOT / "build/native-tools/clang").is_dir() else None))
    args = parser.parse_args()
    try:
        report = inventory(args.header, args.library, args.binding, args.target,
                           args.clang_arg, args.clang_python_path)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"raylib inventory failed: {error}\n")
    print(json.dumps(report["summary"], indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
