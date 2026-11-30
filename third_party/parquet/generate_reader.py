#!/usr/bin/env python3
# Writes parquet_thrift_reader.{hpp,cpp}: the parquet structs of parquet_types.h read from Thrift's compact protocol
# by ThriftCompactReader, without virtual calls. Run it after generate.sh.
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

BASE = {
    "bool": (None, "bool"),
    "i8": ("BYTE", "int8_t"),
    "i16": ("I16", "int16_t"),
    "i32": ("I32", "int32_t"),
    "i64": ("I64", "int64_t"),
    "double": ("DOUBLE", "double"),
    "string": ("BINARY", "std::string"),
    "binary": ("BINARY", "std::string"),
}
READ = {
    "i8": "reader.ReadI8()",
    "i16": "reader.ReadI16()",
    "i32": "reader.ReadI32()",
    "i64": "reader.ReadI64()",
    "double": "reader.ReadDouble()",
}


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
        for fid, req, ftype, fname in re.findall(
                r"(\d+)\s*:\s*(required|optional)?\s*([\w<>]+)\s+(\w+)", body):
            fields.append({"id": int(fid), "required": req == "required", "type": ftype, "name": fname})
        structs[name] = {"union": kind == "union", "fields": fields}
    return enums, structs


def issets(header):
    result = {}
    for name, body in re.findall(r"typedef struct _(\w+)__isset \{(.*?)\} _\1__isset;", header, flags=re.S):
        result[name] = set(re.findall(r"bool (\w+) :1;", body))
    return result


def wire_type(ftype, enums):
    if ftype.startswith("list<"):
        return "LIST"
    if ftype in BASE:
        return BASE[ftype][0]
    if ftype in enums:
        return "I32"
    return "STRUCT"


def read_value(ftype, target, enums, indent):
    if ftype in READ:
        return [f"{indent}{target} = {READ[ftype]};"]
    if ftype in ("string", "binary"):
        return [f"{indent}reader.ReadBinary({target});"]
    if ftype in enums:
        return [f"{indent}{target} = Read{ftype}(reader);"]
    return [f"{indent}ThriftRead(reader, {target});"]


def read_list(element, target, enums, indent):
    lines = [f"{indent}const auto list = reader.ReadList();"]
    if element == "bool":
        lines.append(f"{indent}if (list.size && !ThriftCompactReader::IsBool(list.type)) {{")
    else:
        lines.append(f"{indent}if (list.size && list.type != ThriftCompactReader::{wire_type(element, enums)}) {{")
    lines.append(f'{indent}\tThriftCompactReader::Throw("a list has elements of another type");')
    lines.append(f"{indent}}}")
    lines.append(f"{indent}{target}.clear();")
    lines.append(f"{indent}{target}.resize(list.size);")
    lines.append(f"{indent}for (uint32_t i = 0; i < list.size; i++) {{")
    if element == "bool":
        lines.append(f"{indent}\t{target}[i] = reader.ReadListBool();")
    else:
        lines += read_value(element, f"{target}[i]", enums, indent + "\t")
    lines.append(f"{indent}}}")
    return lines


def struct_reader(name, struct, enums, isset):
    fields = struct["fields"]
    lines = [f"void ThriftRead(ThriftCompactReader &reader, {name} &value) {{", "\treader.BeginStruct();"]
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
            if fname in isset:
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


def enum_reader(name, values):
    lines = [f"static {name}::type Read{name}(ThriftCompactReader &reader) {{",
             "\tconst auto value = reader.ReadI32();", "\tswitch (value) {"]
    for value in sorted(set(values)):
        lines.append(f"\tcase {value}:")
    lines.append(f"\t\treturn static_cast<{name}::type>(value);")
    lines.append("\tdefault:")
    lines.append(f'\t\tThriftCompactReader::ThrowEnum("{name}", value);')
    lines.append("\t}")
    lines.append("}")
    return lines


def main():
    with open(os.path.join(HERE, "parquet.thrift")) as f:
        enums, structs = parse(strip_comments(f.read()))
    with open(os.path.join(HERE, "parquet_types.h")) as f:
        isset = issets(f.read())
    banner = ["// Generated by third_party/parquet/generate_reader.py from parquet.thrift; do not edit.", ""]
    header = banner + ["#pragma once", "", '#include "parquet_types.h"', '#include "thrift_compact_reader.hpp"', "",
                       "namespace duckdb_parquet {", "", "using duckdb::ThriftCompactReader;", ""]
    for name in structs:
        header.append(f"void ThriftRead(ThriftCompactReader &reader, {name} &value);")
    header += ["", "} // namespace duckdb_parquet", ""]
    source = banner + ['#include "parquet_thrift_reader.hpp"', "", "namespace duckdb_parquet {", ""]
    for name, values in enums.items():
        source += enum_reader(name, values) + [""]
    for name, struct in structs.items():
        source += struct_reader(name, struct, enums, isset.get(name, set())) + [""]
    source += ["} // namespace duckdb_parquet", ""]
    outputs = {"parquet_thrift_reader.hpp": "\n".join(header), "parquet_thrift_reader.cpp": "\n".join(source)}
    check = sys.argv[1:] == ["--check"]
    stale = []
    for name, text in outputs.items():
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
