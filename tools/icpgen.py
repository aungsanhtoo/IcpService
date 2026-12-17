#!/usr/bin/env python3
"""icpgen - generate the C++, C# and Python definitions of an IcpService service from one
TOML definition file, so every language describes the methods the same way.

    python tools/icpgen.py idl/device.toml --cpp device.icp.hpp --csharp Device.icp.cs --python device_icp.py
    python tools/icpgen.py idl/device.toml --python device_icp.py --check     # exit 1 if out of date

Definition file (format: idl/README.md):

    service = "Device"

    [structs.MoveResult]
    fields = [["code", "i32"], ["position", "f64"]]

    [methods.Measure]
    version = 1
    params  = [["channel", "i32"], ["gain", "inout f64"], ["unit", "out string"]]
    returns = "i32"

Needs Python 3.11 or newer (tomllib) and nothing else. Output is deterministic: the same
input gives the same bytes, so generated files can be committed and checked with --check.
"""

from __future__ import annotations

import argparse
import keyword
import re
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path

GENERATOR = "tools/icpgen.py"

# ---- model -------------------------------------------------------------------------------

SCALARS = ("bool", "i32", "i64", "u64", "f64", "string", "bytes")
MAP_KEYS = ("string", "i32", "i64", "u64", "bool")
DIRECTIONS = ("in", "inout", "out")


class DefinitionError(Exception):
    """A mistake in the definition file; the message names the place."""


@dataclass(frozen=True)
class TypeRef:
    kind: str                       # a scalar name, "array", "map", "struct" or "void"
    args: tuple["TypeRef", ...] = ()
    name: str = ""                  # struct name

    def __str__(self) -> str:
        if self.kind == "array":
            return f"array<{self.args[0]}>"
        if self.kind == "map":
            return f"map<{self.args[0]}, {self.args[1]}>"
        return self.name if self.kind == "struct" else self.kind

    def structs(self) -> list[str]:
        """Struct names this type uses."""
        if self.kind == "struct":
            return [self.name]
        return [s for a in self.args for s in a.structs()]


VOID = TypeRef("void")


@dataclass
class Member:
    name: str
    type: TypeRef
    direction: str = "in"
    doc: str = ""


@dataclass
class Struct:
    name: str
    fields: list[Member]
    doc: str = ""


@dataclass
class Method:
    name: str
    version: int
    params: list[Member]
    returns: TypeRef
    doc: str = ""


@dataclass
class Service:
    name: str
    methods: list[Method]
    structs: list[Struct]           # in dependency order
    doc: str = ""
    cpp_namespace: str = ""
    csharp_namespace: str = ""
    source: str = ""


# Names that are keywords in one of the three languages cannot be used, so the same name
# works everywhere (parameter names are not part of the signature, but they become C++,
# C# and Python identifiers).
CPP_KEYWORDS = set("""
alignas alignof and and_eq asm auto bitand bitor bool break case catch char char8_t char16_t
char32_t class compl concept const consteval constexpr constinit const_cast continue co_await
co_return co_yield decltype default delete do double dynamic_cast else enum explicit export
extern false float for friend goto if inline int long mutable namespace new noexcept not not_eq
nullptr operator or or_eq private protected public register reinterpret_cast requires return
short signed sizeof static static_assert static_cast struct switch template this thread_local
throw true try typedef typeid typename union unsigned using virtual void volatile wchar_t while
xor xor_eq""".split())
CSHARP_KEYWORDS = set("""
abstract as base bool break byte case catch char checked class const continue decimal default
delegate do double else enum event explicit extern false finally fixed float for foreach goto if
implicit in int interface internal is lock long namespace new null object operator out override
params private protected public readonly ref return sbyte sealed short sizeof stackalloc static
string struct switch this throw true try typeof uint ulong unchecked unsafe ushort using virtual
void volatile while""".split())
RESERVED = {"self", "icp"}          # Python stubs take self; generated Python imports icp
IDENTIFIER = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


def check_name(name: object, where: str) -> str:
    if not isinstance(name, str) or not IDENTIFIER.match(name):
        raise DefinitionError(f"{where}: {name!r} is not a valid name (letters, digits, _; not starting with a digit)")
    for language, words in (("C++", CPP_KEYWORDS), ("C#", CSHARP_KEYWORDS)):
        if name in words:
            raise DefinitionError(f"{where}: {name!r} is a {language} keyword; choose another name")
    if keyword.iskeyword(name) or keyword.issoftkeyword(name) or name in RESERVED:
        raise DefinitionError(f"{where}: {name!r} is reserved in Python; choose another name")
    if name.startswith("__") or name.endswith("__"):
        raise DefinitionError(f"{where}: {name!r}: names with double underscores are reserved")
    return name


def parse_type(text: object, where: str, structs: set[str]) -> TypeRef:
    """i32, string, array<T>, map<K, V> or a struct name."""
    if not isinstance(text, str):
        raise DefinitionError(f"{where}: the type must be a string, got {text!r}")
    tokens = re.findall(r"[A-Za-z_][A-Za-z0-9_]*|[<>,]|\S", text)
    pos = 0

    def take() -> str:
        nonlocal pos
        if pos >= len(tokens):
            raise DefinitionError(f"{where}: type {text!r} ends early")
        pos += 1
        return tokens[pos - 1]

    def expect(token: str) -> None:
        got = take()
        if got != token:
            raise DefinitionError(f"{where}: type {text!r}: expected '{token}', found '{got}'")

    def one() -> TypeRef:
        word = take()
        if word == "array":
            expect("<")
            elem = one()
            expect(">")
            return TypeRef("array", (elem,))
        if word == "map":
            expect("<")
            key = one()
            if key.kind not in MAP_KEYS:
                raise DefinitionError(f"{where}: map keys must be one of {', '.join(MAP_KEYS)}, not {key}")
            expect(",")
            value = one()
            expect(">")
            return TypeRef("map", (key, value))
        if word in SCALARS:
            return TypeRef(word)
        if word in structs:
            return TypeRef("struct", name=word)
        if word == "void":
            raise DefinitionError(f"{where}: void is only allowed as 'returns' (or leave 'returns' out)")
        raise DefinitionError(f"{where}: unknown type {word!r}; use {', '.join(SCALARS)}, array<T>, map<K, V> "
                              f"or a struct defined in [structs]")

    result = one()
    if pos != len(tokens):
        raise DefinitionError(f"{where}: unexpected '{tokens[pos]}' in type {text!r}")
    return result


def parse_member(entry: object, where: str, structs: set[str], directions: bool) -> Member:
    """["name", "type"] or ["name", "type", "description"]; with directions, the type may
    start with in, inout or out."""
    if not isinstance(entry, list) or len(entry) not in (2, 3) or not all(isinstance(x, str) for x in entry):
        raise DefinitionError(f"{where}: expected [\"name\", \"type\"] or [\"name\", \"type\", \"description\"], got {entry!r}")
    name = check_name(entry[0], where)
    where = f"{where} '{name}'"
    type_text = entry[1].strip()
    direction = "in"
    first, _, rest = type_text.partition(" ")
    if first in DIRECTIONS:
        if not directions:
            raise DefinitionError(f"{where}: struct fields have no direction")
        direction, type_text = first, rest.strip()
    return Member(name, parse_type(type_text, where, structs), direction, entry[2] if len(entry) == 3 else "")


def _table(value: object, where: str) -> dict:
    if not isinstance(value, dict):
        raise DefinitionError(f"{where}: expected a table")
    return value


def _check_keys(table: dict, allowed: set[str], where: str) -> None:
    unknown = sorted(set(table) - allowed)
    if unknown:
        raise DefinitionError(f"{where}: unknown key(s) {', '.join(unknown)}; allowed: {', '.join(sorted(allowed))}")


def load(path: str | Path) -> Service:
    """Read and check a definition file."""
    path = Path(path)
    try:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
    except tomllib.TOMLDecodeError as ex:
        raise DefinitionError(f"{path.name}: not valid TOML: {ex}") from None
    return parse(data, path.name)


def parse(data: dict, source: str = "<definition>") -> Service:
    _check_keys(data, {"service", "description", "cpp", "csharp", "structs", "methods"}, source)
    if "service" not in data:
        raise DefinitionError(f"{source}: 'service = \"Name\"' is missing")
    service_name = check_name(data["service"], f"{source}: service")

    raw_structs = _table(data.get("structs", {}), f"{source}: [structs]")
    struct_names = set(raw_structs)
    structs: dict[str, Struct] = {}
    for name, body in raw_structs.items():
        where = f"{source}: struct {name}"
        check_name(name, where)
        body = _table(body, where)
        _check_keys(body, {"fields", "description"}, where)
        fields = body.get("fields")
        if not isinstance(fields, list) or not fields:
            raise DefinitionError(f"{where}: 'fields' must list at least one field")
        members = [parse_member(f, f"{where} field", struct_names, directions=False) for f in fields]
        _no_duplicates([m.name for m in members], f"{where}: field")
        structs[name] = Struct(name, members, str(body.get("description", "")))

    raw_methods = _table(data.get("methods", {}), f"{source}: [methods]")
    if not raw_methods:
        raise DefinitionError(f"{source}: no [methods.Name] defined")
    methods = []
    for name, body in raw_methods.items():
        where = f"{source}: method {name}"
        check_name(name, where)
        body = _table(body, where)
        _check_keys(body, {"version", "params", "returns", "description"}, where)
        version = body.get("version", 1)
        if not isinstance(version, int) or isinstance(version, bool) or not 1 <= version <= 2**32 - 1:
            raise DefinitionError(f"{where}: version must be a whole number from 1")
        params = body.get("params", [])
        if not isinstance(params, list):
            raise DefinitionError(f"{where}: 'params' must be a list")
        members = [parse_member(p, f"{where} parameter", struct_names, directions=True) for p in params]
        _no_duplicates([m.name for m in members], f"{where}: parameter")
        returns = body.get("returns", "void")
        result = VOID if returns == "void" else parse_type(returns, f"{where} returns", struct_names)
        methods.append(Method(name, version, members, result, str(body.get("description", ""))))
    _no_duplicates([service_name, *structs, *(m.name for m in methods)], f"{source}: name")

    cpp = _table(data.get("cpp", {}), f"{source}: [cpp]")
    _check_keys(cpp, {"namespace"}, f"{source}: [cpp]")
    csharp = _table(data.get("csharp", {}), f"{source}: [csharp]")
    _check_keys(csharp, {"namespace"}, f"{source}: [csharp]")
    cpp_ns = cpp.get("namespace", _snake(service_name))
    cs_ns = csharp.get("namespace", service_name)
    for part in cpp_ns.split("::"):
        check_name(part, f"{source}: [cpp] namespace")
    for part in cs_ns.split("."):
        check_name(part, f"{source}: [csharp] namespace")

    return Service(service_name, methods, _ordered(structs, source), str(data.get("description", "")),
                   cpp_ns, cs_ns, source)


def _no_duplicates(names: list[str], what: str) -> None:
    seen = set()
    for name in names:
        if name in seen:
            raise DefinitionError(f"{what} {name!r} is used twice")
        seen.add(name)
    lower = {}
    for name in names:   # C# properties are PascalCase: "code" and "Code" would collide
        if name.lower() in lower and lower[name.lower()] != name:
            raise DefinitionError(f"{what}s {lower[name.lower()]!r} and {name!r} differ only in case")
        lower[name.lower()] = name


def _ordered(structs: dict[str, Struct], source: str) -> list[Struct]:
    """Structs after the structs they contain (file order otherwise); cycles are refused,
    because a struct cannot contain itself by value."""
    done: list[Struct] = []
    state: dict[str, str] = {}

    def visit(name: str, chain: list[str]) -> None:
        if state.get(name) == "done":
            return
        if state.get(name) == "visiting":
            raise DefinitionError(f"{source}: structs contain each other: {' -> '.join(chain + [name])}")
        state[name] = "visiting"
        for f in structs[name].fields:
            for used in f.type.structs():
                visit(used, chain + [name])
        state[name] = "done"
        done.append(structs[name])

    for name in structs:
        visit(name, [])
    return done


def _snake(name: str) -> str:
    return re.sub(r"(?<!^)(?=[A-Z])", "_", name).lower()


def _pascal(name: str) -> str:
    return name[:1].upper() + name[1:]


# ---- C++ ---------------------------------------------------------------------------------


def cpp_type(t: TypeRef) -> str:
    simple = {"bool": "bool", "i32": "std::int32_t", "i64": "std::int64_t", "u64": "std::uint64_t", "f64": "double",
              "string": "std::string", "bytes": "icp::bytes", "void": "void"}
    if t.kind in simple:
        return simple[t.kind]
    if t.kind == "array":
        return f"std::vector<{cpp_type(t.args[0])}>"
    if t.kind == "map":
        return f"std::map<{cpp_type(t.args[0])}, {cpp_type(t.args[1])}>"
    return t.name


def _cpp_param(p: Member, for_handler: bool) -> str:
    """Method template argument, or the handler parameter (T, const T& or T&)."""
    t = cpp_type(p.type)
    if not for_handler:
        return {"in": t, "inout": f"icp::InOut<{t}>", "out": f"icp::Out<{t}>"}[p.direction]
    if p.direction != "in":
        return f"{t}&"
    return t if p.type.kind in ("bool", "i32", "i64", "u64", "f64") else f"const {t}&"


def _cpp_comment(doc: str, indent: str = "") -> list[str]:
    return [f"{indent}// {line}".rstrip() for line in doc.strip().splitlines()] if doc.strip() else []


def _cpp_signature_comment(m: Method) -> str:
    params = ", ".join(f"{'' if p.direction == 'in' else p.direction + ' '}{p.type} {p.name}" for p in m.params)
    return f"// {m.returns} {m.name}({params})   version {m.version}"


def generate_cpp(s: Service) -> str:
    ns = s.cpp_namespace
    q = f"::{ns}::"
    out = [f"// Generated by {GENERATOR} from {s.source} - do not edit; change the definition file instead.",
           "#pragma once", "", '#include "icp.hpp"', "",
           "#include <cstdint>", "#include <map>", "#include <string>", "#include <vector>", ""]
    if s.doc:
        out += _cpp_comment(s.doc) + [""]
    if s.structs:
        out += [f"namespace {ns} {{", ""]
        for st in s.structs:
            out += _cpp_comment(st.doc)
            out.append(f"struct {st.name} {{")
            for f in st.fields:
                out.append(f"  {cpp_type(f.type)} {f.name}{{}};" + (f"   // {f.doc}" if f.doc else ""))
            out.append(f"  MSGPACK_DEFINE({', '.join(f.name for f in st.fields)})")
            out += ["};", ""]
        out += [f"}}  // namespace {ns}", ""]
        for st in s.structs:
            out.append(f'ICP_STRUCT_NAME({q[2:]}{st.name}, "{st.name}");')
        out.append("")

    out += [f"namespace {ns} {{", "", "// ---- methods: caller and server share these objects", ""]
    for m in s.methods:
        out += _cpp_comment(m.doc)
        out.append(_cpp_signature_comment(m))
        args = ", ".join(_cpp_param(p, False) for p in m.params)
        names = ", ".join(f'"{p.name}"' for p in m.params)
        out.append(f"inline const icp::Method<{cpp_type(m.returns)}({args})> {m.name}{{")
        out.append(f'    "{m.name}", {m.version}, {{{names}}}}};')
        out.append("")

    proxy = f"{s.name}Proxy"
    out += ["// ---- caller side: every method bound to one peer or client", "",
            f"class {proxy} {{", " public:"]
    for arg in ("const std::string& peer", "const icp::Client& client"):
        var = arg.split()[-1]
        inits = ", ".join(f"{m.name}({q}{m.name}.bind({var}))" for m in s.methods)
        out.append(f"  explicit {proxy}({arg})")
        out.append(f"      : {inits} {{}}")
    out.append("")
    for m in s.methods:
        out.append(f"  icp::Bound<decltype({q}{m.name})> {m.name};")
    out += ["};", ""]

    service = f"{s.name}Service"
    out += ["// ---- server side: implement this class, then serve it", "",
            f"class {service} {{", " public:", f"  virtual ~{service}() = default;", ""]
    for m in s.methods:
        params = ", ".join(f"{_cpp_param(p, True)} {p.name}" for p in m.params)
        out.append(f"  virtual {cpp_type(m.returns)} {m.name}({params}) = 0;")
    out += ["};", ""]

    def handlers(add: str) -> list[str]:
        lines = []
        for m in s.methods:
            params = ", ".join(f"{_cpp_param(p, True)} {p.name}" for p in m.params)
            call = ", ".join(p.name for p in m.params)
            lines.append(f"  {add}({q}{m.name}, [&service]({params}) {{ return service.{m.name}({call}); }});")
        return lines

    out += [f"// Serves every method on the process-wide default server; 'service' must live as long",
            "// as the process (the default server is never destroyed).",
            f"inline void serve({service}& service) {{"] + handlers("icp::serve") + ["}", ""]
    out += [f"// Registers every method on a server before start(); 'service' must outlive the server.",
            f"inline icp::Server& register_service(icp::Server& server, {service}& service) {{"]
    out += handlers("server.on") + ["  return server;", "}", "", f"}}  // namespace {ns}", ""]
    return "\n".join(out)


# ---- C# ----------------------------------------------------------------------------------


def cs_type(t: TypeRef) -> str:
    simple = {"bool": "bool", "i32": "int", "i64": "long", "u64": "ulong", "f64": "double", "string": "string",
              "bytes": "byte[]", "void": "void"}
    if t.kind in simple:
        return simple[t.kind]
    if t.kind == "array":
        return f"{cs_type(t.args[0])}[]"
    if t.kind == "map":
        return f"Dictionary<{cs_type(t.args[0])}, {cs_type(t.args[1])}>"
    return t.name


def _xml(text: str) -> str:
    return text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def _cs_doc(doc: str, indent: str) -> list[str]:
    if not doc.strip():
        return []
    lines = doc.strip().splitlines()
    if len(lines) == 1:
        return [f"{indent}/// <summary>{_xml(lines[0])}</summary>"]
    return [f"{indent}/// <summary>"] + [f"{indent}/// {_xml(line)}".rstrip() for line in lines] + [f"{indent}/// </summary>"]


def generate_csharp(s: Service) -> str:
    out = ["// <auto-generated>", f"// Generated by {GENERATOR} from {s.source} - do not edit; change the definition file instead.",
           "// </auto-generated>", "#nullable enable", "", "using System.Collections.Generic;", "using IcpService;",
           "using MessagePack;", "", f"namespace {s.csharp_namespace};", ""]
    for st in s.structs:
        out += _cs_doc(st.doc, "")
        out.append(f'[IcpStruct("{st.name}"), MessagePackObject]')
        out.append(f"public sealed record {st.name}(")
        fields = [f"    [property: Key({i})] {cs_type(f.type)} {_pascal(f.name)}" for i, f in enumerate(st.fields)]
        out.append(",\n".join(fields) + ");")
        out.append("")
    out += _cs_doc(s.doc, "")
    out += [f"public interface I{s.name}", "{"]
    for i, m in enumerate(s.methods):
        if i:
            out.append("")
        out += _cs_doc(m.doc, "    ")
        params = ", ".join(f"{ {'in': '', 'inout': 'ref ', 'out': 'out '}[p.direction]}{cs_type(p.type)} {p.name}"
                           for p in m.params)
        out.append(f'    [IcpMethod("{m.name}", Version = {m.version})]')
        out.append(f"    {cs_type(m.returns)} {m.name}({params});")
    out += ["}", ""]
    return "\n".join(out)


# ---- Python ------------------------------------------------------------------------------


def py_type(t: TypeRef) -> str:
    simple = {"bool": "bool", "i32": "int", "i64": "icp.i64", "u64": "icp.u64", "f64": "float", "string": "str",
              "bytes": "bytes", "void": "None"}
    if t.kind in simple:
        return simple[t.kind]
    if t.kind == "array":
        return f"list[{py_type(t.args[0])}]"
    if t.kind == "map":
        return f"dict[{py_type(t.args[0])}, {py_type(t.args[1])}]"
    return t.name


def _py_doc(doc: str, indent: str) -> list[str]:
    if not doc.strip():
        return []
    text = doc.strip().replace('"""', r'\"\"\"')
    lines = text.splitlines()
    if len(lines) == 1:
        return [f'{indent}"""{lines[0]}"""']
    return [f'{indent}"""{lines[0]}'] + [f"{indent}{line}".rstrip() for line in lines[1:]] + [f'{indent}"""']


def generate_python(s: Service) -> str:
    out = [f'"""Generated by {GENERATOR} from {s.source} - do not edit; change the definition file instead.']
    if s.doc:
        out += ["", *s.doc.strip().splitlines()]
    out += ['"""', "", "from dataclasses import dataclass", "", "import icpservice as icp", "",
            f"__all__ = {[s.name] + [st.name for st in s.structs]!r}", "", ""]
    for st in s.structs:
        out += [f'@icp.struct("{st.name}")', "@dataclass", f"class {st.name}:"]
        out += _py_doc(st.doc, "    ")
        for f in st.fields:
            out.append(f"    {f.name}: {py_type(f.type)}" + (f"   # {f.doc}" if f.doc else ""))
        out += ["", ""]
    out += ["@icp.interface", f"class {s.name}:"]
    out += _py_doc(s.doc or f"The {s.name} service: icp.proxy({s.name}, peer) to call it, icp.serve({s.name}, impl) to serve it.", "    ")
    for m in s.methods:
        out.append("")
        params = "".join(f", {p.name}: " + {"in": py_type(p.type), "inout": f"icp.InOut[{py_type(p.type)}]",
                                              "out": f"icp.Out[{py_type(p.type)}]"}[p.direction] for p in m.params)
        out.append(f'    @icp.method("{m.name}", version={m.version})')
        out.append(f"    def {m.name}(self{params}) -> {py_type(m.returns)}:")
        out += _py_doc(m.doc, "        ")
        out.append("        ...")
    out.append("")
    return "\n".join(out)


# ---- command line ------------------------------------------------------------------------

GENERATORS = {"cpp": generate_cpp, "csharp": generate_csharp, "python": generate_python}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="icpgen", description=__doc__.split("\n\n")[0])
    parser.add_argument("definition", help="TOML definition file, e.g. idl/device.toml")
    parser.add_argument("--cpp", metavar="FILE", help="write the C++ header (icp.hpp method objects, proxy, service)")
    parser.add_argument("--csharp", metavar="FILE", help="write the C# file (interface and records)")
    parser.add_argument("--python", metavar="FILE", help="write the Python module (interface class and dataclasses)")
    parser.add_argument("--check", action="store_true",
                        help="write nothing; exit 1 if a given file differs from what would be generated")
    args = parser.parse_args(argv)
    targets = {lang: getattr(args, lang) for lang in GENERATORS if getattr(args, lang)}
    if not targets:
        parser.error("give at least one of --cpp, --csharp, --python")
    try:
        service = load(args.definition)
    except (DefinitionError, OSError) as ex:
        print(f"icpgen: {ex}", file=sys.stderr)
        return 2

    stale = []
    for lang, target in targets.items():
        text = GENERATORS[lang](service)
        path = Path(target)
        current = path.read_text(encoding="utf-8") if path.is_file() else None
        if args.check:
            if current != text:
                stale.append(str(path))
        elif current != text:   # unchanged files keep their time stamp: no needless rebuilds
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8", newline="\n")
    if stale:
        print("icpgen: out of date: " + ", ".join(stale), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
