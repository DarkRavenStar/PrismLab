# tools/include_order.py
"""Include rule: quote the project's and third-party headers and sort every include run into six groups ([header.incl.order]).

WHAT IT IS FOR
    docs/style/CodingStandard.h rule [header.incl.order]: every non-standard header is included with
    quotes, and each run of includes has six groups. This script applies the rule to the repository and checks it;
    .clang-format (IncludeBlocks: Regroup, IncludeCategories) keeps the grouping and the sort on format.

THE SIX GROUPS (a blank line between groups, each sorted case-sensitively by path)
    1 the file's own header (same stem as a .cpp), first include run of the file only
    2 standard library `<vector>` (angle, no dot, no slash)
    3 other angled headers: C library, operating system and SDK (`<windows.h>`, `<sys/stat.h>`, `<android/log.h>`);
      `<windows.h>` sorts first in the group (the Windows SDK headers need it before them)
    4 third-party headers, quoted (`"SDL3/SDL.h"`, `"doctest/doctest.h"`, `"imgui.h"`)
    5 same-folder and folder-relative headers, quoted (`"Fiber.h"`, `"../Fixture.h"`, `"FrameGraph/FrameGraph.h"`)
    6 project headers, quoted, include-root-relative (`"Core/Assert.h"`; first folder is a module in PROJECT_PREFIXES)
    The classification looks at the text of the include only (no file lookups), so clang-format, which sees the same text,
    reaches the same result. `--selftest` compares the two (it reads the IncludeCategories from .clang-format).

WHAT IT CHANGES
    1. `<Core/X.h>`, `<imgui.h>`, `<doctest/doctest.h>`, `<FileIo.h>` (tools/common) and `<X.category.inl>` become quoted.
       Standard, C library, operating-system and SDK headers stay angled.
    2. A quoted-to-be include is NOT quoted when a file of that name exists next to the including file and is a different
       file than the include-root one (quoted includes look in the including file's folder first: `"Ui/X.h"` in
       Source/Render would find Source/Render/Ui/X.h instead of Engine/Ui/X.h). It stays angled and is counted as "shadowed".
    3. Every run of include lines (blank lines inside a run allowed; a comment line, `#if`, `#define`, code, or a generated
       include ends it) is regrouped, one blank line between groups. Trailing `// comments` travel with their line.
       A line inside a block comment, a raw string or a continued `//` comment is not an include: it is never quoted or moved,
       and it ends the run. An include line that opens such a comment keeps its position and is a run of its own.
    4. Generated includes keep their position: a line that includes `*.systems.inl` or `*.access.inl` is a fixed point, it is
       never moved and it ends the run like a comment does (they are placed after or before the tagged systems on purpose).
       `*.category.inl` is quoted like the others, but, because it sits alone at the end of the header after a comment, stays
       where it is for the same reason (a comment line before it ends the run; it is also a fixed point).
    Line endings and indentation are kept; files are read and written as UTF-8 without newline translation. A file that has
    includes and mixes CRLF and LF cannot be checked: it is not touched, it is reported, and --check and --apply fail.
    Not touched: ThirdParty/ and thirdparty/ folders, build folders, .git, .tooling, tools/metagen/tests and
    tools/CodeFormat (the submodule), tools/style/examples and expected (formatter goldens).

USAGES
    Called by: tools/check.py (lint step: `--selftest` and `--check`), by hand after the rule or a module list changed, and by
    people before a commit that adds includes.

HOW TO USE (from the repository root; `tools/include_order.bat` is the same)
    python -I tools/include_order.py --dry-run   print what would change and a summary, change nothing, exit 0 (the default)
    python -I tools/include_order.py --check     same, exit 1 when a file would change (CI form)
    python -I tools/include_order.py --apply     rewrite the files in place
    python -I tools/include_order.py --selftest  fixtures for every rule and the .clang-format agreement; exit 0 when they hold
    Optional extra arguments: file or folder paths (relative to the repository root) limit the run to them.

HOW TO MAKE YOUR OWN
    A new module folder (Engine/<name> or Source/<name>) goes into PROJECT_PREFIXES and into the `Regex` of the project category
    in .clang-format (tools/style/.clang-format, then tools/style/sync.py). A new library goes into THIRD_PARTY_PREFIXES or
    THIRD_PARTY_FILES and into the third-party category there. `--selftest` fails while the two lists differ.

EXIT CODES
    0 nothing to do (or --dry-run / --apply finished), 1 --check found a file that would change, --check or --apply met a file
    with mixed line endings, or --selftest failed, 2 bad usage.
"""
import os
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Include roots: `<Core/Hash.h>` is Engine/Core/Hash.h, `<Scene/Scene.h>` is Source/Scene/Scene.h, `<FileIo.h>` is tools/common/FileIo.h.
INCLUDE_ROOTS = ("Engine", "Source", "tools/common", ".")
# Modules: the first path component of a project header (the folders directly under Engine/ and Source/).
PROJECT_PREFIXES = (
    "Core/", "Entities/", "Jobs/", "Reflect/", "Platform/", "Profile/", "Ui/", "Undo/", "Graph/", "Compress/", "Test/",
    "App/", "Cli/", "Editor/", "Material/", "Render/", "Scene/",
)
# Vendored libraries included by a library path; quoted, group 4.
THIRD_PARTY_PREFIXES = (
    "SDL3/", "MaterialXCore/", "MaterialXFormat/", "MaterialXGenShader/", "MaterialXGenHlsl/", "MaterialXGenMsl/", "MaterialXGenGlsl/",
    "doctest/", "tracy/", "tinyexr/", "stb/", "cgltf/", "dfdutils/", "offset_allocator/",
)
# Vendored libraries included by one header name.
THIRD_PARTY_FILES = (
    "imgui.h", "mimalloc.h", "meshoptimizer.h", "ktx.h", "volk.h", "vk_mem_alloc.h", "stb_truetype.h", "miniz.h", "mikktspace.h",
    "bc7enc.h", "bc7decomp.h", "rgbcx.h", "astcenc.h", "zstd.h", "xxhash.h", "msdfgen.h", "ft2build.h", "cgltf.h", "tinyexr.h",
    "offset_allocator.h", "offset_allocator.hpp",
)
# Headers found through tools/common (an include directory that is not the repository root); quoted by bare name.
TOOLS_COMMON_HEADERS = ("CppScan.h", "FileIo.h", "ParallelFor.h")
# Sorts first in its group: the Windows SDK headers (dbghelp.h, objbase.h ...) do not compile without it before them. The
# .clang-format category for it has SortPriority 1 for the same reason.
FIRST_ANGLED_HEADER = "windows.h"
# Generated includes that are never moved (the tagged systems come after or before them on purpose).
GENERATED_FIXED_SUFFIXES = (".systems.inl", ".access.inl", ".category.inl")
GENERATED_QUOTE_SUFFIX = ".category.inl"
# Folder names (any depth) that are never rewritten.
SKIP_COMPONENTS = ("ThirdParty", "thirdparty", ".git", ".tooling", "node_modules")
# Repository-relative prefixes (forward slashes) that are never rewritten: golden files and tool fixtures.
SKIP_PREFIXES = (
    "tools/metagen/tests/", "tools/CodeFormat/", "tools/style/examples/", "tools/style/expected/",
)
EXTENSIONS = (".h", ".hpp", ".cpp", ".inl", ".c", ".cc", ".mm")

# Group numbers; they equal the Priority of the matching IncludeCategories entry in .clang-format (own header is 0, set by clang-format).
GROUP_OWN = 0
GROUP_STD = 1
GROUP_ANGLED = 2
GROUP_THIRD_PARTY = 3
GROUP_FOLDER = 4
GROUP_PROJECT = 5

INCLUDE_RE = re.compile(r'^(\s*)#\s*include\s*([<"])([^>"]+)[>"](.*)$')
STD_RE = re.compile(r"^[a-z0-9_]+$")
RAW_STRING_OPEN = re.compile(r'(?<!\w)(?:u8|[uUL])?R"([^ ()\\\t]{0,16})\(')
DIGIT_SEPARATOR_PREFIX = re.compile(r"(?<![\w'])\d[\w']*$")  # a ' after this is part of a number such as 1'000
CONTINUED_LINE_COMMENT = "\\"  # the state after a // comment that ends in a backslash


def is_third_party(path):
    return path.startswith(THIRD_PARTY_PREFIXES) or path in THIRD_PARTY_FILES


def is_project(path):
    return path.startswith(PROJECT_PREFIXES)


def wants_quotes(path):
    """True for an angled include that names a project, vendored or tools/common header."""
    return is_project(path) or is_third_party(path) or path in TOOLS_COMMON_HEADERS or path.endswith(GENERATED_QUOTE_SUFFIX)


def is_fixed(path):
    return path.endswith(GENERATED_FIXED_SUFFIXES)


def group_of(angle, path):
    """The group of an include from its text alone (own header is decided by the caller)."""
    if angle:
        return GROUP_STD if STD_RE.match(path) else GROUP_ANGLED
    if is_third_party(path):
        return GROUP_THIRD_PARTY
    if is_project(path):
        return GROUP_PROJECT
    return GROUP_FOLDER


class Include:
    def __init__(self, indent, angle, path, tail):
        self.indent = indent
        self.angle = angle
        self.path = path
        self.tail = tail  # whatever follows the closing delimiter, a trailing comment included
        self.group = GROUP_PROJECT

    def text(self):
        open_char, close_char = ("<", ">") if self.angle else ('"', '"')
        return f"{self.indent}#include {open_char}{self.path}{close_char}{self.tail}"


class Stats:
    def __init__(self):
        self.files_changed = 0
        self.quoted = 0
        self.shadowed = []  # (file, include path, the file that would be found instead)
        self.mixed_eol = []
        self.fixed_kept = 0

    def merge_counts(self, other):
        self.quoted += other.quoted
        self.shadowed += other.shadowed
        self.fixed_kept += other.fixed_kept


def shadow_of(root, rel_path, path):
    """The file that a quoted include of `path` from `rel_path` would find first when it is not the include-root one, else None."""
    local = root / Path(rel_path).parent / path
    if not local.is_file():
        return None
    for include_root in INCLUDE_ROOTS:
        candidate = root / include_root / path
        if candidate.is_file() and os.path.samefile(candidate, local):
            return None
    return local


def open_after(line, closer):
    """What `line` leaves open for the next one: None, "*/" (a block comment), the end of a raw string, or
    CONTINUED_LINE_COMMENT. `closer` is what the line starts in."""
    if closer == CONTINUED_LINE_COMMENT:
        return closer if line.endswith("\\") else None
    i = 0
    while i < len(line):
        if closer:
            end = line.find(closer, i)
            if end < 0:
                return closer
            i, closer = end + len(closer), None
            continue
        raw = RAW_STRING_OPEN.match(line, i)
        if raw:
            closer = ")" + raw.group(1) + '"'
            i = raw.end()
        elif line.startswith("//", i):
            return CONTINUED_LINE_COMMENT if line.endswith("\\") else None
        elif line.startswith("/*", i):
            closer = "*/"
            i += 2
        elif line[i] == '"' or (line[i] == "'" and not DIGIT_SEPARATOR_PREFIX.search(line[:i])):
            end = i + 1
            while end < len(line) and line[end] != line[i]:
                end += 2 if line[end] == "\\" else 1
            i = end + 1
        else:
            i += 1
    return closer


def scan_includes(lines):
    """Per line: (the include it holds, or None; whether it starts or ends inside a comment or raw string)."""
    rows = []
    closer = None
    for line in lines:
        match = INCLUDE_RE.match(line) if closer is None else None
        # Of an include line only what follows the header name is code: a name may hold // or a quote.
        after = open_after(match.group(4) if match else line, closer)
        rows.append((match, closer is not None or after is not None))
        closer = after
    return rows


def process(text, rel_path, root, stats):
    """Returns the text with quoting and grouping applied. `stats` collects counts (quoted, shadowed, fixed)."""
    if "\r\n" in text and re.search(r"(?<!\r)\n", text):
        if any(INCLUDE_RE.match(line) for line in text.splitlines()):
            stats.mixed_eol.append(rel_path)
        return text
    eol = "\r\n" if "\r\n" in text else "\n"
    lines = text.split(eol)
    own_stem = Path(rel_path).stem if rel_path.endswith((".cpp", ".cc", ".c", ".mm")) else ""
    rows = scan_includes(lines)
    out = []
    index = 0
    first_run = True
    while index < len(lines):
        match, opens_comment = rows[index]
        if not match:
            out.append(lines[index])
            index += 1
            continue
        fixed_start = is_fixed(match.group(3))
        # collect a run: include lines and blank lines, ending at the last include of the run; a fixed include and an include
        # that opens a comment are runs of their own
        run_end = index
        if not fixed_start and not opens_comment:
            probe = index
            while probe < len(lines):
                probe_match, probe_in_comment = rows[probe]
                if probe_match:
                    if probe_in_comment or is_fixed(probe_match.group(3)):
                        break
                    run_end = probe
                elif probe_in_comment or lines[probe].strip() != "":
                    break
                probe += 1
        run = lines[index : run_end + 1]
        includes = []
        for line in run:
            m = INCLUDE_RE.match(line)
            if not m:
                continue
            angle = m.group(2) == "<"
            path = m.group(3)
            if angle and wants_quotes(path):
                shadow = shadow_of(root, rel_path, path)
                if shadow is None:
                    angle = False
                    stats.quoted += 1
                else:
                    stats.shadowed.append((rel_path, path, shadow.relative_to(root).as_posix()))
            includes.append(Include(m.group(1), angle, path, m.group(4)))
        if fixed_start:
            stats.fixed_kept += 1
            out.extend(inc.text() for inc in includes)
        elif len(includes) < 2:
            out.extend(inc.text() for inc in includes)
        else:
            own_found = False  # clang-format takes the first include with the file's stem as the main one, later ones are ordinary
            for inc in includes:
                inc.group = group_of(inc.angle, inc.path)
                if first_run and own_stem and not own_found and not inc.angle and Path(inc.path).stem == own_stem:
                    inc.group = GROUP_OWN
                    own_found = True
            includes.sort(key=lambda i: (i.group, i.path != FIRST_ANGLED_HEADER, i.path))
            previous_group = None
            for inc in includes:
                if previous_group is not None and inc.group != previous_group:
                    out.append("")
                out.append(inc.text())
                previous_group = inc.group
        first_run = False
        index = run_end + 1
    return eol.join(out)


def is_skipped(rel):
    parts = rel.split("/")
    if any(p in SKIP_COMPONENTS for p in parts[:-1]):
        return True
    if any(p == "build" or p.startswith(("build-", "build_")) for p in parts[:-1]):
        return True
    return rel.startswith(SKIP_PREFIXES)


def candidate_files(root, only):
    starts = [root / p for p in only] if only else [root]
    for start in starts:
        if start.is_file():
            walk = [(start.parent, [], [start.name])]
        else:
            walk = os.walk(start)
        for dirpath, dirnames, filenames in walk:
            rel_dir = Path(dirpath).relative_to(root).as_posix()
            rel_dir = "" if rel_dir == "." else rel_dir + "/"
            dirnames[:] = [d for d in dirnames if not is_skipped(rel_dir + d + "/x")]
            for name in sorted(filenames):
                rel = rel_dir + name
                if name.endswith(EXTENSIONS) and not is_skipped(rel):
                    yield root / rel, rel


def run_tree(root, only, apply, verbose=True):
    stats = Stats()
    for path, rel in candidate_files(root, only):
        with open(path, encoding="utf-8", newline="") as handle:
            before = handle.read()
        file_stats = Stats()
        after = process(before, rel, root, file_stats)
        stats.merge_counts(file_stats)
        stats.mixed_eol += file_stats.mixed_eol
        if after == before:
            continue
        stats.files_changed += 1
        if apply:
            with open(path, "w", encoding="utf-8", newline="") as handle:
                handle.write(after)
        if verbose:
            print(("changed " if apply else "would change ") + rel)
    return stats


def print_summary(stats, apply):
    print(f"{stats.files_changed} files {'changed' if apply else 'would change'}, {stats.quoted} includes quoted, "
          f"{len(stats.shadowed)} left angled because a same-named file sits next to the includer, "
          f"{stats.fixed_kept} generated includes kept in place")
    for rel, path, found in stats.shadowed:
        print(f"  shadowed: {rel}: <{path}> would find {found}")
    for rel in stats.mixed_eol:
        print(f"  mixed line endings, not touched: {rel}")


def exit_code(stats, flags):
    is_check = "--check" in flags
    if is_check and stats.files_changed:
        return 1
    return 1 if stats.mixed_eol and (is_check or "--apply" in flags) else 0


def clang_format_categories(root):
    """(regex, priority) of every IncludeCategories entry in .clang-format, in file order."""
    entries = []
    pending = None
    in_block = False
    for line in (root / ".clang-format").read_text(encoding="utf-8").splitlines():
        if line.startswith("IncludeCategories:"):
            in_block = True
            continue
        if in_block and line and not line.startswith((" ", "-")):
            break
        match = re.match(r"\s*-?\s*Regex:\s*'(.*)'\s*$", line) if in_block else None
        if match:
            pending = match.group(1)
        match = re.match(r"\s*Priority:\s*(\d+)", line) if in_block else None
        if match and pending is not None:
            entries.append((pending, int(match.group(1))))
            pending = None
    return entries


def clang_format_group(categories, angle, path):
    text = f"<{path}>" if angle else f'"{path}"'
    for regex, priority in categories:
        if re.search(regex, text):
            return priority
    return None


def selftest():
    failures = []

    def expect(name, actual, wanted):
        if actual != wanted:
            failures.append(f"{name}:\n--- got\n{actual}\n--- wanted\n{wanted}")

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for name in ("Engine/Core/Hash.h", "Engine/Ui/Panel.h", "Source/Render/Ui/Panel.h", "Source/Render/Renderer.cpp"):
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text("", encoding="utf-8")

        def run(text, rel):
            return process(text, rel, root, Stats())

        # quoting, six groups, own header first, trailing comment travels
        source = (
            '#include <Core/Hash.h>\n#include "Local.h"\n#include <windows.h>\n#include <SDL3/SDL.h>\n#include <vector>\n'
            '#include "Renderer.h"  // own\n#include <doctest/doctest.h>\n#include "../Up.h"\n'
        )
        wanted = (
            '#include "Renderer.h"  // own\n\n#include <vector>\n\n#include <windows.h>\n\n#include "SDL3/SDL.h"\n'
            '#include "doctest/doctest.h"\n\n#include "../Up.h"\n#include "Local.h"\n\n#include "Core/Hash.h"\n'
        )
        expect("six groups", run(source, "Source/Render/Renderer.cpp"), wanted)
        # a header has no own header; the same include is just a same-folder include
        expect("header", run('#include "Renderer.h"\n#include <cstdint>\n', "Source/Render/Renderer.h"),
               '#include <cstdint>\n\n#include "Renderer.h"\n')
        # windows.h first among the other angled headers, whatever the alphabet says
        expect("windows.h", run("#include <windows.h>\n#include <dbghelp.h>\n#include <crtdbg.h>\n", "a.cpp"),
               "#include <windows.h>\n#include <crtdbg.h>\n#include <dbghelp.h>\n")
        # two headers with the file's stem (engine and ui Theme.h): only the first is the own header
        expect("own twice", run('#include "Ui/Theme.h"\n#include "Editor/Theme.h"\n', "Source/Editor/Theme.cpp"),
               '#include "Ui/Theme.h"\n\n#include "Editor/Theme.h"\n')
        # idempotent
        expect("idempotent", run(wanted, "Source/Render/Renderer.cpp"), wanted)
        # a comment, #if or #define ends a run; runs are sorted on their own
        expect("runs", run('#include <b>\n#include <a>\n// c\n#include <d>\n#include <c>\n#if X\n#include <f>\n#include <e>\n#endif\n',
                           "a.h"),
               '#include <a>\n#include <b>\n// c\n#include <c>\n#include <d>\n#if X\n#include <e>\n#include <f>\n#endif\n')
        # shadow: Source/Render/Ui/Panel.h exists next to the includer, so <Ui/Panel.h> stays angled; <Core/Hash.h> has no twin
        shadow_stats = Stats()
        process('#include <Ui/Panel.h>\n#include <Core/Hash.h>\n', "Source/Render/Renderer.cpp", root, shadow_stats)
        if len(shadow_stats.shadowed) != 1 or shadow_stats.quoted != 1:
            failures.append(f"shadow: {shadow_stats.shadowed} quoted {shadow_stats.quoted}")
        # generated includes: .systems.inl and .access.inl stay in place and end a run; .category.inl is quoted, not moved
        generated = ('#include <Entities/Entity.h>\n#include <b>\n#include "X.access.inl"\n#include <a>\n#include <c>\n'
                     '#include <Scene/Y.category.inl>\n#include <Core/Z.h>\n')
        expect("generated", run(generated, "Source/Render/Renderer.cpp"),
               '#include <b>\n\n#include "Entities/Entity.h"\n#include "X.access.inl"\n#include <a>\n#include <c>\n'
               '#include "Scene/Y.category.inl"\n#include "Core/Z.h"\n')
        # line endings: CRLF kept, a mixed file is left alone
        expect("crlf", run("#include <b>\r\n#include <a>\r\n", "a.h"), "#include <a>\r\n#include <b>\r\n")
        mixed_stats = Stats()
        mixed = "#include <b>\r\n#include <a>\n"
        expect("mixed", process(mixed, "a.h", root, mixed_stats), mixed)
        if mixed_stats.mixed_eol != ["a.h"]:
            failures.append("mixed line endings were not reported")
        for flags, wanted_code in ((["--check"], 1), (["--apply"], 1), (["--dry-run"], 0), ([], 0)):
            if exit_code(mixed_stats, flags) != wanted_code:
                failures.append(f"mixed line endings: exit code of {flags} is not {wanted_code}")
        no_include_stats = Stats()
        process("int a;\r\nint b;\n", "a.h", root, no_include_stats)
        if no_include_stats.mixed_eol:
            failures.append("a mixed file without includes was reported")
        # commented-out includes: never moved, never quoted, never made active
        for name, commented in (
            ("opened on an include line", "#include <z> /*\n#include <a>\n*/\n"),
            ("block comment", "/*\n#include <Core/Z.h>\n#include <Core/A.h>\n*/\n"),
            ("raw string", 'auto text = R"(\n#include <b>\n#include <a>\n)";\n'),
            ("continued line comment", "// off: \\\n#include <b>\n#include <a0>\n"),
        ):
            expect(name, run(commented, "a.h"), commented)
        expect("run before a comment", run('#include <c>\n#include <b>\n#include <z> /*\n#include <a>\n*/\n#include <e>\n#include <d>\n', "a.h"),
               '#include <b>\n#include <c>\n#include <z> /*\n#include <a>\n*/\n#include <d>\n#include <e>\n')
        expect("comments closed on their line", run('#include <b> /* two */\nconst char* glob = "/*";\n#include <d>\n#include <c> // /*\n', "a.h"),
               '#include <b> /* two */\nconst char* glob = "/*";\n#include <c> // /*\n#include <d>\n')
        # skipped places
        for rel, skipped in (("Engine/Ui/ThirdParty/freetype/a.h", True), ("thirdparty/sdl/a.h", True), ("build/x.cpp", True),
                             ("tools/CodeFormat/formatter/build/msvc/x.cpp", True), ("tools/metagen/tests/golden/x.h", True),
                             ("Engine/Core/Hash.h", False), ("Source/Render/builder/a.h", False)):
            if is_skipped(rel) != skipped:
                failures.append(f"is_skipped({rel}) != {skipped}")

    # the text rules and .clang-format must agree: every include of the repository gets the same group from both
    categories = clang_format_categories(ROOT)
    if not categories:
        failures.append(".clang-format: no IncludeCategories found")
    else:
        disagreements = set()
        for path, rel in candidate_files(ROOT, []):
            for line in path.read_text(encoding="utf-8").splitlines():
                m = INCLUDE_RE.match(line)
                if not m:
                    continue
                angle = m.group(2) == "<"
                include = m.group(3)
                if angle and wants_quotes(include) and shadow_of(ROOT, rel, include) is None:
                    angle = False  # what the script writes
                ours = group_of(angle, include)
                theirs = clang_format_group(categories, angle, include)
                if ours != theirs:
                    disagreements.add((angle, include, ours, theirs))
        for angle, include, ours, theirs in sorted(disagreements)[:20]:
            failures.append(f".clang-format group {theirs} but include_order.py group {ours} for {'<' if angle else chr(34)}{include}")
    for failure in failures:
        print("FAIL " + failure)
    print("include_order selftest: " + ("failed" if failures else "ok"))
    return 1 if failures else 0


def main(argv):
    flags = [a for a in argv if a.startswith("--")]
    paths = [a for a in argv if not a.startswith("--")]
    known = {"--dry-run", "--check", "--apply", "--selftest"}
    if set(flags) - known or len(set(flags) & known) > 1:
        print(__doc__.split("USAGES")[0].strip().splitlines()[0])
        print("usage: python -I tools/include_order.py [--dry-run | --check | --apply | --selftest] [paths...]")
        return 2
    if "--selftest" in flags:
        return selftest()
    apply = "--apply" in flags
    stats = run_tree(ROOT, paths, apply)
    print_summary(stats, apply)
    return exit_code(stats, flags)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
