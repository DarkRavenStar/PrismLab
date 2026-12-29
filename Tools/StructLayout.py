# Tools/StructLayout.py
"""Struct layout report: which records of the headers waste the most bytes on padding.

Usage:
  python -I Tools/StructLayout.py [HEADER ...] [--min-percent N] [--output FILE] [--target TRIPLE] [--exclude REGEX]
                                  [--include-dir DIR ...] [--clang PATH]

Options:
  HEADER
      A path as the #include lines of the project write it, relative to Source/ (Render/Mesh.h).
      The default list is DEFAULT_HEADERS.

  --min-percent N
      Prints the records whose padding is more than this percent of their size. Default 10.

Finding clang++, in this order:
  - LLVM_ROOT.
  - The LLVM folder of the Visual Studio found through vswhere.
  - A LLVM install.
  - PATH.
  This is the same search as Tools/Toolchains.py.

How it works:
  Compiles one translation unit that includes the headers with `-fsyntax-only -Xclang -fdump-record-layouts-complete`.
  Reads the size, alignment and field offsets of every record from the dump.
  Prints the records over the limit, the worst first.
  Nothing is built: the headers must compile without generated files (the default list does).

Padding counted per record:
  implicit
      Bytes no field covers: a gap between two fields, or the tail before the record's size.
      This is what the compiler inserted.

  explicit
      Bytes of fields named like padding (m_Padding, m_Reserved).
      The author spelled the padding out, often to match a GPU layout. They are real storage that carries no data.

Counting rules:
  - A bit-field covers the whole bytes its bits touch.
  - A record nested inside another is reported on its own row, and its padding is not counted again in the outer row.
  - A field whose size is unknown (a type clang could not measure) is assumed to fill the gap up to the next field.
    So it never adds padding. The row says how many such fields it has.

Why -fdump-record-layouts-complete and not -fdump-record-layouts-simple:
  With clang 19 the simple form prints bit offsets without field names or types.
      That cannot tell a field's size from padding after it.
  The readable form names every field and its type.
  The type sizes the dump does not give (u32, f32, a handle type) are asked from clang in a second run of static_assert probes.

Exit code:
  - 0: the report was printed, also when no record is over the limit.
  - 2: clang was not found or the headers did not compile.
"""

import argparse
import importlib.util
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

# Public headers of the data-heavy modules (plain structs: GPU rows, tables, handles, history rows); every path compiles alone.
DEFAULT_HEADERS = (
    "Render/Mesh.h",
    "Render/RenderTables.h",
    "Render/Cull.h",
    "Render/Lights.h",
    "Render/PackedVertex.h",
    "Render/ViewerDrawLists.h",
    "Render/GPUCuller.h",
    "Render/Occlusion.h",
    "Render/FrameSlots.h",
    "Render/ModelMaterial.h",
    "Render/ParticleDesc.h",
    "Render/DescriptorSetCache.h",
    "Scene/Scene.h",
    "Scene/Transform.h",
    "Jobs/JobSystem.h",
    "Jobs/JobSystemTypes.h",
    "Core/Allocator.h",
    "Core/HandlePool.h",
    "Core/SlotTable.h",
    "Graph/Graph.h",
    "Graph/GraphTypes.h",
    "Undo/HistoryRows.h",
    "Undo/UndoRows.h",
    "UI/GraphView.h",
)

DEFAULT_TARGET = "x86_64-pc-windows-msvc"  # clang++ of Visual Studio targets 32-bit x86 unless told otherwise
DEFAULT_MIN_PERCENT = 10.0
# Records of the standard library, the Windows and C runtime headers and the vendored libraries are not ours to reorder.
DEFAULT_EXCLUDE = r"^(std|stdext|ImGui|tracy|ankerl)::|^(timespec|stat|tm|type_info)$|^_|^Vk|^SDL|^Im[A-Z]|\(unnamed|\(anonymous|\(lambda"
EXPLICIT_PADDING_NAME = re.compile(r"pad|reserved", re.IGNORECASE)
POINTER_BYTES = 8  # the default target is 64-bit; --target changes it (pointer_bytes_of)

# Architecture (first part of the target triple) -> pointer bytes.
ARCHITECTURE_POINTER_BYTES = {
    "x86_64": 8,
    "amd64": 8,
    "aarch64": 8,
    "arm64": 8,
    "arm64e": 8,
    "riscv64": 8,
    "i386": 4,
    "i486": 4,
    "i586": 4,
    "i686": 4,
    "x86": 4,
    "arm": 4,
    "armv6": 4,
    "armv7": 4,
    "armv7a": 4,
    "thumbv7": 4,
    "riscv32": 4,
    "wasm32": 4,
}

CLANG_TIMEOUT_SECONDS = 600
ERROR_LINES_SHOWN = 12

# Sizes that no target changes (long, wchar_t and size_t are probed instead).
BUILTIN_SIZES = {
    "bool": 1,
    "char": 1,
    "signed char": 1,
    "unsigned char": 1,
    "short": 2,
    "unsigned short": 2,
    "int": 4,
    "unsigned int": 4,
    "float": 4,
    "long long": 8,
    "unsigned long long": 8,
    "double": 8,
    "_Bool": 1,
    "__m128": 16,
}

DUMP_HEADER = "*** Dumping AST Record Layout"
LINE = re.compile(r"^\s*(?P<offset>\d+)?(?::(?P<low>\d+)-(?P<high>\d+))? \|(?P<indent> *)(?P<text>.*)$")
RECORD_KEYWORD = re.compile(r"^(struct|class|union|enum) ")
ARRAY_SUFFIX = re.compile(r"^(?P<element>.*?)(?P<dimensions>(?:\[\d+\])+)$")
SIZEOF_FOOTER = re.compile(r"sizeof=(\d+), align=(\d+)")
PROBE_ERROR = re.compile(r"error: .*: probe:(\d+)\s*$")
PROBE_VALUE = re.compile(r"expression evaluates to '(\d+) == 0'")
INDENT_STEP = 2  # the dump indents each nesting level by two spaces after the one after the bar
UNPROBEABLE = ("(unnamed", "(anonymous", "(lambda")


@dataclass
class Member:
    name: str
    type: str
    offset: int  # bytes from the start of the record
    bit_high: int | None = None  # last bit (within the byte at offset) of a bit-field, None for an ordinary field
    bit_low: int = 0
    is_empty: bool = False  # an empty base or field: no storage
    is_pointer_to_table: bool = False  # the hidden vftable or vbtable pointer


@dataclass
class Record:
    name: str
    keyword: str
    size: int = 0
    align: int = 1
    members: list = field(default_factory=list)


@dataclass
class Row:
    name: str
    size: int
    align: int
    implicit_padding: int
    explicit_padding: int
    unknown_fields: int

    @property
    def padding(self):
        return self.implicit_padding + self.explicit_padding

    @property
    def percent(self):
        return 100.0 * self.padding / self.size if self.size else 0.0


def split_member(text):
    """(type, name, is_base, is_empty) of the text of one member line of the dump; the name is empty for a base class."""

    is_empty = text.endswith(" (empty)")

    if is_empty:
        text = text[: -len(" (empty)")]

    for suffix in (" (base)", " (virtual base)"):
        if text.endswith(suffix):
            return text[: -len(suffix)], "", True, is_empty

    if "(unnamed" in text or "(anonymous" in text:
        return text, "", False, is_empty

    head, _, name = text.rpartition(" ")

    return head, name, False, is_empty


def parse_records(text):
    """Every record of a clang `-fdump-record-layouts-complete` output, with its direct members (nested lines are skipped).
    A record that has no sizeof footer (a truncated dump) is dropped."""

    records = []

    for block in text.split(DUMP_HEADER)[1:]:
        record = None

        for line in block.splitlines():
            match = LINE.match(line)

            if not match:
                continue

            body = match.group("text")
            depth = (len(match.group("indent")) - 1) // INDENT_STEP

            if match.group("offset") is None:
                footer = SIZEOF_FOOTER.search(body)

                if footer and record is not None:
                    record.size, record.align = int(footer.group(1)), int(footer.group(2))

                continue

            if record is None:
                header = body.removesuffix(" (empty)")
                keyword, _, name = header.partition(" ")
                record = Record(name=name, keyword=keyword)
                continue

            if depth != 1:
                continue

            offset = int(match.group("offset"))

            if body.startswith("(") and body.endswith("pointer)"):
                record.members.append(Member(name=body, type=body, offset=offset, is_pointer_to_table=True))
                continue

            member_type, name, _, is_empty = split_member(body)
            high = match.group("high")

            record.members.append(
                Member(
                    name=name or member_type,
                    type=member_type,
                    offset=offset,
                    bit_high=int(high) if high is not None else None,
                    bit_low=int(match.group("low") or 0),
                    is_empty=is_empty,
                )
            )

        if record is not None and record.size:
            records.append(record)

    return records


def pointer_bytes_of(target):
    """(bytes of a pointer, whether the triple's architecture is known) for a clang target triple; an unknown one keeps POINTER_BYTES."""

    architecture = target.split("-")[0].lower()
    known = ARCHITECTURE_POINTER_BYTES.get(architecture)

    if known is None:
        return POINTER_BYTES, False

    return known, True


def lookup_size(type_text, sizes, pointer_bytes=POINTER_BYTES):
    """Bytes of a type: from `sizes`, an array of such a type, a pointer, or a builtin; None when none of them knows it."""

    if type_text in sizes:
        return sizes[type_text]

    array = ARRAY_SUFFIX.match(type_text)

    if array:
        element = lookup_size(array.group("element"), sizes, pointer_bytes)
        count = 1

        for dimension in re.findall(r"\[(\d+)\]", array.group("dimensions")):
            count *= int(dimension)

        return None if element is None else element * count

    stripped = RECORD_KEYWORD.sub("", type_text)

    if stripped in sizes:
        return sizes[stripped]

    if type_text.endswith(("*", "&")):
        return pointer_bytes

    return BUILTIN_SIZES.get(stripped.replace("const ", "").replace("volatile ", "").strip())


def merged_length(intervals):
    total = 0
    end = 0

    for start, stop in sorted(intervals):
        start = max(start, end)

        if stop > start:
            total += stop - start
            end = stop

    return total


def record_row(record, sizes, pointer_bytes=POINTER_BYTES):
    """The Row of one record, or None when it has no storage (an empty record has a placeholder byte)."""

    ordered = sorted(range(len(record.members)), key=lambda index: record.members[index].offset)
    covering = []  # (start, stop, is_explicit_padding)
    unknown = 0

    for position, index in enumerate(ordered):
        member = record.members[index]

        if member.is_empty:
            continue

        if member.is_pointer_to_table:
            stop = member.offset + pointer_bytes
        elif member.bit_high is not None:
            stop = member.offset + member.bit_high // 8 + 1
        else:
            width = lookup_size(member.type, sizes, pointer_bytes)

            if width is None:
                unknown += 1
                later = [record.members[i].offset for i in ordered[position + 1 :] if record.members[i].offset > member.offset]
                width = (later[0] if later else record.size) - member.offset

            stop = member.offset + width

        start = member.offset + (member.bit_low // 8 if member.bit_high is not None else 0)
        covering.append((start, min(stop, record.size), bool(EXPLICIT_PADDING_NAME.search(member.name))))

    if not covering:
        return None

    covered = merged_length([(start, stop) for start, stop, _ in covering])
    real = merged_length([(start, stop) for start, stop, is_padding in covering if not is_padding])

    return Row(
        name=record.name,
        size=record.size,
        align=record.align,
        implicit_padding=record.size - covered,
        explicit_padding=covered - real,
        unknown_fields=unknown,
    )


def scope_of(record_name):
    """The namespace (or class) a record is declared in: render::Vertex -> render; the dump prints member types relative to it."""

    return record_name.split("<")[0].rpartition("::")[0]


def member_types(records, known_sizes, pointer_bytes=POINTER_BYTES):
    """The distinct (scope, type text) of the members of `records` that lookup_size cannot measure with `known_sizes`."""

    sizes = known_sizes
    wanted = {}

    for record in records:
        for member in record.members:
            if member.is_empty or member.is_pointer_to_table or member.bit_high is not None:
                continue

            if lookup_size(member.type, sizes, pointer_bytes) is not None:
                continue

            element = ARRAY_SUFFIX.sub(lambda match: match.group("element"), member.type)

            if not any(word in element for word in UNPROBEABLE):
                wanted[(scope_of(record.name), element)] = None

    return list(wanted)


def split_scope(scope, record_names):
    """(namespace, record) of a scope name: `render::Outer` is the namespace `render` and the record `render::Outer` when Outer is
    one of `record_names`; a scope that starts no record is all namespace."""

    parts = scope.split("::")

    for count in range(1, len(parts) + 1):
        if "::".join(parts[:count]) in record_names:
            return "::".join(parts[: count - 1]), scope

    return scope, ""


def probe_source(includes, probes, record_names=()):
    """The translation unit whose failing static_asserts tell the size of each (scope, type): `probe:<index>` in the message.
    A type is written inside its scope, because the dump prints names relative to it: in `namespace X {` for a namespace, and in the
    body of a struct derived from the record for a record scope (`namespace` cannot open a class), so a member type of a nested
    record resolves. A record that is final, a union or has a private member type stays unmeasured (its field counts as unknown)."""

    lines = [f'#include "{header}"' for header in includes]

    for position, scope in enumerate(dict.fromkeys(scope for scope, _ in probes)):
        namespace, record = split_scope(scope, set(record_names))

        body = [
            f'static_assert(sizeof({type_text}) == 0, "probe:{index}");'
            for index, (probe_scope, type_text) in enumerate(probes)
            if probe_scope == scope
        ]

        if record:
            body = [f"struct ProbeScope{position} : {record}", "{", *body, "};"]

        if namespace:
            body = [f"namespace {namespace}", "{", *body, "}"]

        lines += body

    return "\n".join(lines) + "\n"


def parse_probe_output(text, probes):
    """(scope, type text) -> bytes from the diagnostics of a probe_source run; a type clang could not measure is left out."""

    sizes = {}
    pending = None

    for line in text.splitlines():
        error = PROBE_ERROR.search(line)

        if error:
            pending = int(error.group(1))
            continue

        value = PROBE_VALUE.search(line)

        if value and pending is not None and pending < len(probes):
            sizes[probes[pending]] = int(value.group(1))
            pending = None

    return sizes


def rows_from_clang_output(text, type_sizes=None, min_percent=DEFAULT_MIN_PERCENT, exclude=DEFAULT_EXCLUDE, pointer_bytes=POINTER_BYTES):
    """Rows (worst padding share first) of the records in a `-fdump-record-layouts-complete` output with more than min_percent
    padding. `type_sizes` adds (scope, type text) -> bytes for what the dump does not say (u32, a handle); no clang is started."""

    records = [record for record in parse_records(text) if not re.search(exclude, record.name)]
    sizes = {record.name: record.size for record in parse_records(text)}
    scoped = type_sizes or {}
    rows = []

    for record in records:
        scope = scope_of(record.name)

        row = record_row(
            record,
            {**sizes, **{type_text: size for (probe_scope, type_text), size in scoped.items() if probe_scope == scope}},
            pointer_bytes,
        )

        if row is not None:
            rows.append(row)

    rows = [row for row in rows if row.percent > min_percent]

    return sorted(rows, key=lambda row: (-row.percent, -row.padding, row.name))


def format_table(rows, scanned, min_percent):
    header = f"{'pad %':>6} {'pad B':>6} {'implicit B':>10} {'explicit B':>10} {'size B':>6} {'align B':>7}  record"
    lines = [header]

    for row in rows:
        note = f"  ({row.unknown_fields} field size(s) unknown)" if row.unknown_fields else ""

        lines.append(
            f"{row.percent:6.1f} {row.padding:6d} {row.implicit_padding:10d} {row.explicit_padding:10d} {row.size:6d} {row.align:7d}  "
            f"{row.name}{note}"
        )

    lines.append(f"{len(rows)} of {scanned} records have more than {min_percent:g} percent padding")

    return "\n".join(lines) + "\n"


def find_clang(explicit):
    """Path of clang++: --clang, else the same search as Tools/Toolchains.py (LLVM_ROOT, Visual Studio, LLVM, PATH); or None."""

    if explicit:
        return shutil.which(explicit) or (explicit if Path(explicit).is_file() else None)

    folder = tool_common.load_tool("Toolchains").find_llvm()

    return shutil.which("clang++", path=str(folder)) if folder else None


def run_clang(clang, flags, source):
    return subprocess.run(
        [clang, *flags, "-x", "c++", "-"],
        input=source,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=CLANG_TIMEOUT_SECONDS,
    )


def normalise_header(header):
    return header[len("Source/") :] if header.startswith("Source/") else header


def main(argv=None):
    parser = argparse.ArgumentParser(description="Rank the records of the headers by padding (clang record layouts).")
    parser.add_argument("headers", nargs="*", help="headers relative to Source/ (default: the data headers of the modules)")
    parser.add_argument("--min-percent", type=float, default=DEFAULT_MIN_PERCENT, help="show records with more padding than this")
    parser.add_argument("--output", help="also write the table to this file")

    parser.add_argument(
        "--target",
        default=DEFAULT_TARGET,
        help=f"clang target triple (default {DEFAULT_TARGET} on every OS; sizes of long and pointers follow it)",
    )

    parser.add_argument("--exclude", default=DEFAULT_EXCLUDE, help="regex of record names left out of the report")
    parser.add_argument("--include-dir", action="append", default=[], help="extra include directory (repeatable)")
    parser.add_argument("--clang", help="clang++ to use instead of searching")
    args = parser.parse_args(argv)

    clang = find_clang(args.clang)

    if clang is None:
        print(
            "StructLayout: clang++ not found. Install the LLVM component of Visual Studio, or set LLVM_ROOT (folder with bin/clang++), "
            "or put clang++ on PATH, or pass --clang.",
            file=sys.stderr,
        )

        return 2

    headers = [normalise_header(header) for header in args.headers] or list(DEFAULT_HEADERS)
    missing = [header for header in headers if not (ROOT / "Source" / header).is_file()]

    if missing:
        print("StructLayout: not found under Source/: " + ", ".join(missing), file=sys.stderr)

        return 2

    pointer_bytes, is_known = pointer_bytes_of(args.target)

    if not is_known:
        print(f"StructLayout: unknown architecture in --target {args.target}; pointers are assumed {pointer_bytes} bytes", file=sys.stderr)

    flags = [
        "-std=c++20",
        f"--target={args.target}",
        "-fsyntax-only",
        "-ferror-limit=0",
        "-fno-color-diagnostics",
        "-fno-caret-diagnostics",
        "-I",
        str(ROOT / "Source"),
        "-I",
        str(ROOT / "ThirdParty"),
    ]

    for directory in args.include_dir:
        flags += ["-I", directory]

    source = "".join(f'#include "{header}"\n' for header in headers)
    dump = run_clang(clang, flags + ["-Xclang", "-fdump-record-layouts-complete"], source)

    if dump.returncode != 0 or DUMP_HEADER not in dump.stdout:
        errors = [line for line in dump.stderr.splitlines() if "error" in line][:ERROR_LINES_SHOWN]
        print("StructLayout: the headers did not compile with " + clang, file=sys.stderr)
        print("\n".join(errors) or dump.stderr[-2000:], file=sys.stderr)

        return 2

    records = parse_records(dump.stdout)
    kept = [record for record in records if not re.search(args.exclude, record.name)]
    probes = member_types(kept, {record.name: record.size for record in records}, pointer_bytes)
    sizes = {}

    if probes:
        probe = run_clang(clang, flags, probe_source(headers, probes, {record.name for record in records}))
        sizes = parse_probe_output(probe.stderr, probes)

    rows = rows_from_clang_output(dump.stdout, sizes, args.min_percent, args.exclude, pointer_bytes)
    table = format_table(rows, len(kept), args.min_percent)
    sys.stdout.write(table)

    if args.output:
        Path(args.output).write_text(table, encoding="utf-8", newline="\n")

    return 0


if __name__ == "__main__":
    sys.exit(main())
