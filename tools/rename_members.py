"""rename_members.py - rename struct data members (and every use of them) from a TSV map, in one re-runnable pass.

WHAT IT IS FOR
    Plain component names carry no `m_` prefix: `m_X m_Y m_Z m_W` become `x y z w` and colour `m_R m_G m_B m_A` become
    `r g b a`. The rename is applied by this tool; running it again on
    a tree that is already renamed changes nothing.

USAGE (from the repository root)
    python -I tools/rename_members.py --map tools/rename_members_xyzw_rgba.tsv --dry-run     # counts, ambiguous cases, sample diff
    python -I tools/rename_members.py --map tools/rename_members_xyzw_rgba.tsv --apply       # rewrite the files
    python -I tools/rename_members.py --selftest                                             # throwaway tree, no repository touched
    tools\\rename_members.bat --dry-run                                                       # one-line wrapper, same arguments
    Options: --root DIR (default: the git top level of the current folder), --sample N (diff lines shown, default 12),
             --skip-dir NAME (repeatable, adds to the skipped folders).

THE MAP (tab separated, `#` starts a comment line)
    type<TAB>old field<TAB>new field         e.g.  Vec3 m_X x
    A line `!skip<TAB>path/prefix/` excludes the files under it (metagen's malformed-input fixtures keep their text).
    The type is the simple struct name (no namespace). Every row names one struct that declares the field; the rows are the
    reviewed list of what is renamed, and the tool checks that each row's struct really declares the field.

HOW IT DECIDES (no compiler, so no type information at use sites)
    1. Declarers: every struct/class/union body in the C/C++ files is scanned for data members, whether its brace stands on
       the head's line or below it. For an old name the DECLARERS are all structs that declare it, mapped or not.
    2. Unambiguous name: all declarers of the old name are mapped rows -> every whole-word occurrence of the old name is
       renamed in every text file (code, natvis, metagen goldens, settings, scenes, docs). This is the case for x y z w.
    3. Conflicted name: some declarer is NOT in the map (for example `f32 m_A` in a benchmark fixture that is not a colour).
       A use cannot be typed without a compiler, so a file is renamed only when it mentions a mapped type and no unmapped
       declarer; every other file holding the old name is listed as AMBIGUOUS and left alone. Apply exits with code 3 when
       ambiguous files exist, so nothing is half-renamed unnoticed; fix them by hand or add the type to the map.
    4. Name hashes: reflected field rows carry the FNV-1a 64 hash of the name (`0x0765751916dcdd27ull`, `Fnv1a64`
       in Engine/Core/Hash.h). On every changed line the hash of the old name is replaced by the hash of the new name.
       Layout hashes (`LayoutHashField`) also depend on the names and cannot be computed here: regenerate them with
       `metagen_tests tests --update` (needs a build) and review the git diff.
    5. Shadowing: in a C/C++ or shader file whose code uses the new name by itself anywhere (a parameter, a local, a loop
       variable, a capture - the tool does not know scopes), a use of the old name in code is renamed only when it is a member
       access (`.m_X`, `->m_X`, `::m_X`) or the member's declaration in a struct body. Every other use, for example in
       `m_X = x;`, `return m_X + x;` or a constructor list, is reported as SHADOW and left alone: `x = x` would compile
       silently. Comments and string literals are renamed as usual.
    6. A text file that is not UTF-8 (or cannot be opened) is never rewritten. When it holds an old name it is listed as
       UNREADABLE and the exit code is 3; its struct bodies still count as declarers.
    Skipped: thirdparty/, build folders, .git, files without a known text extension, this tool and its map. Line endings and
    encoding are kept.

EXIT CODES: 0 done (or dry run clean), 1 usage/map error, 2 selftest failed, 3 ambiguous or shadow lines left, or an
unreadable file holds an old name.
"""

import argparse
import collections
import difflib
import os
import re
import subprocess
import sys
import tempfile

FNV_OFFSET_BASIS = 0xCBF29CE484222325    # same constants as Engine/Core/Hash.h Fnv1a64
FNV_PRIME = 0x00000100000001B3
U64_MASK = 0xFFFFFFFFFFFFFFFF

CODE_EXTENSIONS = {".h", ".hh", ".hpp", ".hxx", ".cpp", ".cc", ".cxx", ".ixx", ".inl", ".c", ".hlsl", ".glsl"}
TEXT_EXTENSIONS = CODE_EXTENSIONS | {
    ".natvis", ".expected", ".json", ".toml", ".md", ".py", ".txt", ".meta", ".tsv", ".scene", ".settings", ".ini",
    ".yaml", ".yml", ".cmake", ".tour", ".ron", ".xml", ".bat", ".ps1", ".sh",
}
DEFAULT_SKIP_DIRS = {".git", "thirdparty", "ThirdParty", "build", "node_modules", "__pycache__", ".tooling"}
SKIP_DIRECTIVE = "!skip"     # map line `!skip<TAB>path/prefix/`: files under it are neither scanned nor changed
THIS_TOOL_PREFIX = "tools/rename_members"      # the tool, its map and its wrapper keep the old names in their text

MEMBER_ACCESS_PREFIX = re.compile(r"(?:\.|->|::)\s*$")
# The text before a body's `{` (or a whole line, when the brace follows below). Before the name may stand alignas(...),
# [[attributes]] and upper-case macros; after it template arguments, final and a base list.
STRUCT_HEAD = re.compile(
    r"(?<!enum\s)\b(?:struct|class|union)\s+"
    r"(?:(?:alignas\s*\((?:[^()]|\([^()]*\))*\)|\[\[[^\]]*\]\]|[A-Z][A-Z0-9_]*(?:\([^()]*\))?)\s+)*"
    r"(\w+)\s*(?:<[^{;]*>\s*)?(?:final\s*)?(?::(?!:)[^{;]*)?$"
)
ANONYMOUS_HEAD = re.compile(r"\b(?:struct|union)\s*$")       # its members belong to the struct around it
STATEMENT_END = re.compile(r"[;{}]")
RAW_STRING_OPEN = re.compile(r'(?<!\w)(?:u8|[uUL])?R"([^ ()\\\t]{0,16})\(')
DIGIT_SEPARATOR_PREFIX = re.compile(r"(?<![\w'])\d[\w']*$")    # a ' after this is part of a number such as 1'000


def fnv1a64(text):
    value = FNV_OFFSET_BASIS
    for byte in text.encode("utf-8"):
        value = ((value ^ byte) * FNV_PRIME) & U64_MASK
    return value


def read_map(path):
    rows = []
    with open(path, encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            text = line.rstrip("\r\n")
            if not text.strip() or text.lstrip().startswith("#"):
                continue
            parts = text.split("\t")
            if parts[0] == SKIP_DIRECTIVE and len(parts) == 2:
                rows.append((SKIP_DIRECTIVE, parts[1].strip(), ""))
                continue
            if len(parts) != 3 or not all(p.strip() for p in parts):
                raise SystemExit(f"{path}:{number}: expected `type<TAB>old<TAB>new`, got {text!r}")
            rows.append(tuple(p.strip() for p in parts))
    return rows


def mask_line(line, closer):
    """(`line` with comments and the contents of string and character literals blanked, closer for the next line).
    The result is as long as `line`, so a column means the same in both. `closer` is None in code, or the text that ends the
    block comment or raw string the line starts in."""
    out = list(line)

    def blank(start, end):
        out[start:end] = " " * (end - start)

    i = 0
    while i < len(line):
        raw = None if closer else RAW_STRING_OPEN.match(line, i)
        if closer:
            end = line.find(closer, i)
            stop = len(line) if end < 0 else end + len(closer)
            blank(i, stop)
            if end < 0:
                break
            i, closer = stop, None
        elif raw:
            closer = ")" + raw.group(1) + '"'
            blank(i, raw.end())
            i = raw.end()
        elif line.startswith("//", i):
            blank(i, len(line))
            break
        elif line.startswith("/*", i):
            closer = "*/"
            blank(i, i + 2)
            i += 2
        elif line[i] == '"' or (line[i] == "'" and not DIGIT_SEPARATOR_PREFIX.search(line[:i])):
            end = i + 1
            while end < len(line) and line[end] != line[i]:
                end += 2 if line[end] == "\\" else 1
            blank(i + 1, min(end, len(line)))
            i = end + 1
        else:
            i += 1
    return "".join(out), closer


def mask_code(lines):
    masked = []
    closer = None
    for line in lines:
        code, closer = mask_line(line, closer)
        masked.append(code)
    return masked


def find_declarations(masked, names):
    """(line index, column, old name, struct name) of every data member declaration of `names` in the masked lines."""
    name_group = "|".join(re.escape(n) for n in names)
    field_re = re.compile(r"^\s*(?:alignas\([^)]*\)\s*)?[\w:<>,\s\*&]*?[\s\*&](" + name_group + r")\b(?!\s*\()\s*(?:[=;,{\[]|:\s*\d)")
    next_declarator_re = re.compile(r",\s*(" + name_group + r")\b")    # `f32 m_X, m_Y;`
    stack = []              # per open brace: the struct whose body it is, or None for other bodies
    pending = None          # a struct head whose brace stands on a later line
    for number, line in enumerate(masked):
        start = 0
        for statement_end in [*STATEMENT_END.finditer(line), None]:
            end = statement_end.end() if statement_end else len(line)
            segment = line[start:end]
            top = stack[-1] if stack else None
            if top:
                match = field_re.match(segment)
                if match and "(" not in segment[:match.start(1)]:
                    yield number, start + match.start(1), match.group(1), top
                    for other in next_declarator_re.finditer(segment, match.end(1)):
                        yield number, start + other.start(1), other.group(1), top
            if not statement_end:
                head = STRUCT_HEAD.search(segment.strip())
                if head:
                    pending = head.group(1)
                elif top and ANONYMOUS_HEAD.search(segment):
                    pending = top
                break
            if statement_end.group() == "{":
                head = STRUCT_HEAD.search(segment[:-1].strip())
                if head:
                    stack.append(head.group(1))
                elif top and ANONYMOUS_HEAD.search(segment[:-1]):
                    stack.append(top)
                else:
                    stack.append(pending)
            elif statement_end.group() == "}" and stack:
                stack.pop()
            pending = None
            start = end


def find_declarers(text, names):
    """{old name: {struct name, ...}} for data members declared in the struct bodies of one C/C++ text."""
    found = collections.defaultdict(set)
    for _number, _column, name, struct_name in find_declarations(mask_code(text.split("\n")), names):
        found[name].add(struct_name)
    return found


def uses_by_itself(masked, name):
    """True when the code names `name` other than as a member of something: it may be a local or a parameter."""
    word = re.compile(r"(?<!\w)" + re.escape(name) + r"(?!\w)")
    return any(not MEMBER_ACCESS_PREFIX.search(line[:match.start()]) for line in masked for match in word.finditer(line))


def list_files(root, skip_dirs):
    result = []
    for folder, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d not in skip_dirs]
        for name in files:
            result.append(os.path.join(folder, name))
    return sorted(result)


class Plan:
    def __init__(self):
        self.changes = {}                                  # path -> new text
        self.ambiguous = collections.defaultdict(list)     # path -> [(line number, old name, text)]
        self.shadow = collections.defaultdict(list)
        self.uses = collections.Counter()                  # old name -> lines changed
        self.files_by_name = collections.defaultdict(set)
        self.definitions = collections.Counter()           # (type, old) -> declaration found
        self.by_category = collections.Counter()
        self.hash_lines = 0
        self.missing_rows = []                             # rows whose struct does not declare the field
        self.conflicts = {}                                # old name -> unmapped declarers
        self.unreadable = []                               # (path, why) of files that hold an old name and were not decoded

    def has_leftovers(self):
        return bool(self.ambiguous or self.shadow or self.unreadable)


def category(rel):
    ext = os.path.splitext(rel)[1]
    if ext == ".natvis" or ".natvis." in rel:
        return "natvis"
    if "/golden/" in rel or ext == ".expected":
        return "metagen golden"
    if ext in (".json", ".toml", ".scene", ".settings", ".ini", ".yaml", ".yml", ".ron", ".tour"):
        return "settings/scenes/data"
    if ext in (".md", ".txt"):
        return "docs"
    if ext in CODE_EXTENSIONS:
        return "code"
    return "other"


def build_plan(root, rows, skip_dirs):
    plan = Plan()
    skip_prefixes = [old for type_name, old, _new in rows if type_name == SKIP_DIRECTIVE]
    rows = [row for row in rows if row[0] != SKIP_DIRECTIVE]
    rename = {}
    for type_name, old, new in rows:
        if rename.setdefault(old, new) != new:
            raise SystemExit(f"map: {old} is renamed to two different names ({rename[old]}, {new})")
    mapped_types = collections.defaultdict(set)
    for type_name, old, _new in rows:
        mapped_types[old].add(type_name)

    plan_unreadable = []
    unread_code = []        # (relative path, text) of code that was not UTF-8: scanned for declarers only
    files = []
    for path in list_files(root, skip_dirs):
        rel = os.path.relpath(path, root).replace("\\", "/")
        if rel.startswith(THIS_TOOL_PREFIX) or any(rel.startswith(prefix) for prefix in skip_prefixes) or os.path.splitext(path)[1] not in TEXT_EXTENSIONS:
            continue
        try:
            with open(path, "rb") as handle:
                data = handle.read()
        except OSError as error:
            plan_unreadable.append((rel, f"cannot be opened: {error.strerror}"))
            continue
        try:
            files.append((path, rel, data.decode("utf-8")))
        except UnicodeDecodeError:
            if any(old.encode(encoding) in data for old in rename for encoding in ("utf-8", "utf-16-le", "utf-16-be")):
                plan_unreadable.append((rel, "is not UTF-8"))
            if os.path.splitext(path)[1] in CODE_EXTENSIONS:
                encoding = "utf-16" if data[:2] in (b"\xff\xfe", b"\xfe\xff") else "latin-1"
                unread_code.append((rel, data.decode(encoding, errors="replace")))
    plan.unreadable = plan_unreadable

    declarers = collections.defaultdict(set)
    declared_in = collections.defaultdict(lambda: collections.defaultdict(set))   # old -> type -> files
    code_texts = [(rel, text) for path, rel, text in files if os.path.splitext(path)[1] in CODE_EXTENSIONS] + unread_code
    for rel, text in code_texts:
        if any(old in text for old in rename):
            for old, types in find_declarers(text, list(rename)).items():
                declarers[old] |= types
                for type_name in types:
                    declared_in[old][type_name].add(rel)
    for type_name, old, _new in rows:
        if type_name in declarers[old]:
            plan.definitions[(type_name, old)] += 1
        else:
            plan.missing_rows.append((type_name, old))
    for old in rename:
        unmapped = declarers[old] - mapped_types[old]
        if unmapped:
            plan.conflicts[old] = unmapped

    word = {old: re.compile(r"(?<![\w])" + re.escape(old) + r"(?![\w])") for old in rename}
    hashes = {old: (fnv1a64(old), fnv1a64(rename[old])) for old in rename}
    for path, rel, text in files:
        present = [old for old in rename if old in text]
        if not present:
            continue
        lines = text.split("\n")
        # shadow candidates: the code of this file also uses the new name by itself
        masked = mask_code(lines) if os.path.splitext(path)[1] in CODE_EXTENSIONS else None
        shadow_names = {old for old in present if masked and uses_by_itself(masked, rename[old])}
        declarations = {(number, column) for number, column, _name, _struct in find_declarations(masked, list(rename))} if masked else set()
        usable = set()
        for old in present:
            if old not in plan.conflicts:
                usable.add(old)
                continue
            names = {t for t in mapped_types[old] if re.search(r"\b" + re.escape(t) + r"\b", text)}
            others = {t for t in plan.conflicts[old] if re.search(r"\b" + re.escape(t) + r"\b", text)}
            if names and not others:
                usable.add(old)
            else:
                for number, line in enumerate(lines, 1):
                    if word[old].search(line):
                        plan.ambiguous[rel].append((number, old, line.strip()))
        if not usable:
            continue
        word_of_usable = re.compile(r"(?<!\w)(" + "|".join(re.escape(old) for old in sorted(usable)) + r")(?!\w)")
        changed = False
        for number, line in enumerate(lines):
            replaced = set()

            def substitute(match, number=number, line=line):
                old = match.group(1)
                if old in shadow_names:
                    code = masked[number]       # columns of the unchanged line
                    is_code = code[match.start():match.end()] == old
                    is_member = MEMBER_ACCESS_PREFIX.search(code[:match.start()]) or (number, match.start()) in declarations
                    if is_code and not is_member:
                        plan.shadow[rel].append((number + 1, old, line.strip()))
                        return old
                replaced.add(old)
                return rename[old]

            new_line = word_of_usable.sub(substitute, line)
            for old in sorted(replaced):
                plan.uses[old] += 1
                plan.files_by_name[old].add(rel)
                old_hash, new_hash = hashes[old]
                swapped = re.sub(r"0x0*" + format(old_hash, "x") + r"(?=u?ll\b|\b)", "0x%016x" % new_hash, new_line,
                                 flags=re.IGNORECASE)
                if swapped != new_line:
                    plan.hash_lines += 1
                new_line = swapped
            if new_line != line:
                lines[number] = new_line
                changed = True
        if changed:
            plan.changes[path] = "\n".join(lines)
            plan.by_category[category(rel)] += 1
    plan.skip_prefixes = skip_prefixes
    return plan, rename, mapped_types


def report(plan, rows, rename, root, sample):
    print("Counts (lines changed / files) per old name:")
    for old in rename:
        print(f"  {old:6} -> {rename[old]:3} {plan.uses[old]:5} lines in {len(plan.files_by_name[old]):3} files")
    print("Definitions found per mapped type:")
    for type_name, old, new in rows:
        mark = "ok" if plan.definitions[(type_name, old)] else "NOT FOUND"
        print(f"  {type_name}.{old} -> {new}: {mark}")
    print("Files changed per category:", dict(plan.by_category) or "none", f"| name-hash lines: {plan.hash_lines}")
    if plan.conflicts:
        print("Conflicted names (declared by unmapped structs too, renamed per file only):")
        for old, types in plan.conflicts.items():
            print(f"  {old}: {len(types)} unmapped declarers, e.g. {sorted(types)[:4]}")
    for title, table in (("AMBIGUOUS", plan.ambiguous), ("SHADOW", plan.shadow)):
        if table:
            count = sum(len(v) for v in table.values())
            print(f"{title}: {count} lines in {len(table)} files left unchanged:")
            for rel, items in sorted(table.items())[:8]:
                print(f"  {rel}: {len(items)} lines, first {items[0][0]}: {items[0][2][:90]}")
    if plan.unreadable:
        print(f"UNREADABLE: {len(plan.unreadable)} files left unchanged:")
        for rel, why in plan.unreadable:
            print(f"  {rel}: {why}")
    shown = 0
    print("Sample diff:")
    for path, new_text in sorted(plan.changes.items()):
        with open(path, encoding="utf-8", newline="") as handle:
            old_text = handle.read()
        rel = os.path.relpath(path, root).replace("\\", "/")
        for line in difflib.unified_diff(old_text.split("\n"), new_text.split("\n"), rel, rel, lineterm="", n=0):
            if line.startswith(("---", "+++", "@@")):
                continue
            print("  " + line[:150])
            shown += 1
            if shown >= sample:
                return


def apply_plan(plan):
    for path, new_text in plan.changes.items():
        with open(path, "w", encoding="utf-8", newline="") as handle:
            handle.write(new_text)


def selftest():
    failures = []

    def expect(name, ok):
        print(("PASS " if ok else "FAIL ") + name)
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory() as root:
        def write(rel, text):
            full = os.path.join(root, rel)
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, "w", encoding="utf-8", newline="") as handle:
                handle.write(text)

        def read(rel):
            with open(os.path.join(root, rel), encoding="utf-8", newline="") as handle:
                return handle.read()

        write("a/Vec.h", "struct Vec3\r\n{\r\n    f32 m_X = 0.0f;\r\n    f32 m_Y = 0.0f;\r\n};\r\n"
                         "struct Other { f32 m_X; f32 m_Q; };\r\n"
                         "inline f32 Len(const Vec3& v) { return v.m_X * v.m_X + v.m_Y; }\r\n")
        write("a/use.cpp", "void F(Vec3* p, Vec3 q) { p->m_X = q.m_X; Vec3 r = { .m_X = 1.0f, .m_Y = 2.0f }; }\r\n"
                           "// the field m_X is a plain component\r\n")
        write("a/Colour.h", "struct Color { float m_A = 1.0f; };\nstruct Scratch { int m_A; };\n")
        write("a/colour_use.cpp", "float G(Color c) { return c.m_A; }\n")
        write("a/scratch_use.cpp", "int H(Scratch s) { return s.m_A; }\n")
        write("a/both.cpp", "float K(Color c, Scratch s) { return c.m_A + s.m_A; }\n")
        write("g/golden.expected",
              '{ "m_X", 0x%016xull, "f32", 0, offsetof(::sim::Vec3, m_X) },\n' % fnv1a64("m_X"))
        write("n/types.natvis", "<Item Name=\"m_X\">m_X</Item>\n")
        write("a/shadow.cpp", "struct Vec3;\nstruct Pt { f32 m_X; Pt(f32 x) { m_X = x; } };\n")
        write("thirdparty/skip.h", "struct Vec3 { f32 m_X; };\n")
        write("map.tsv", "# comment\nVec3\tm_X\tx\nOther\tm_X\tx\nVec3\tm_Y\ty\nColor\tm_A\ta\nPt\tm_X\tx\n")

        rows = read_map(os.path.join(root, "map.tsv"))
        plan, rename, _ = build_plan(root, rows, DEFAULT_SKIP_DIRS)
        expect("every map row finds its definition", not plan.missing_rows)
        expect("m_A is conflicted by Scratch only", set(plan.conflicts) == {"m_A"} and plan.conflicts["m_A"] == {"Scratch"})
        apply_plan(plan)
        vec = read("a/Vec.h")
        expect("declarations and uses renamed, CRLF kept", "f32 x = 0.0f;" in vec and "v.x * v.x + v.y" in vec and "\r\n" in vec
               and "\n" not in vec.replace("\r\n", ""))
        expect("one-line struct renamed, unrelated member kept", "struct Other { f32 x; f32 m_Q; };" in vec)
        use = read("a/use.cpp")
        expect("->, ., designated initialisers and comments", "p->x = q.x" in use and ".x = 1.0f, .y = 2.0f" in use
               and "the field x is" in use)
        expect("clean file with a conflicted name is renamed", "c.a" in read("a/colour_use.cpp"))
        expect("file of the unmapped declarer is left alone", "s.m_A" in read("a/scratch_use.cpp"))
        expect("file mentioning both is ambiguous and left alone", "m_A" in read("a/both.cpp") and "a/both.cpp" in plan.ambiguous)
        golden = read("g/golden.expected")
        expect("golden hash replaced by the hash of the new name", "0x%016xull" % fnv1a64("x") in golden
               and "%016x" % fnv1a64("m_X") not in golden and "Vec3, x)" in golden)
        expect("natvis renamed", read("n/types.natvis") == "<Item Name=\"x\">x</Item>\n")
        expect("shadowed bare use is reported, not changed", "m_X = x;" in read("a/shadow.cpp") and "a/shadow.cpp" in plan.shadow)
        expect("thirdparty skipped", "m_X" in read("thirdparty/skip.h"))
        again, _, _ = build_plan(root, rows, DEFAULT_SKIP_DIRS)
        expect("second run finds nothing to change", not again.changes)

    # Every way a local can carry the new name: the bare use stays, the declaration and the member access are renamed.
    shadows = {
        "assignment": "void F(f32 x)\n{\n    m_X = x;\n}\n",
        "return": "f32 F(f32 x)\n{\n    return m_X + x;\n}\n",
        "auto_reference": "void F()\n{\n    const auto& x = Get();\n    Use(m_X, x);\n}\n",
        "size_t": "void F()\n{\n    size_t x = 0;\n    m_X = f32(x);\n}\n",
        "range_for": "void F()\n{\n    for (auto x : values)\n        m_X += x;\n}\n",
        "capture": "void F()\n{\n    auto g = [x] { return m_X + x; };\n}\n",
        "after_number": "void F(f32 x)\n{\n    int n = 1'000; m_X = x;\n}\n",
        "after_raw_string": "void F(f32 x)\n{\n    auto s = R\"(/* \" )\"; m_X = x;\n}\n",
    }
    with tempfile.TemporaryDirectory() as root:
        for name, body in shadows.items():
            with open(os.path.join(root, name + ".cpp"), "w", encoding="utf-8", newline="") as handle:
                handle.write("struct Vec3\n{\n    f32 m_X; // m_X is first\n};\n" + body + "f32 G(Vec3 v) { return v.m_X; }\n")
        plan, _, _ = build_plan(root, [("Vec3", "m_X", "x")], DEFAULT_SKIP_DIRS)
        apply_plan(plan)
        for name, body in shadows.items():
            with open(os.path.join(root, name + ".cpp"), encoding="utf-8", newline="") as handle:
                text = handle.read()
            expect(f"shadow ({name}) left and reported, declaration, comment and access renamed",
                   body in text and name + ".cpp" in plan.shadow and "f32 x; // x is first" in text and "v.x;" in text)

    # An unmapped declarer in every brace layout is a conflict; other extensions are read; an unreadable file is reported.
    layouts = ["struct Other {\n    f32 m_X;\n};\n", "struct Other { f32 m_X;\n};\n", "struct Other\n    : Base {\n    f32 m_X;\n};\n",
               "class alignas(16) Other final : public Base<int> {\npublic:\n    f32 m_X = 0.0f;\n};\n",
               "struct Other\n{\n    union\n    {\n        f32 m_X;\n    };\n};\n"]
    for layout in layouts:
        expect(f"declarer found in {layout.splitlines()[0]!r}", find_declarers(layout, ["m_X"])["m_X"] == {"Other"})
    with tempfile.TemporaryDirectory() as root:
        for name, data in (("a.hh", b"struct Vec3 { f32 m_X; };\n"), ("b.cc", b"f32 F(Vec3 v) { return v.m_X; }\n"),
                           ("c.cxx", b"// m_X\n"), ("d.ixx", b"// m_X\n"), ("latin.h", b"// caf\xe9\nstruct Odd {\n    f32 m_X;\n};\n"),
                           ("wide.txt", "m_X".encode("utf-16")), ("other.txt", b"caf\xe9\n")):
            with open(os.path.join(root, name), "wb") as handle:
                handle.write(data)
        plan, _, _ = build_plan(root, [("Vec3", "m_X", "x")], DEFAULT_SKIP_DIRS)
        expect("unreadable files that hold the old name are listed", sorted(rel for rel, _ in plan.unreadable) == ["latin.h", "wide.txt"]
               and plan.has_leftovers())
        expect("a declarer in a file that is not UTF-8 still conflicts", plan.conflicts.get("m_X") == {"Odd"})
        plan, _, _ = build_plan(root, [("Vec3", "m_X", "x"), ("Odd", "m_X", "x")], DEFAULT_SKIP_DIRS)
        expect(".hh .cc .cxx .ixx are renamed",
               sorted(os.path.basename(path) for path in plan.changes) == ["a.hh", "b.cc", "c.cxx", "d.ixx"])
    return 0 if not failures else 2


def main():
    parser = argparse.ArgumentParser(description="Rename struct members from a TSV map (see the top of this file).")
    parser.add_argument("--map", help="TSV: type, old field, new field")
    parser.add_argument("--root", help="folder to process (default: git top level of the current folder)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="print counts, ambiguous cases and a sample diff (default)")
    mode.add_argument("--apply", action="store_true", help="rewrite the files")
    mode.add_argument("--selftest", action="store_true", help="run on a throwaway tree")
    parser.add_argument("--sample", type=int, default=12, help="diff lines to print")
    parser.add_argument("--skip-dir", action="append", default=[], help="extra folder name to skip")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    if not args.map:
        parser.error("--map is required")
    root = args.root or subprocess.check_output(["git", "rev-parse", "--show-toplevel"], text=True).strip()
    rows = read_map(args.map)
    report_rows = [row for row in rows if row[0] != SKIP_DIRECTIVE]
    plan, rename, _ = build_plan(root, rows, DEFAULT_SKIP_DIRS | set(args.skip_dir))
    report(plan, report_rows, rename, root, args.sample)
    print("Skipped paths (map !skip):", plan.skip_prefixes or "none")
    if plan.missing_rows:
        print("error: map rows whose struct does not declare the field:", plan.missing_rows)
        return 1
    if args.apply:
        apply_plan(plan)
        print(f"applied: {len(plan.changes)} files rewritten")
        print("next: metagen_tests tests --update (layout hashes), then tools/check.py --compilers all")
    return 3 if plan.has_leftovers() else 0


if __name__ == "__main__":
    sys.exit(main())
