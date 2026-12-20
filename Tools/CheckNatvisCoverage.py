# Tools/CheckNatvisCoverage.py
"""Every table struct of Source/ has a natvis entry or a row in Tools/natvis_missing.toml.

Usage: python -I Tools/CheckNatvisCoverage.py [--selftest]
A table struct is `struct <Name>Table` or `struct <Name>Tables` defined (not only declared) in a header below Source/. It is covered
when a Source/**/*.natvis file has a <Type Name="..."> that names it as a whole word (`render::InstanceTable`,
`core::SlotTable<*>`). One without an entry needs a row in the `missing` list, and a row whose struct has an entry by now (or no longer
exists) is reported, so the list only shrinks. The text of the entry is not judged: Cmake/CheckNatvis.py checks the files and a
debugger session is the final test.
--selftest first runs the check on fixtures and requires each fault to be reported, then checks the real tree.
Exit code: 0 clean, 1 an uncovered table, a stale row, or a failed self-test.
"""

import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TABLE_STRUCT = re.compile(
    r"^[ \t]*(?:template\s*<[^>]*>\s*)?(?:struct|class)\s+(?:alignas\([^)]*\)\s+|\[\[[^\]]*\]\]\s+)*(\w*Tables?)\b[^;{]*\{", re.MULTILINE
)
TYPE_NAME = re.compile(r'<Type\s+Name="([^"]*)"')
XML_COMMENT = re.compile(r"<!--.*?-->", re.DOTALL)
TEMPLATE_ARGUMENTS = re.compile(r"(?:&lt;|<)[^\"]*(?:&gt;|>)")


def table_structs(header_texts):
    """{struct name: number of definitions} of the table structs defined in the header texts (two namespaces may each define one)."""
    counts = {}
    for text in header_texts:
        for match in TABLE_STRUCT.finditer(text):
            counts[match.group(1)] = counts.get(match.group(1), 0) + 1
    return counts


def natvis_names(natvis_texts):
    """The last name of every <Type Name="..."> outside comments, without namespace and template arguments (`core::SlotTable<*>`
    gives SlotTable; `render::MeshTable::Row` gives Row; `core::Handle<render::MeshTable>` gives Handle)."""
    names = []
    for text in natvis_texts:
        for name in TYPE_NAME.findall(XML_COMMENT.sub("", text)):
            names.append(TEMPLATE_ARGUMENTS.sub("", name).split("::")[-1].strip())
    return names


def problems(structs, type_names, missing):
    """Messages for {struct: definitions}, the natvis last names and the set of rows; a struct defined in two namespaces needs two entries."""
    found = []
    for struct in sorted(structs):
        covered = sum(1 for name in type_names if name == struct) >= structs[struct]
        if not covered and struct not in missing:
            found.append(f"{struct}: no natvis entry (add one to a Source/**/*.natvis, or a row to Tools/natvis_missing.toml)")
        elif covered and struct in missing:
            found.append(f"{struct}: has a natvis entry now: remove it from Tools/natvis_missing.toml")
    for struct in sorted(set(missing) - set(structs)):
        found.append(f"{struct}: a row for a table struct that no longer exists: remove it")
    return found


def selftest():
    failures = 0
    headers = ["struct AlphaTable\n{\n};\nstruct BetaTables {\n};\nstruct GammaTable;\n"]
    names = ["AlphaTable", "BetaTablesExtra"]
    cases = (
        ("covered by a whole-word entry", headers, names, [], ["BetaTables: no natvis entry"]),
        ("a row covers the missing one", headers, names, ["BetaTables"], []),
        ("a stale row", headers, names, ["BetaTables", "AlphaTable"], ["AlphaTable: has a natvis entry now"]),
        ("a row for a struct that is gone", headers, names, ["BetaTables", "Gone"], ["Gone: a row for a table struct"]),
        ("alignas", ["struct alignas(64) CTable\n{\n};\n"], [], [], ["CTable: no natvis entry"]),
        ("a base class", ["struct DTable : Base\n{\n};\n"], [], [], ["DTable: no natvis entry"]),
        (
            "class and an attribute",
            ["class ETable\n{\n};\nstruct [[nodiscard]] FTable // x\n{\n};\n"],
            [],
            ["FTable"],
            ["ETable: no natvis entry"],
        ),
        ("a template definition", ["template <typename T>\nstruct GTable\n{\n};\n"], [], [], ["GTable: no natvis entry"]),
        ("a forward declaration is no definition", ["struct HTable;\nstruct ITable : Base;\n"], [], [], []),
        (
            "a nested type entry does not cover the table",
            ["struct JTable\n{\n};\n"],
            natvis_names(['<Type Name="x::JTable::Row">']),
            [],
            ["JTable: no natvis entry"],
        ),
        (
            "a template argument does not cover the table",
            ["struct KTable\n{\n};\n"],
            natvis_names(['<Type Name="core::Handle&lt;x::KTable&gt;">']),
            [],
            ["KTable: no natvis entry"],
        ),
        (
            "a commented-out entry does not cover it",
            ["struct LTable\n{\n};\n"],
            natvis_names(['<!-- <Type Name="LTable"> -->']),
            [],
            ["LTable: no natvis entry"],
        ),
        ("a template entry covers it", ["struct MTable\n{\n};\n"], natvis_names(['<Type Name="core::MTable&lt;*&gt;">']), [], []),
        (
            "two definitions need two entries",
            ["struct NTable\n{\n};\n", "struct NTable\n{\n};\n"],
            ["NTable"],
            [],
            ["NTable: no natvis entry"],
        ),
    )
    for name, header_texts, type_names, missing, expected in cases:
        found = [
            message[: len(expected[0])] if expected else message
            for message in problems(table_structs(header_texts), type_names, set(missing))
        ]
        if expected and found != expected or not expected and found:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1
    return failures


def main(arguments):
    failures = selftest() if "--selftest" in arguments else 0
    headers = [
        path.read_text(encoding="utf-8", errors="replace")
        for path in sorted((ROOT / "Source").rglob("*.h"))
        if "ThirdParty" not in path.parts
    ]
    natvis = [path.read_text(encoding="utf-8", errors="replace") for path in sorted((ROOT / "Source").rglob("*.natvis"))]
    missing = set(tomllib.loads((ROOT / "Tools" / "natvis_missing.toml").read_text(encoding="utf-8"))["missing"])
    found = problems(table_structs(headers), natvis_names(natvis), missing)
    for message in found:
        print(f"check_natvis_coverage: FAIL: {message}")
    if not found:
        print(f"check_natvis_coverage: ok, {sum(table_structs(headers).values())} table structs, {len(missing)} without a visualiser yet")
    return 1 if failures or found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
