#!/usr/bin/env python3
# Writes parquet_thrift_view.{hpp,cpp} from parquet.thrift: a view of each struct, its strings pointing into the bytes
# it was decoded from and its lists into a ArenaAllocator, decoded by ThriftCompactReader without virtual calls and
# printed as thrift's printTo prints the struct of parquet_types.h. Run it after generate.sh.
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

WIRE = {
    "i8": "BYTE",
    "i16": "I16",
    "i32": "I32",
    "i64": "I64",
    "double": "DOUBLE",
    "string": "BINARY",
    "binary": "BINARY",
}
READ = {
    "i8": "reader.ReadI8()",
    "i16": "reader.ReadI16()",
    "i32": "reader.ReadI32()",
    "i64": "reader.ReadI64()",
    "double": "reader.ReadDouble()",
}
VIEW_BASE = {
    "bool": "bool",
    "i8": "int8_t",
    "i16": "int16_t",
    "i32": "int32_t",
    "i64": "int64_t",
    "double": "double",
    "string": "std::string_view",
    "binary": "std::string_view",
}
DEFAULTS = {("DataPageHeaderV2", "is_compressed"): "true", ("ColumnChunk", "file_offset"): "0"}


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def parse(text):
    enums, structs = {}, {}
    for kind, name, body in re.findall(r"\b(enum|struct|union)\s+(\w+)\s*\{(.*?)\}", text, flags=re.S):
        if kind == "enum":
            enums[name] = [int(v) for v in re.findall(r"\w+\s*=\s*(-?\d+)", body)]
            continue
        fields = []
        for fid, req, ftype, fname in re.findall(r"(\d+)\s*:\s*(required|optional)?\s*([\w<>]+)\s+(\w+)", body):
            fields.append({"id": int(fid), "required": req == "required", "type": ftype, "name": fname})
        structs[name] = fields
    return enums, structs


def wire_type(ftype, enums):
    if ftype.startswith("list<"):
        return "LIST"
    if ftype in WIRE:
        return WIRE[ftype]
    if ftype in enums:
        return "I32"
    return "STRUCT"


def view_type(ftype, enums):
    if ftype.startswith("list<"):
        return f"ArenaSpan<{view_type(ftype[5:-1], enums)}>"
    if ftype in VIEW_BASE:
        return VIEW_BASE[ftype]
    if ftype in enums:
        return f"duckdb_parquet::{ftype}::type"
    return ftype


def struct_order(structs):
    order, seen = [], set()

    def visit(name):
        if name in seen:
            return
        seen.add(name)
        for field in structs[name]:
            if field["type"] in structs:
                visit(field["type"])
        order.append(name)

    for name in structs:
        visit(name)
    return order


def enum_reader(name, values):
    lines = [f"inline duckdb_parquet::{name}::type Read{name}(ThriftCompactReader &reader) {{",
             "\tconst auto value = reader.ReadI32();", "\tswitch (value) {"]
    for value in sorted(set(values)):
        lines.append(f"\tcase {value}:")
    lines.append(f"\t\treturn static_cast<duckdb_parquet::{name}::type>(value);")
    lines.append("\tdefault:")
    lines.append(f'\t\tThriftCompactReader::ThrowEnum("{name}", value);')
    lines.append("\t}")
    lines.append("}")
    return lines


def view_struct(name, fields, enums, structs):
    lines = [f"struct {name} {{"]
    for field in fields:
        default = DEFAULTS.get((name, field["name"]))
        init = f" = {default}" if default else ("" if field["type"] in structs else " {}")
        lines.append(f"\t{view_type(field['type'], enums)} {field['name']}{init};")
    optional = [f for f in fields if not f["required"]]
    if optional:
        lines.append("\tstruct Isset {")
        for field in optional:
            default = "true" if (name, field["name"]) in DEFAULTS else "false"
            lines.append(f"\t\tbool {field['name']} = {default};")
        lines.append("\t} __isset;")
    lines.append("};")
    return lines


def read_value(ftype, target, enums, indent):
    if ftype in READ:
        return [f"{indent}{target} = {READ[ftype]};"]
    if ftype in ("string", "binary"):
        return [f"{indent}{target} = reader.ReadBinaryView();"]
    if ftype in enums:
        return [f"{indent}{target} = Read{ftype}(reader);"]
    return [f"{indent}ThriftRead(reader, arena, {target});"]


def read_list(element, target, enums, indent):
    lines = [f"{indent}const auto list = reader.ReadList();"]
    if element == "bool":
        lines.append(f"{indent}if (list.size && !ThriftCompactReader::IsBool(list.type)) {{")
    else:
        lines.append(f"{indent}if (list.size && list.type != ThriftCompactReader::{wire_type(element, enums)}) {{")
    lines.append(f'{indent}\tThriftCompactReader::Throw("a list has elements of another type");')
    lines.append(f"{indent}}}")
    lines.append(f"{indent}auto elements = ArenaSpan<{view_type(element, enums)}>::Allocate(arena, list.size);")
    lines.append(f"{indent}for (uint32_t i = 0; i < list.size; i++) {{")
    if element == "bool":
        lines.append(f"{indent}\telements[i] = reader.ReadListBool();")
    else:
        lines += read_value(element, "elements[i]", enums, indent + "\t")
    lines.append(f"{indent}}}")
    lines.append(f"{indent}{target} = elements;")
    return lines


def struct_reader(name, fields, enums):
    lines = [f"void ThriftRead(ThriftCompactReader &reader, ArenaAllocator &arena, {name} &value) {{",
             "\treader.BeginStruct();"]
    required = [f for f in fields if f["required"]]
    for field in required:
        lines.append(f"\tbool isset_{field['name']} = false;")
    lines.append("\tint16_t last_id = 0;")
    lines.append("\twhile (true) {")
    lines.append("\t\tconst auto field = reader.ReadField(last_id);")
    lines.append("\t\tif (field.type == ThriftCompactReader::STOP) {")
    lines.append("\t\t\tbreak;")
    lines.append("\t\t}")
    lines.append("\t\tlast_id = field.id;")
    if fields:
        lines.append("\t\tswitch (field.id) {")
        for field in fields:
            ftype, fname = field["type"], field["name"]
            lines.append(f"\t\tcase {field['id']}:")
            if ftype == "bool":
                lines.append("\t\t\tif (ThriftCompactReader::IsBool(field.type)) {")
                lines.append(f"\t\t\t\tvalue.{fname} = field.type == ThriftCompactReader::BOOLEAN_TRUE;")
            else:
                lines.append(f"\t\t\tif (field.type == ThriftCompactReader::{wire_type(ftype, enums)}) {{")
                if ftype.startswith("list<"):
                    lines += read_list(ftype[5:-1], f"value.{fname}", enums, "\t\t\t\t")
                else:
                    lines += read_value(ftype, f"value.{fname}", enums, "\t\t\t\t")
            if field["required"]:
                lines.append(f"\t\t\t\tisset_{fname} = true;")
            else:
                lines.append(f"\t\t\t\tvalue.__isset.{fname} = true;")
            lines.append("\t\t\t} else {")
            lines.append("\t\t\t\treader.Skip(field.type);")
            lines.append("\t\t\t}")
            lines.append("\t\t\tbreak;")
        lines.append("\t\tdefault:")
        lines.append("\t\t\treader.Skip(field.type);")
        lines.append("\t\t\tbreak;")
        lines.append("\t\t}")
    else:
        lines.append("\t\treader.Skip(field.type);")
    lines.append("\t}")
    lines.append("\treader.EndStruct();")
    for field in required:
        lines.append(f"\tif (!isset_{field['name']}) {{")
        lines.append(f'\t\tThriftCompactReader::ThrowMissing("{name}", "{field["name"]}");')
        lines.append("\t}")
    lines.append("}")
    return lines


def print_value(ftype, expr, enums, indent):
    if ftype.startswith("list<"):
        return ([f'{indent}out << "[";', f"{indent}for (size_t i = 0; i < {expr}.size(); i++) {{",
                 f"{indent}\tif (i) {{", f'{indent}\t\tout << ", ";', f"{indent}\t}}"]
                + print_value(ftype[5:-1], f"{expr}[i]", enums, indent + "\t")
                + [f"{indent}}}", f'{indent}out << "]";'])
    if ftype in ("string", "binary"):
        return [f"{indent}out << {expr};"]
    if ftype in VIEW_BASE or ftype in enums:
        return [f"{indent}out << duckdb_apache::thrift::to_string({expr});"]
    return [f"{indent}ThriftPrint(out, {expr});"]


def struct_printer(name, fields, enums):
    lines = [f"void ThriftPrint(std::ostream &out, const {name} &value) {{", f'\tout << "{name}(";']
    for i, field in enumerate(fields):
        prefix = '", " << ' if i else ""
        lines.append(f'\tout << {prefix}"{field["name"]}=";')
        if field["required"]:
            lines += print_value(field["type"], f"value.{field['name']}", enums, "\t")
        else:
            lines.append(f"\tif (value.__isset.{field['name']}) {{")
            lines += print_value(field["type"], f"value.{field['name']}", enums, "\t\t")
            lines.append("\t} else {")
            lines.append('\t\tout << "<null>";')
            lines.append("\t}")
    lines.append('\tout << ")";')
    lines.append("}")
    lines.append("")
    lines.append(f"std::ostream &operator<<(std::ostream &out, const {name} &value) {{")
    lines.append("\tThriftPrint(out, value);")
    lines.append("\treturn out;")
    lines.append("}")
    return lines


def outputs(enums, structs):
    banner = ["// Generated by third_party/parquet/generate_reader.py from parquet.thrift; do not edit.", ""]
    order = struct_order(structs)
    header = banner + ["#pragma once", "", '#include "parquet_types.h"', '#include "thrift_view.hpp"', "",
                       "#include <ostream>", "", "namespace duckdb_parquet_view {", "", "using duckdb::ArenaAllocator;",
                       "using duckdb::ThriftCompactReader;", "using duckdb::ArenaSpan;", ""]
    for name, values in enums.items():
        header += enum_reader(name, values) + [""]
    for name in order:
        header += view_struct(name, structs[name], enums, structs) + [""]
    for name in order:
        header.append(f"void ThriftRead(ThriftCompactReader &reader, ArenaAllocator &arena, {name} &value);")
        header.append(f"void ThriftPrint(std::ostream &out, const {name} &value);")
        header.append(f"std::ostream &operator<<(std::ostream &out, const {name} &value);")
    header += ["", "} // namespace duckdb_parquet_view", ""]
    source = banner + ['#include "parquet_thrift_view.hpp"', '#include "thrift/TToString.h"', "",
                       "namespace duckdb_parquet_view {", ""]
    for name in order:
        source += struct_reader(name, structs[name], enums) + [""]
        source += struct_printer(name, structs[name], enums) + [""]
    source += ["} // namespace duckdb_parquet_view", ""]
    return {"parquet_thrift_view.hpp": "\n".join(header), "parquet_thrift_view.cpp": "\n".join(source)}


def main():
    with open(os.path.join(HERE, "parquet.thrift")) as f:
        enums, structs = parse(strip_comments(f.read()))
    check = sys.argv[1:] == ["--check"]
    stale = []
    for name, text in outputs(enums, structs).items():
        path = os.path.join(HERE, name)
        current = open(path).read() if os.path.exists(path) else None
        if current == text:
            continue
        if check:
            stale.append(name)
        else:
            with open(path, "w") as f:
                f.write(text)
    if stale:
        sys.exit("stale: " + ", ".join(stale))


if __name__ == "__main__":
    main()
