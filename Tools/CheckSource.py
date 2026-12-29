# Tools/CheckSource.py
"""The checks that read the source tree and report file and line. Each is one rule of the table RULES at the end of this file.

Usage: python -I Tools/CheckSource.py --list                      the rules, one line each
       python -I Tools/CheckSource.py --rule <name> [--selftest]   one rule on the tree of this checkout
       python -I Tools/CheckSource.py --rule view-files <file>...  the named debugger view (.natvis) files
--selftest first runs the rule on fixtures that hold a fault and requires each to be reported, then checks the real tree.
What each rule checks is written above its code.
Exit code: 0 clean, 1 a finding or a failed self-test, 2 wrong usage.
"""

import argparse
import fnmatch
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import xml.etree.ElementTree as ElementTree
from pathlib import Path

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ROOT = tool_common.ROOT


def git_listed_files(root, *paths):
    """The files git tracks below `paths` of `root` plus the untracked ones it does not ignore, so a new file is checked before
    its first commit. Empty when git is missing or `root` is no git tree."""

    command = ["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", *paths]

    try:
        listing = subprocess.run(command, capture_output=True, check=True).stdout.decode("utf-8")
    except (OSError, subprocess.CalledProcessError):
        return []

    return list(dict.fromkeys(name for name in listing.split("\0") if name))  # a merge conflict lists a file once per stage


# ---- rule layers ----------------------------------------------------------------------------------------------
# A library target may link only targets of the same or a lower layer (Tools/Layers.toml).
#
# How it works:
#   - Reads every CMakeLists.txt and *.cmake file in the tree (not ThirdParty/ or build*/).
#   - Takes each target_link_libraries(<target> ...) call.
#   - Reports every link from a layered target to a layered target with a higher number.
#
# A linked name is found wherever it stands in the call:
#   - in a generator expression ($<$<CONFIG:Debug>:engine::ui>) or in quotes;
#   - in a variable, with every value a set() or list(APPEND) gives it (in the same file, otherwise in any file);
#   - in a call of a function() or macro() of the tree that links its target.
#     That means what the function links itself, and the call's words it passes on.
#     The words pass as ${ARG_<KEYWORD>}, ${ARGN} or a named parameter.
#
# Limits:
#   - It reads the text only, so a link made in another way is not seen.
#     Examples: set_target_properties, a name assembled from pieces, a helper that calls a second helper.
#
# Layer rows:
#   - Every add_library target must have a layer row or sit in the `unlayered` list of Layers.toml.
#     An ALIAS and a name built from a variable are exempt.
#   - Otherwise it is reported: a new library cannot escape the rule by not being listed.
#
# Also checked:
#   - Every Source module that has .cpp files keeps a Tests folder beside them.

LAYER_SKIPPED_DIRS = ("ThirdParty", "thirdparty", ".git", ".tooling")
LINK_CALL = re.compile(r"target_link_libraries\s*\(\s*([^\s)]+)([^)]*)\)", re.IGNORECASE)
ADD_LIBRARY_CALL = re.compile(r"add_library\s*\(\s*([^\s)]+)([^)]*)\)", re.IGNORECASE)
TARGET_NAME = re.compile(r"\w[\w.+-]*(?:::\w[\w.+-]*)*")  # also splits a generator expression into its words
VARIABLE = re.compile(r"\$\{(\w+)\}")
VARIABLE_DEFINITION = re.compile(r"\b(?:set\s*\(|list\s*\(\s*APPEND\b)\s*(\w+)([^)]*)\)", re.IGNORECASE)
FUNCTION_DEFINITION = re.compile(r"\b(function|macro)\s*\(\s*(\w+)([^)]*)\)(.*?)\bend\1\s*\(", re.IGNORECASE | re.DOTALL)
PARSE_ARGUMENTS_CALL = re.compile(r"\bcmake_parse_arguments\s*\(\s*(?:PARSE_ARGV\s+\d+\s+)?(\w+)", re.IGNORECASE)
CMAKE_KEYWORD = re.compile(r"^[A-Z][A-Z0-9_]+$")
VARIABLE_DEPTH = 4  # how many variables-inside-variables are followed


def load_layers(root):
    return tomllib.loads((root / "Tools" / "Layers.toml").read_text(encoding="utf-8"))["layers"]


def load_unlayered(root):
    return set(tomllib.loads((root / "Tools" / "Layers.toml").read_text(encoding="utf-8")).get("unlayered", []))


def cmake_files(root):
    paths = []

    for folder, dirs, files in os.walk(root):
        if Path(folder) == root:
            dirs[:] = [name for name in dirs if name not in LAYER_SKIPPED_DIRS and not name.lower().startswith("build")]

        paths.extend(Path(folder) / name for name in files if name == "CMakeLists.txt" or name.endswith(".cmake"))

    yield from sorted(paths)


def variable_values(text):
    values = {}

    for name, words in VARIABLE_DEFINITION.findall(text):
        values.setdefault(name, []).append(words.split(" CACHE ")[0])

    return values


def expand(text, local, shared, depth=VARIABLE_DEPTH):
    """`text` with every ${NAME} replaced by all the words the tree ever gives NAME; an unknown variable becomes empty."""

    def replace(match):
        found = local.get(match.group(1)) or shared.get(match.group(1)) or []
        joined = " ".join(found)

        return f" {expand(joined, local, shared, depth - 1) if depth > 0 else ''} "

    return VARIABLE.sub(replace, text)


def link_helpers(texts):
    """name -> list of (parameters, parse prefix, target word, link words) of each function or macro that links libraries."""

    helpers = {}

    for text in texts:
        for _, name, parameters, body in FUNCTION_DEFINITION.findall(text):
            prefix = PARSE_ARGUMENTS_CALL.search(body)

            for call in LINK_CALL.finditer(body):
                row = (parameters.split(), prefix.group(1) if prefix else None, call.group(1), call.group(2))
                helpers.setdefault(name, []).append(row)

    return helpers


def helper_links(words, helper, local, shared):
    """(target, linked text) one call of a link helper produces, or None when the target is not named by the call."""

    parameters, prefix, target_word, link_words = helper

    def argument(variable):
        """The call's words that ${variable} stands for inside the helper, or None for a variable of another kind."""

        if variable in parameters:
            index = parameters.index(variable)

            return words[index : index + 1]

        if variable == "ARGN":
            return words[len(parameters) :]

        if prefix and variable.startswith(prefix + "_"):
            keyword = variable[len(prefix) + 1 :]
            passed = []
            is_inside = False

            for word in words:
                if CMAKE_KEYWORD.match(word):
                    is_inside = word == keyword
                elif is_inside:
                    passed.append(word)

            return passed

        return None

    def replace(match):
        passed = argument(match.group(1))

        return match.group(0) if passed is None else f" {' '.join(passed)} "

    target = expand(VARIABLE.sub(replace, target_word), local, shared).split()

    if len(target) != 1:
        return None

    return target[0], expand(VARIABLE.sub(replace, link_words), local, shared)


def upward_links(target, linked, layers):
    if target not in layers:
        return []

    return [item for item in dict.fromkeys(TARGET_NAME.findall(linked)) if item in layers and layers[item] > layers[target]]


def find_upward_links(root, layers, unlayered=frozenset()):
    problems = []
    texts = {path: re.sub(r"#[^\n]*", "", path.read_text(encoding="utf-8")) for path in cmake_files(root)}
    shared = variable_values("\n".join(texts.values()))
    helpers = link_helpers(texts.values())

    for path, text in texts.items():
        local = variable_values(text)
        name_of_file = path.relative_to(root).as_posix()

        for match in ADD_LIBRARY_CALL.finditer(text):
            name = match.group(1)

            if "ALIAS" in match.group(2) or "$" in name or name in layers or name in unlayered:
                continue

            problems.append(f"{name_of_file}: library {name} has no layer in Tools/Layers.toml and is not in `unlayered`")

        for match in LINK_CALL.finditer(text):
            target = expand(match.group(1), local, shared).split()

            if len(target) != 1:
                continue

            for item in upward_links(target[0], expand(match.group(2), local, shared), layers):
                problems.append(f"{name_of_file}: {target[0]} (layer {layers[target[0]]}) links {item} (layer {layers[item]})")

        for helper_name, rows in helpers.items():
            for call in re.finditer(r"\b" + helper_name + r"\s*\(([^)]*)\)", text):
                words = call.group(1).replace('"', " ").replace(";", " ").split()

                for helper in rows:
                    links = helper_links(words, helper, local, shared)

                    if links is None:
                        continue

                    target, linked = links

                    for item in upward_links(target, linked, layers):
                        problems.append(
                            f"{name_of_file}: {target} (layer {layers[target]}) links {item} (layer {layers[item]}) through {helper_name}()"
                        )

    return problems


def selftest_layers(layers):
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)

        (fixture / "CMakeLists.txt").write_text(
            "add_library(engine_jobs STATIC a.cpp)\n"
            "target_link_libraries(engine_jobs PUBLIC engine::core\n    engine::ui)\n",  # jobs (2) -> ui (4): upward
            encoding="utf-8",
        )

        found = find_upward_links(fixture, layers)

        if len(found) != 1 or "engine_jobs" not in found[0]:
            print("selftest failed: the fixture's upward link was not reported:", found)

            return 1

        # A library missing from Layers.toml is a violation too.
        (fixture / "CMakeLists.txt").write_text("add_library(brand_new_library STATIC a.cpp)\n", encoding="utf-8")
        found = find_upward_links(fixture, layers)

        if len(found) != 1 or "brand_new_library" not in found[0]:
            print("selftest failed: an unlisted library was not reported:", found)

            return 1

        if find_upward_links(fixture, layers, {"brand_new_library"}):
            print("selftest failed: a library in `unlayered` was reported")

            return 1

        (fixture / "CMakeLists.txt").write_text("target_link_libraries(engine_ui PUBLIC engine::jobs)\n", encoding="utf-8")

        if find_upward_links(fixture, layers):
            print("selftest failed: a downward link was reported")

            return 1

        # An upward link hidden in a generator expression, in a variable set in another file, in a helper's argument, in what a
        # helper links itself, and in a .cmake file.
        helper = (
            'function(add_part name)\n    cmake_parse_arguments(ARG "" "" "LIBS" ${ARGN})\n'
            "    target_link_libraries(${name} PRIVATE ${ARG_LIBS})\nendfunction()\n"
            "function(add_view name)\n    target_link_libraries(${name} PRIVATE engine::ui)\nendfunction()\n"
            "set(EXTRA engine::ui)\n"
        )

        (fixture / "Helpers.cmake").write_text(helper, encoding="utf-8")

        for hidden in (
            "target_link_libraries(engine_jobs PUBLIC $<$<CONFIG:Debug>:engine::ui>)\n",
            'target_link_libraries(engine_jobs PUBLIC "${EXTRA}")\n',
            "add_part(engine_jobs SOURCES a.cpp LIBS engine::core engine::ui)\n",
            "add_view(engine_jobs)\n",
        ):
            (fixture / "CMakeLists.txt").write_text(hidden, encoding="utf-8")
            found = find_upward_links(fixture, layers)

            if len(found) != 1 or "engine_jobs" not in found[0] or "engine::ui" not in found[0]:
                print("selftest failed: a hidden upward link was not reported:", hidden.strip(), found)

                return 1

        (fixture / "CMakeLists.txt").write_text("add_part(engine_jobs LIBS engine::core)\nadd_view(some_program)\n", encoding="utf-8")
        (fixture / "Link.cmake").write_text("target_link_libraries(engine_jobs PUBLIC engine::ui)\n", encoding="utf-8")
        found = find_upward_links(fixture, layers)

        if len(found) != 1 or not found[0].startswith("Link.cmake:"):
            print("selftest failed: a link in a .cmake file was not reported alone:", found)

            return 1

    return 0


# Modules that may have .cpp files without a Tests folder: Source/Test is the test-support library itself. Every other module
# needs one, so that its systems can run without a window or a device.
MODULES_WITHOUT_TESTS = ("Test",)


def modules_without_tests(root):
    missing = []

    for module in sorted((root / "Source").iterdir()):
        if not module.is_dir() or module.name in MODULES_WITHOUT_TESTS:
            continue

        if any(module.glob("*.cpp")) and not (module / "Tests").is_dir():
            missing.append(module.name)

    return missing


def run_layers(arguments):
    layers = load_layers(ROOT)
    failures = selftest_layers(layers) if "--selftest" in arguments else 0
    problems = find_upward_links(ROOT, layers, load_unlayered(ROOT))

    for problem in problems:
        print("layer violation:", problem)

    untested = modules_without_tests(ROOT)

    for module in untested:
        print(f"no tests: Source/{module} has .cpp files but no Tests folder")

    problems = problems + untested

    if not problems and not failures:
        print(f"layers ok: {len(layers)} targets")

    return 1 if failures or problems else 0


# ---- rule integration -----------------------------------------------------------------------------------------
# Bypass rules that keep systems on the shared job system and reflection registry.
#
# Every file Tools/IntegrationRules/<topic>.toml holds [[rule]] tables, one file per topic:
#
#     name        short id shown in the report
#     pattern     regular expression searched in each line of each matching file
#     paths       glob list (repository-relative, forward slashes; * crosses folders) of files to scan
#     exclude     glob list of files to skip (the allowlist); optional
#     extensions  optional list, default .cpp .h .hpp .hlsl .hlsli .cmake
#     message     why the pattern is a bypass and what to use instead
#
# Matching:
#   - Lines whose first non-blank characters are // are ignored: comments may name what is forbidden.
#   - A rule whose paths and extensions match no file at all is a violation too.
#   - Why: after a folder rename it would guard nothing.
#   - That is judged only on git's list of files: a tree without one (a source archive) may lack whole folders.
#
# The self-test proves these:
#   - The rule reports a fixture violation and a rule that matches no file.
#   - It sees an untracked file.
#   - It honours an allowlist and comments.

DEFAULT_EXTENSIONS = (".cpp", ".h", ".hpp", ".hlsl", ".hlsli", ".cmake")
FORBIDDEN = "Global" + "Registry"  # spelled in two parts so this file does not match its own rule


def list_files(root):
    """(names, is_git_list): the files git lists under root, or without such a list every file found on disk."""

    names = git_listed_files(root)

    if names:
        return names, True

    return [p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file() and ".git" not in p.parts], False


def load_bypass_rules(root):
    rules = []

    for path in sorted((root / "Tools" / "IntegrationRules").glob("*.toml")):
        for rule in tomllib.loads(path.read_text(encoding="utf-8")).get("rule", []):
            rule["file"] = path.name
            rules.append(rule)

    return rules


def load_bypass_allowlist(root):
    """Tools/IntegrationAllowlist.toml: [[allow]] rule = "<rule name>", path = "<file>", reason = "<why>" (all three required)."""

    path = root / "Tools" / "IntegrationAllowlist.toml"

    if not path.is_file():
        return set()

    entries = tomllib.loads(path.read_text(encoding="utf-8")).get("allow", [])

    return {(entry["rule"], entry["path"]) for entry in entries if entry.get("reason")}


def matches(name, globs):
    return any(fnmatch.fnmatchcase(name, g) for g in globs)


def code_lines(text, name):
    """The lines of `text` with comment-only text blanked, so the numbers stay: a `//` line, the inside of a block comment, and for a
    CMake file a `#` line. A banned name that is only mentioned in a comment is no violation."""

    if name.endswith((".cmake", ".txt")):
        return ["" if line.lstrip().startswith("#") else line for line in text.splitlines()]

    # One left-to-right pass over string, character, line-comment and block-comment alternatives: a `/*` inside a `//` comment or inside
    # a string such as "Source/*" does not start a block comment that eats real code below it. Only a comment is blanked.
    # An encoding prefix (u8 u U L, also before R) is plain text before the quote, so it needs no alternative of its own. A number is
    # taken whole, so the `'` of a digit separator (1'000, 0xAB'CD) never opens a character literal.
    token = re.compile(
        r"""R"(?P<delimiter>[^()\\\s"]{0,16})\(.*?\)(?P=delimiter)"|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'"""
        r"""|\b[0-9](?:[0-9A-Za-z_.]|'[0-9A-Za-z_]|[eEpP][+-])*"""
        r"""|(?P<comment>//[^\n]*|/\*.*?\*/)""",
        flags=re.DOTALL,
    )

    text = token.sub(lambda found: re.sub(r"[^\n]", " ", found.group(0)) if found.group("comment") else found.group(0), text)

    return [line if line.strip() else "" for line in text.splitlines()]


def find_bypasses(root, files=None):
    """Violations in `files`. None checks the whole tree, and then, on git's list, also reports a rule that matches no file."""

    reports_unmatched = False

    if files is None:
        files, reports_unmatched = list_files(root)

    problems = []
    allowed = load_bypass_allowlist(root)

    for rule in load_bypass_rules(root):
        pattern = re.compile(rule["pattern"])
        extensions = tuple(rule.get("extensions", DEFAULT_EXTENSIONS))
        scope = [name for name in files if name.endswith(extensions) and matches(name, rule["paths"])]

        if reports_unmatched and not scope:
            problems.append(f"Tools/IntegrationRules/{rule['file']}: rule {rule['name']} matches no file")

        for name in scope:
            if matches(name, rule.get("exclude", [])) or (rule["name"], name) in allowed:
                continue

            path = root / name

            if not path.is_file():
                continue

            for number, line in enumerate(code_lines(path.read_text(encoding="utf-8", errors="replace"), name), 1):
                if pattern.search(line):
                    problems.append(f"{name}:{number}: [{rule['name']}] {rule['message']}")

    return problems


def selftest_integration():
    if not matches("Source/A.cpp", ["Source/*.cpp"]) or matches("source/A.cpp", ["Source/*.cpp"]):
        print("selftest failed: glob matching must be case-sensitive on every host")

        return 1

    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "Tools" / "IntegrationRules").mkdir(parents=True)
        (fixture / "Source").mkdir()
        (fixture / "Source" / "bad.cpp").write_text(f"void F() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Source" / "allowed.cpp").write_text(f"void G() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Source" / "note.cpp").write_text(f"// {FORBIDDEN} is gone\n", encoding="utf-8")

        (fixture / "Tools" / "IntegrationRules" / "t.toml").write_text(
            f'[[rule]]\nname = "x"\npattern = "{FORBIDDEN}"\npaths = ["Source/*"]\nexclude = ["Source/allowed.cpp"]\nmessage = "m"\n',
            encoding="utf-8",
        )

        (fixture / "Source" / "listed.cpp").write_text(f"void H() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Tools" / "IntegrationAllowlist.toml").write_text(
            '[[allow]]\nrule = "x"\npath = "Source/listed.cpp"\nreason = "documented exception"\n', encoding="utf-8"
        )
        (fixture / "Source" / "block.cpp").write_text(f"/* {FORBIDDEN} was here\n   and {FORBIDDEN} there */\nint x;\n", encoding="utf-8")
        (fixture / "Source" / "same_line.cpp").write_text(f"/* {FORBIDDEN} */ void J() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Source" / "slash_star.cpp").write_text(
            f"// paths: Source/*\nvoid K() {{ {FORBIDDEN}(); }}\n/* a comment */\n", encoding="utf-8"
        )
        (fixture / "Source" / "string_slash_star.cpp").write_text(
            f'const char* kPaths = "Source/*";\nvoid L() {{ {FORBIDDEN}(); }}\nchar c = \'"\';\n/* a comment */\n', encoding="utf-8"
        )

        (fixture / "Source" / "prefixed_literals.cpp").write_text(
            f'auto a = u8\'"\'; auto s = "// text"; {FORBIDDEN}();\n'  # a prefixed char literal holding a quote
            f"auto b = u'\\''; auto s = \"// text\"; {FORBIDDEN}();\n"  # an escaped quote
            f'auto c = U\'"\'; auto s = L"// text"; {FORBIDDEN}();\n'
            f"auto d = 1'000 + 0xAB'CD + 0b1'0; auto s = \"// text\"; {FORBIDDEN}();\n"  # digit separators
            f'auto e = u8R"x(" // )x"; {FORBIDDEN}();\n'  # a prefixed raw string
            f"auto f = L'x'; /* {FORBIDDEN} */ // {FORBIDDEN}\n",  # comments after a prefixed char are still blanked
            encoding="utf-8",
        )

        (fixture / "Source" / "Part.cmake").write_text(f"# {FORBIDDEN}\n{FORBIDDEN}()\n", encoding="utf-8")
        found = find_bypasses(fixture, ["Source/bad.cpp", "Source/allowed.cpp", "Source/note.cpp", "Source/listed.cpp", "Source/block.cpp"])

        if len(found) != 1 or not found[0].startswith("Source/bad.cpp:1:"):
            print("selftest failed:", found)

            return 1

        found = find_bypasses(fixture, ["Source/same_line.cpp", "Source/Part.cmake", "Source/slash_star.cpp"])
        wanted = ["Source/same_line.cpp:1:", "Source/Part.cmake:2:", "Source/slash_star.cpp:2:"]  # a `/*` in a `//` line hides nothing

        if [problem.split(" ")[0] for problem in found] != wanted:
            print("selftest failed (a comment next to code, a CMake comment):", found)

            return 1

        found = find_bypasses(fixture, ["Source/string_slash_star.cpp"])  # a `/*` inside a string hides nothing either

        if [problem.split(" ")[0] for problem in found] != ["Source/string_slash_star.cpp:2:"]:
            print("selftest failed (a `/*` inside a string literal):", found)

            return 1

        found = find_bypasses(fixture, ["Source/prefixed_literals.cpp"])  # a prefix before a quote hides nothing

        if [problem.split(" ")[0] for problem in found] != [f"Source/prefixed_literals.cpp:{line}:" for line in range(1, 6)]:
            print("selftest failed (prefixed character and string literals):", found)

            return 1

        (fixture / "Tools" / "IntegrationRules" / "u.toml").write_text(
            f'[[rule]]\nname = "empty"\npattern = "{FORBIDDEN}"\npaths = ["Nowhere/*"]\nmessage = "m"\n', encoding="utf-8"
        )
        expected = ["Tools/IntegrationRules/u.toml: rule empty matches no file"]
        # The fixture without a git list first, then the same files tracked by git, where git is installed.
        cases = ((False, []), (True, expected)) if shutil.which("git") else ((False, []),)

        for is_tracked, wanted in cases:
            if is_tracked:
                for arguments in (["init", "-q"], ["add", "-A"]):
                    subprocess.run(["git", "-C", str(fixture), *arguments], capture_output=True, check=True)

            found = find_bypasses(fixture)
            unmatched = [problem for problem in found if problem.endswith("matches no file")]

            if unmatched != wanted:
                print(f"selftest failed (rule that matches no file, git list {is_tracked}):", found)

                return 1

            if is_tracked:  # a file git has never seen is checked too
                (fixture / "Source" / "new.cpp").write_text(f"void I() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")

                if not any(problem.startswith("Source/new.cpp:1:") for problem in find_bypasses(fixture)):
                    print("selftest failed: an untracked file was not checked")

                    return 1

    return 0


def run_integration(arguments):
    failures = selftest_integration() if "--selftest" in arguments else 0
    problems = find_bypasses(ROOT)

    for problem in problems:
        print("integration violation:", problem)

    if not problems and not failures:
        print(f"integration ok: {len(load_bypass_rules(ROOT))} rules")

    return 1 if failures or problems else 0


# ---- rule reflected -------------------------------------------------------------------------------------------
# Settings, description, statistics and option structs must be reflected.
#
# What is scanned:
#   - The headers under Source/, not tests, benchmarks or tools.
#   - `struct <Name>` where Name ends in Settings, Desc, Stats or Options.
#   - At any indentation: inside a namespace or another type.
#   - With or without alignas(...) or [[attributes]] before the name, final, or a base list after it.
#
# Not reported or skipped:
#   - A forward declaration is not a definition and is not reported.
#   - In a tree without git every header on disk is scanned.
#   - A listed file that is not on disk (deleted, or outside a sparse checkout) is skipped.
#
# Such a struct must have one of these:
#   - META_STRUCT(...) or a //[[meta::struct]] comment on the line above.
#   - So the inspector, the JSON files, the command line and the profile plots can read it.
#   - Or be listed in Tools/ReflectedTypesAllow.toml as "path:Name".
#
# Headers with a tag:
#   - A tag is META_STRUCT, META_ENUM or a //[[meta::struct]] / //[[meta::enum]] comment.
#   - Such a header must also be in the HEADERS of a metagen_target() call of some CMakeLists.txt.
#   - Otherwise its tags generate nothing.

# What may stand between `struct` and the name: alignas(...), with one level of parentheses inside, and [[attributes]].
STRUCT_ATTRIBUTE = r"(?:alignas\s*\((?:[^()]|\([^()]*\))*\)|\[\[[^\]]*\]\])"
# A definition: after the name only a body, a base list, a comment or the end of the line. `;` or `*` means it is not one.
STRUCT = re.compile(
    r"^\s*struct\s+(?:" + STRUCT_ATTRIBUTE + r"\s*)*(\w*(?:Settings|Desc|Stats|Options))\b\s*(?:final\b\s*)?(?:\{|:(?!:)|//|/\*|$)"
)
STRUCT_TAGS = ("META_STRUCT", "//[[meta::struct")
REFLECTED_SKIPPED_PARTS = ("/Tests/", "/Bench/", "/Tools/")
TAG = re.compile(r"^\s*(?:META_(?:STRUCT|ENUM)\(|//\[\[meta::(?:struct|enum)\b)")
METAGEN_CALL = re.compile(r"\bmetagen_target\s*\((.*?)\)", re.DOTALL)
METAGEN_KEYWORDS = ("HEADERS", "TABLES", "INCLUDE_ROOT", "BATCH_SIZE")


def list_headers(root):
    names = git_listed_files(root, "Source")

    if not names:
        names = [p.relative_to(root).as_posix() for folder in ("Source",) for p in (root / folder).rglob("*.h")]

    return [f for f in names if f.endswith(".h") and not any(part in "/" + f for part in REFLECTED_SKIPPED_PARTS) and (root / f).is_file()]


def find_unreflected(root, allowed):
    problems = []

    for name in list_headers(root):
        lines = (root / name).read_text(encoding="utf-8", errors="replace").split("\n")

        for index, line in enumerate(lines):
            match = STRUCT.match(line)

            if not match:
                continue

            # The formatter keeps one blank line between a tag macro and its struct (SeparateDefinitionBlocks), so blank lines are skipped.
            above = index - 1

            while above >= 0 and not lines[above].strip():
                above -= 1

            tagged = above >= 0 and lines[above].lstrip().startswith(STRUCT_TAGS)

            if not tagged and f"{name}:{match.group(1)}" not in allowed:
                problems.append(
                    f"{name}:{index + 1}: struct {match.group(1)} is not reflected (add META_STRUCT or list it in Tools/ReflectedTypesAllow.toml)"
                )

    return problems


def generated_headers(root):
    """Paths (relative to root, forward slashes) of every header named in the HEADERS of a metagen_target() call."""

    listed, problems = set(), []

    for folder, dirs, files in os.walk(root):
        dirs[:] = [name for name in dirs if name.lower() != "thirdparty" and not name.lower().startswith("build") and name != ".git"]

        if "CMakeLists.txt" not in files:
            continue

        cmake = Path(folder) / "CMakeLists.txt"

        for call in METAGEN_CALL.findall(cmake.read_text(encoding="utf-8", errors="replace")):
            words = re.sub(r"#[^\n]*", "", call).split()
            section = None

            for word in words[1:]:
                if word in METAGEN_KEYWORDS:
                    section = word
                elif section == "HEADERS" and "${" not in word:
                    try:
                        listed.add((cmake.parent / word.strip('"')).resolve().relative_to(root.resolve()).as_posix())
                    except ValueError:
                        problems.append(f"{cmake.relative_to(root).as_posix()}: header {word} is outside the repository")

    return listed, problems


def is_listed(name, listed):
    """Path membership by the file system's own rule: Windows ignores letter case, and there the folder's case on disk (what
    resolve() returns) can differ from the case git tracks."""

    return os.path.normcase(name) in {os.path.normcase(path) for path in listed}


def find_ungenerated(root):
    """Tagged headers that no metagen_target() generates code for."""

    listed, problems = generated_headers(root)

    for name in list_headers(root):
        text = (root / name).read_text(encoding="utf-8", errors="replace")

        if any(TAG.match(line) for line in text.split("\n")) and not is_listed(name, listed):
            problems.append(f"{name}: has reflection tags but is in no metagen_target(... HEADERS ...); its tags generate nothing")

    return problems


def selftest_reflected():
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "Source").mkdir()

        (fixture / "Source" / "a.h").write_text(
            "META_STRUCT(inspect)\nstruct GoodSettings\n{\n};\nMETA_STRUCT(inspect)\n\nstruct SpacedSettings\n{\n};\nstruct BadStats\n{\n};\nstruct ListedDesc\n{\n};\n",
            encoding="utf-8",
        )

        found = find_unreflected(fixture, {"Source/a.h:ListedDesc"})

        if len(found) != 1 or "BadStats" not in found[0]:
            print("selftest failed:", found)

            return 1

        # Indented and decorated definitions are definitions; a tag comment counts; a forward declaration and a variable do not.
        (fixture / "Source" / "nested.h").write_text(
            "namespace n\n{\n    struct IndentedSettings\n    {\n    };\n    struct alignas(64) AlignedStats\n    {\n    };\n"
            "    struct BasedOptions : Base\n    {\n    };\n    struct [[nodiscard]] MarkedDesc final {};\n"
            "    //[[meta::struct]]\n    struct CommentSettings\n    {\n    };\n    struct ForwardDesc;\n"
            "    struct UsedDesc* pointer = nullptr;\n}\n",
            encoding="utf-8",
        )

        found = find_unreflected(fixture, {"Source/a.h:ListedDesc", "Source/a.h:BadStats"})
        reported = sorted(problem.split(" struct ")[1].split()[0] for problem in found)

        if reported != ["AlignedStats", "BasedOptions", "IndentedSettings", "MarkedDesc"]:
            print("selftest failed (indented and decorated structs):", found)

            return 1

        (fixture / "Source" / "nested.h").unlink()
        # b.h is tagged and generated, c.h is tagged and in no metagen_target: only c.h is reported.
        (fixture / "Source" / "b.h").write_text("META_STRUCT()\nstruct B\n{\n};\n", encoding="utf-8")
        (fixture / "Source" / "c.h").write_text("//[[meta::struct]]\nstruct C\n{\n};\n", encoding="utf-8")
        (fixture / "Source" / "CMakeLists.txt").write_text(
            'metagen_target(lib HEADERS a.h\n    b.h INCLUDE_ROOT "${X}")\n', encoding="utf-8"
        )
        found = find_ungenerated(fixture)

        if len(found) != 1 or not found[0].startswith("Source/c.h"):
            print("selftest failed (ungenerated):", found)

            return 1

        (fixture / "Source" / "Outside").mkdir()
        (fixture / "Source" / "Outside" / "CMakeLists.txt").write_text(
            "metagen_target(lib HEADERS ../../../Other/x.h)\n", encoding="utf-8"
        )  # a header outside the repository must not abort the check
        (fixture / "build-debug").mkdir()
        (fixture / "build-debug" / "CMakeLists.txt").write_text("metagen_target(lib HEADERS ../Source/c.h)\n", encoding="utf-8")
        outside = find_ungenerated(fixture)

        if (
            len(outside) != 2
            or not any("../../../Other/x.h" in problem for problem in outside)
            or not any(problem.startswith("Source/c.h") for problem in outside)
        ):
            print("selftest failed (header outside the repository):", outside)

            return 1

        if shutil.which("git"):  # a header git has never seen is checked, one it tracks but that is gone from disk is not
            for arguments in (["init", "-q"], ["add", "-A"]):
                subprocess.run(["git", "-C", str(fixture), *arguments], capture_output=True, check=True)

            (fixture / "Source" / "b.h").unlink()
            (fixture / "Source" / "new.h").write_text("struct NewSettings\n{\n};\n", encoding="utf-8")
            found = find_unreflected(fixture, {"Source/a.h:ListedDesc", "Source/a.h:BadStats"})

            if len(found) != 1 or not found[0].startswith("Source/new.h:1:"):
                print("selftest failed (untracked header):", found)

                return 1

    ignores_case = os.path.normcase("A") == os.path.normcase("a")

    if is_listed("Source/A.h", {"source/A.h"}) != ignores_case:
        print("selftest failed: header paths must compare as the file system compares them")

        return 1

    return 0


def run_reflected(arguments):
    failures = selftest_reflected() if "--selftest" in arguments else 0
    allowed = set(tomllib.loads((ROOT / "Tools" / "ReflectedTypesAllow.toml").read_text(encoding="utf-8"))["allow"])
    problems = find_unreflected(ROOT, allowed) + find_ungenerated(ROOT)

    for problem in problems:
        print("reflection coverage:", problem)

    if not problems and not failures:
        print(f"reflection coverage ok: {len(allowed)} types allow-listed")

    return 1 if failures or problems else 0


# ---- rule comments --------------------------------------------------------------------------------------------
# A member name written in a header comment must exist in the code.
#
# How it works:
#   - Takes every `m_Name` word from the `//` comment lines of the headers under Source/.
#   - Reports the ones that appear nowhere outside comments in any source, header, shader, .meta or .py file of the repository.
#   - Those are renamed or removed fields that the usage blocks at the top of headers still name.

HEADER_FOLDERS = ("Source",)
CODE_SUFFIXES = {".h", ".hpp", ".inl", ".cpp", ".hlsl", ".hlsli", ".meta", ".py"}
COMMENT_SKIPPED_PARTS = {"ThirdParty", "thirdparty", ".git", ".tooling", "build", "Build"}
MEMBER_WORD = re.compile(r"\bm_[A-Z]\w*")
LINE_COMMENT = re.compile(r"//.*$")
# Words a comment may use as a placeholder, or that name a member of a type outside the repository.
ALLOWED_COMMENT_WORDS = {"m_Name", "m_Foo", "m_Bar", "m_Value"}


def comment_source_files(root):
    paths = []

    for folder, dirs, files in os.walk(root):
        dirs[:] = [
            name for name in dirs if name not in COMMENT_SKIPPED_PARTS and (Path(folder) != root or not name.lower().startswith("build"))
        ]
        paths.extend(Path(folder) / name for name in files if Path(name).suffix in CODE_SUFFIXES)

    yield from sorted(paths)


def split_code_and_comment(line):
    match = LINE_COMMENT.search(line)

    if not match or '"' in line[: match.start()] and line[: match.start()].count('"') % 2:
        return line, ""  # a // inside a string literal is code

    return line[: match.start()], match.group(0)


def find_stale_comment_names(root):
    code_words = set()
    comments = []  # (path, line number, word)

    for path in comment_source_files(root):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue

        is_header = path.suffix in (".h", ".hpp") and path.relative_to(root).parts[0] in HEADER_FOLDERS

        for number, line in enumerate(text.splitlines(), 1):
            code, comment = split_code_and_comment(line)
            code_words.update(MEMBER_WORD.findall(code))

            if path.suffix in (".meta", ".py"):
                code_words.update(MEMBER_WORD.findall(comment))

            if is_header and comment:
                comments += [(path, number, word) for word in MEMBER_WORD.findall(comment)]

    return [
        f"{path.relative_to(root).as_posix()}:{number}: {word} is named in a comment and appears in no code"
        for path, number, word in comments
        if word not in code_words and word not in ALLOWED_COMMENT_WORDS
    ]


def selftest_comments():
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "Source").mkdir()
        (root / "Source" / "A.h").write_text("struct A { int m_Real; };\n// usage: a.m_Real = a.m_Gone;\n", encoding="utf-8")
        found = find_stale_comment_names(root)

        if len(found) != 1 or "m_Gone" not in found[0]:
            print("selftest failed: the stale name was not reported alone:", found)

            return 1

    return 0


def run_comments(arguments):
    failures = selftest_comments() if "--selftest" in arguments else 0
    problems = find_stale_comment_names(ROOT)

    for problem in problems:
        print("stale comment name:", problem)

    if not problems and not failures:
        print("comment identifiers ok")

    return 1 if failures or problems else 0


# ---- rule includes --------------------------------------------------------------------------------------------
# No file of Source/ has more #include lines than Tools/IncludeCaps.toml allows (compile time).
#
# How it works:
#   - Counts the #include lines of every .h, .hpp, .cpp and .inl file below Source/ (not ThirdParty).
#   - A file over `max_includes` needs a row in [allowed] and may not exceed it.
#   - A row above the file's real count is reported as well.
#     So a fix lowers its row in the same commit and the rows only shrink.
#
# Limits:
#   - The count needs no compiler and is the same on every machine.
#   - The preprocessed size, which would need a build, is not checked.

INCLUDE_CAP_SUFFIXES = (".h", ".hpp", ".cpp", ".inl")
INCLUDE_CAP_SKIPPED_PARTS = ("ThirdParty", "thirdparty")
INCLUDE_LINE = re.compile(r"^[ \t]*#[ \t]*include\b", re.MULTILINE)
BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.DOTALL)


def count_includes(text):
    return len(INCLUDE_LINE.findall(BLOCK_COMMENT.sub("", text)))


def include_cap_problems(counts, limit, allowed):
    """Messages for {path: include count} against the limit and the {path: row} table; empty when all is in order."""

    found = []

    for path, count in sorted(counts.items()):
        row = allowed.get(path)

        if row is None and count > limit:
            found.append(f"{path}: {count} includes, the limit is {limit} (split the file or add a row to Tools/IncludeCaps.toml)")
        elif row is not None and count > row:
            found.append(f"{path}: {count} includes, its row allows {row}")
        elif row is not None and count <= limit:
            found.append(f"{path}: {count} includes is within the limit {limit}: remove its row")
        elif row is not None and row > count:
            found.append(f"{path}: its row says {row} but the file has {count}: lower the row")

    for path in sorted(allowed):
        if path not in counts:
            found.append(f"{path}: a row for a file that does not exist: remove it")

    return found


def include_counts(root):
    counts = {}

    for path in sorted((root / "Source").rglob("*")):
        relative = path.relative_to(root).as_posix()

        if path.suffix in INCLUDE_CAP_SUFFIXES and not any(part in INCLUDE_CAP_SKIPPED_PARTS for part in path.parts):
            counts[relative] = count_includes(path.read_text(encoding="utf-8", errors="replace"))

    return counts


def selftest_includes():
    failures = 0

    cases = (
        ("within the limit", {"a.cpp": 40}, 40, {}, []),
        ("over the limit without a row", {"a.cpp": 41}, 40, {}, ["a.cpp"]),
        ("within its row", {"a.cpp": 60}, 40, {"a.cpp": 60}, []),
        ("over its row", {"a.cpp": 61}, 40, {"a.cpp": 60}, ["a.cpp"]),
        ("a row above the count", {"a.cpp": 50}, 40, {"a.cpp": 60}, ["a.cpp"]),
        ("a row for a missing file", {}, 40, {"gone.cpp": 60}, ["gone.cpp"]),
        ("a row at or below the limit", {"a.cpp": 10}, 40, {"a.cpp": 40}, ["a.cpp"]),
    )

    for name, counts, limit, allowed, expected in cases:
        found = [message.split(":")[0] for message in include_cap_problems(counts, limit, allowed)]

        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1

    if count_includes('#include <a>\n  # include "b"\n// #include <c>\nint x; // #include <d>\n/*\n#include <e>\n*/\n') != 2:
        print("selftest failed: the include counter")
        failures += 1

    return failures


def run_includes(arguments):
    failures = selftest_includes() if "--selftest" in arguments else 0
    rules = tomllib.loads((ROOT / "Tools" / "IncludeCaps.toml").read_text(encoding="utf-8"))
    counts = include_counts(ROOT)
    found = include_cap_problems(counts, rules["max_includes"], rules.get("allowed", {}))

    for message in found:
        print(f"check_include_caps: FAIL: {message}")

    if not found:
        print(f"check_include_caps: ok, {len(counts)} files, none over {rules['max_includes']} includes except its row")

    return 1 if failures or found else 0


# ---- rule views -----------------------------------------------------------------------------------------------
# Every table struct of Source/ has a natvis entry or a row in Tools/NatvisMissing.toml.
#
# Table struct:
#   - `struct <Name>Table` or `struct <Name>Tables`, defined (not only declared) in a header below Source/.
#
# Covered:
#   - A Source/**/*.natvis file has a <Type Name="..."> that names it as a whole word.
#   - Examples: `render::InstanceTable`, `core::SlotTable<*>`.
#
# The `missing` list:
#   - A struct without an entry needs a row in it.
#   - A row whose struct has an entry by now (or no longer exists) is reported, so the list only shrinks.
#
# Limits:
#   - The text of the entry is not judged.
#   - The rule view-files checks the files, and a debugger session is the final test.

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


def view_coverage_problems(structs, type_names, missing):
    """Messages for {struct: definitions}, the natvis last names and the set of rows; a struct defined in two namespaces needs two entries."""

    found = []

    for struct in sorted(structs):
        covered = sum(1 for name in type_names if name == struct) >= structs[struct]

        if not covered and struct not in missing:
            found.append(f"{struct}: no natvis entry (add one to a Source/**/*.natvis, or a row to Tools/NatvisMissing.toml)")
        elif covered and struct in missing:
            found.append(f"{struct}: has a natvis entry now: remove it from Tools/NatvisMissing.toml")

    for struct in sorted(set(missing) - set(structs)):
        found.append(f"{struct}: a row for a table struct that no longer exists: remove it")

    return found


def selftest_views():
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
            for message in view_coverage_problems(table_structs(header_texts), type_names, set(missing))
        ]

        if expected and found != expected or not expected and found:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1

    return failures


def run_views(arguments):
    failures = selftest_views() if "--selftest" in arguments else 0

    headers = [
        path.read_text(encoding="utf-8", errors="replace")
        for path in sorted((ROOT / "Source").rglob("*.h"))
        if "ThirdParty" not in path.parts
    ]

    natvis = [path.read_text(encoding="utf-8", errors="replace") for path in sorted((ROOT / "Source").rglob("*.natvis"))]
    missing = set(tomllib.loads((ROOT / "Tools" / "NatvisMissing.toml").read_text(encoding="utf-8"))["missing"])
    found = view_coverage_problems(table_structs(headers), natvis_names(natvis), missing)

    for message in found:
        print(f"check_natvis_coverage: FAIL: {message}")

    if not found:
        print(f"check_natvis_coverage: ok, {sum(table_structs(headers).values())} table structs, {len(missing)} without a visualiser yet")

    return 1 if failures or found else 0


# ---- rule view-files ------------------------------------------------------------------------------------------
# Checks a .natvis file without a debugger.
#
# What is checked:
#   - Well-formed XML and the natvis namespace.
#   - Only the elements and attributes that the natvis schema allows where this project's views use them.
#   - Every problem is printed as `<file>: <problem>`.
#
# Element and attribute lists:
#   - They are the subset of the schema that the project's natvis files use.
#   - The schema ships with Visual Studio (Common7/Packages/Debugger/Visualizers/natvis.xsd).
#   - A file that uses more is reported: add the name to the lists when a view needs it.
#   - A debugger session is still the final test.

NATVIS_NAMESPACE = "http://schemas.microsoft.com/vstudio/debugger/natvis/2010"

# element -> (allowed attributes, required attributes, allowed children)
NATVIS_SCHEMA = {
    "AutoVisualizer": (set(), set(), {"Type"}),
    "Type": ({"Name", "Priority", "Inheritable"}, {"Name"}, {"DisplayString", "StringView", "Expand", "AlternativeType"}),
    "AlternativeType": ({"Name"}, {"Name"}, set()),
    "DisplayString": ({"Condition", "Optional"}, set(), set()),
    "StringView": ({"Condition", "Optional"}, set(), set()),
    "Expand": (
        {"HideRawView"},
        set(),
        {"Item", "ArrayItems", "IndexListItems", "LinkedListItems", "TreeItems", "ExpandedItem", "Synthetic", "CustomListItems"},
    ),
    "Item": ({"Name", "Condition", "Optional", "ExcludeView", "IncludeView"}, {"Name"}, set()),
    "ExpandedItem": ({"Condition", "Optional"}, set(), set()),
    "ArrayItems": ({"Condition", "Optional"}, set(), {"Size", "ValuePointer", "Direction", "Rank", "LowerBound"}),
    "IndexListItems": ({"Condition", "Optional"}, set(), {"Size", "ValueNode"}),
    "Size": ({"Condition", "Optional"}, set(), set()),
    "ValuePointer": ({"Condition", "Optional"}, set(), set()),
    "ValueNode": ({"Condition", "Optional", "Name"}, set(), set()),
    "CustomListItems": (
        {"Condition", "Optional", "MaxItemsPerView"},
        set(),
        {"Variable", "Size", "Loop", "If", "Elseif", "Else", "Exec", "Item", "Break"},
    ),
    "Variable": ({"Name", "InitialValue"}, {"Name", "InitialValue"}, set()),
    "Loop": ({"Condition"}, set(), {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "If": ({"Condition"}, {"Condition"}, {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "Elseif": ({"Condition"}, {"Condition"}, {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "Else": (set(), set(), {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "Exec": ({"Condition"}, set(), set()),
    "Break": ({"Condition"}, set(), set()),
    "Synthetic": ({"Name", "Condition", "Optional"}, {"Name"}, {"DisplayString", "StringView", "Expand"}),
}

NATVIS_TEXT_REQUIRED = {"Item", "DisplayString", "Size", "ValuePointer", "Exec", "ExpandedItem", "ValueNode"}


def natvis_local_name(tag):
    if not tag.startswith("{" + NATVIS_NAMESPACE + "}"):
        return None

    return tag[len(NATVIS_NAMESPACE) + 2 :]


def check_natvis_element(element, path, problems):
    name = natvis_local_name(element.tag)

    if name is None:
        problems.append(f"{path}: element {element.tag} is not in the natvis namespace")

        return

    if name not in NATVIS_SCHEMA:
        problems.append(f"{path}: unknown element {name}")

        return

    allowed, required, children = NATVIS_SCHEMA[name]

    for attribute in element.attrib:
        if attribute not in allowed:
            problems.append(f"{path}/{name}: attribute {attribute} is not allowed")

    for attribute in required - set(element.attrib):
        problems.append(f"{path}/{name}: attribute {attribute} is missing")

    if name in NATVIS_TEXT_REQUIRED and not (element.text or "").strip():
        problems.append(f"{path}/{name}: the expression is empty")

    for child in element:
        child_name = natvis_local_name(child.tag)

        if child_name is not None and child_name not in children:
            problems.append(f"{path}/{name}: {child_name} is not allowed here")

        check_natvis_element(child, f"{path}/{name}", problems)


def check_natvis_file(path):
    problems = []

    try:
        root = ElementTree.parse(path).getroot()
    except (OSError, ElementTree.ParseError) as error:
        return [f"not well-formed XML: {error}"]

    if natvis_local_name(root.tag) != "AutoVisualizer":
        problems.append(f"root element is {root.tag}, not AutoVisualizer in the natvis namespace")

        return problems

    check_natvis_element(root, "", problems)

    return problems


def run_view_files(arguments):
    parser = argparse.ArgumentParser(prog="CheckSource.py --rule view-files")
    parser.add_argument("files", nargs="+")
    options = parser.parse_args(arguments)
    failed = 0

    for path in options.files:
        problems = check_natvis_file(path)

        for problem in problems:
            print(f"{path}: {problem}")

        if problems:
            failed = 1
        else:
            print(f"{path}: ok")

    return failed


RULES = (
    tool_common.Rule("layers", run_layers, "a library links only libraries of its own or a lower layer"),
    tool_common.Rule("integration", run_integration, "systems use the shared job system and reflection, no private threads or tables"),
    tool_common.Rule("reflected", run_reflected, "settings, description and statistics structs are reflected"),
    tool_common.Rule("comments", run_comments, "a member name written in a header comment exists in the code"),
    tool_common.Rule("includes", run_includes, "no source file has more include lines than its limit allows"),
    tool_common.Rule("views", run_views, "every table struct has a debugger view, or a row that says why not"),
    tool_common.Rule("view-files", run_view_files, "the named debugger view files are valid"),
)


if __name__ == "__main__":
    sys.exit(tool_common.run_rule("Tools/CheckSource.py", RULES, sys.argv[1:]))
