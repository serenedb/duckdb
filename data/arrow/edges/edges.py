import pathlib
import struct

HERE = pathlib.Path(__file__).parent

SECONDS = 0
TYPE_INT, TYPE_FLOAT, TYPE_UTF8, TYPE_DECIMAL, TYPE_LIST, TYPE_UNION, TYPE_DURATION = 2, 3, 5, 7, 12, 14, 18
HEADER_SCHEMA, HEADER_RECORD_BATCH = 1, 3
METADATA_V5 = 4


def pad(out, size, ahead=0):
    out += bytes(-(len(out) + ahead) % size)


def string(text):
    def write(out):
        pad(out, 4)
        start = len(out)
        out += struct.pack("<I", len(text)) + text.encode() + b"\0"
        return start

    return write


def integers(values):
    def write(out):
        pad(out, 4)
        start = len(out)
        out += struct.pack(f"<I{len(values)}i", len(values), *values)
        return start

    return write


def structs(rows):
    def write(out):
        pad(out, 8, 4)
        start = len(out)
        out += struct.pack("<I", len(rows)) + b"".join(struct.pack("<qq", *row) for row in rows)
        return start

    return write


def tables(items):
    def write(out):
        pad(out, 4)
        start = len(out)
        out += struct.pack("<I", len(items)) + bytes(4 * len(items))
        for i, item in enumerate(items):
            slot = start + 4 + 4 * i
            struct.pack_into("<I", out, slot, item(out) - slot)
        return start

    return write


def table(*fields):
    def write(out):
        offsets = []
        size = 4
        for field in fields:
            width = 0 if field is None else 4 if callable(field) else struct.calcsize(field[0])
            size += -size % width if width else 0
            offsets.append(size if width else 0)
            size += width
        vtable = struct.pack(f"<HH{len(fields)}H", 4 + 2 * len(fields), size, *offsets)
        pad(out, 8, len(vtable))
        out += vtable
        start = len(out)
        out += struct.pack("<i", len(vtable)) + bytes(size - 4)
        for field, offset in zip(fields, offsets):
            if callable(field):
                struct.pack_into("<I", out, start + offset, field(out) - start - offset)
            elif field is not None:
                struct.pack_into("<" + field[0], out, start + offset, field[1])
        return start

    return write


def message(header_type, header, body=b""):
    out = bytearray(4)
    root = table(("h", METADATA_V5), ("B", header_type), header, ("q", len(body)))(out)
    struct.pack_into("<I", out, 0, root)
    pad(out, 8)
    return struct.pack("<Ii", 0xFFFFFFFF, len(out)) + bytes(out) + body


class Column:
    def __init__(self, name, type_id, type_table, values, buffers, children=()):
        self.name = name
        self.type_id = type_id
        self.type_table = type_table
        self.values = values
        self.buffers = buffers
        self.children = children

    def field(self):
        children = tables([child.field() for child in self.children])
        return table(string(self.name), ("B", 1), ("B", self.type_id), self.type_table, None, children)

    def nodes(self):
        nulls = sum(value is None for value in self.values)
        return [(len(self.values), nulls)] + [node for child in self.children for node in child.nodes()]

    def all_buffers(self):
        validity = [b""]
        if self.type_id == TYPE_UNION:
            validity = []
        elif None in self.values:
            bits = sum(1 << i for i, value in enumerate(self.values) if value is not None)
            validity = [bits.to_bytes((len(self.values) + 7) // 8, "little")]
        return validity + self.buffers + [data for child in self.children for data in child.all_buffers()]


def fixed(width, values, hidden):
    return b"".join((hidden if value is None else value).to_bytes(width, "little", signed=True) for value in values)


def integer(name, width, values, hidden=0):
    return Column(name, TYPE_INT, table(("i", width * 8), ("B", 1)), values, [fixed(width, values, hidden)])


def double(name, values):
    return Column(name, TYPE_FLOAT, table(("h", 2)), values, [struct.pack(f"<{len(values)}d", *values)])


def duration(name, unit, values, hidden=0):
    return Column(name, TYPE_DURATION, table(("h", unit)), values, [fixed(8, values, hidden)])


def decimal(name, bits, precision, scale, values, hidden=0):
    type_table = table(("i", precision), ("i", scale), ("i", bits))
    return Column(name, TYPE_DECIMAL, type_table, values, [fixed(bits // 8, values, hidden)])


def text(name, values):
    data = [(value or "").encode() for value in values]
    offsets = [sum(len(value) for value in data[:i]) for i in range(len(data) + 1)]
    return Column(name, TYPE_UTF8, table(), values, [struct.pack(f"<{len(offsets)}i", *offsets), b"".join(data)])


def lists(name, values, child):
    offsets = [sum(len(value or []) for value in values[:i]) for i in range(len(values) + 1)]
    elements = child("l", [element for value in values for element in value or []])
    return Column(name, TYPE_LIST, table(), values, [struct.pack(f"<{len(offsets)}i", *offsets)], [elements])


def sparse_union(name, type_ids, members):
    tags = bytes(type_ids[i % len(members)] for i in range(len(members[0].values)))
    return Column(name, TYPE_UNION, table(("h", 0), integers(type_ids)), list(tags), [tags], members)


def write_stream(name, columns, shift=0):
    schema = table(None, tables([column.field() for column in columns]))
    body = bytearray()
    spans = []
    for column in columns:
        for data in column.all_buffers():
            pad(body, 8)
            if data:
                body += bytes(shift)
            spans.append((len(body), len(data)))
            body += data
    pad(body, 8)
    rows = len(columns[0].values)
    nodes = [node for column in columns for node in column.nodes()]
    batch = table(("q", rows), structs(nodes), structs(spans))
    with open(HERE / name, "wb") as out:
        out.write(message(HEADER_SCHEMA, schema))
        out.write(message(HEADER_RECORD_BATCH, batch, bytes(body)))
        out.write(struct.pack("<Ii", 0xFFFFFFFF, 0))


write_stream(
    "hidden_values.arrows",
    [
        integer("id", 4, [0, 1, 2]),
        duration("dur", SECONDS, [1, None, 3], hidden=2**63 - 1),
        decimal("d128", 128, 5, 2, [12345, None, -12345], hidden=2**127 - 1),
        decimal("d256", 256, 40, 1, [10**40 - 1, None, 1 - 10**40], hidden=2**255 - 1),
    ],
)

write_stream(
    "decimal_overflow.arrows",
    [
        integer("id", 4, [0, 1, 2]),
        decimal("d32", 32, 4, 1, [9999, 2**15, -9999]),
        decimal("d64", 64, 9, 2, [10**9 - 1, -(2**31) - 1, 1 - 10**9]),
        decimal("d128", 128, 18, 0, [10**18 - 1, 2**64, 1 - 10**18]),
        decimal("d256_small", 256, 4, 1, [9999, 2**64, -9999]),
        decimal("d256", 256, 38, 3, [10**38 - 1, 2**127, 1 - 10**38]),
    ],
)

write_stream(
    "union_type_ids.arrows",
    [
        integer("id", 4, [0, 1, 2, 3]),
        sparse_union("high", [7, 5], [integer("i", 4, [10, 11, None, 13]), text("s", ["a", "b", "c", "d"])]),
        sparse_union("swapped", [1, 0], [integer("i", 4, [10, 11, 12, 13]), text("s", ["a", None, "c", "d"])]),
    ],
)

rows = range(2100)
write_stream(
    "unaligned.arrows",
    [
        integer("id", 4, list(rows)),
        integer("i16", 2, [i % 30000 for i in rows]),
        integer("i64", 8, [None if i % 7 == 0 else i * 10**12 for i in rows], hidden=-1),
        double("f64", [i / 4 for i in rows]),
        decimal("d128", 128, 38, 3, [i * 10**20 + i for i in rows]),
        decimal("d256", 256, 60, 5, [i * 10**50 - i for i in rows]),
        text("s", [None if i % 11 == 0 else "text ä " * (i % 5) + str(i) for i in rows]),
        lists("l", [None if i % 13 == 0 else [i] * (i % 4) for i in rows], lambda name, values: integer(name, 8, values)),
    ],
    shift=1,
)
