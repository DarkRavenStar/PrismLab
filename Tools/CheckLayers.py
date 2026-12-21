# Tools/CheckLayers.py
"""Layer check: a library target may link only targets of the same or a lower layer (Tools/layers.toml).

Usage: python -I Tools/CheckLayers.py [--selftest]
Reads every CMakeLists.txt and *.cmake file in the tree (not ThirdParty/ or build*/), takes each
target_link_libraries(<target> ...) call, and reports every link from a layered target to a layered target with a higher
number. A linked name is found wherever it stands in the call:
  - in a generator expression ($<$<CONFIG:Debug>:engine::ui>) or in quotes;
  - in a variable, with every value a set() or list(APPEND) gives it (in the same file, otherwise in any file);
  - in a call of a function() or macro() of the tree that links its target: what the function links itself, and the call's
    words it passes on (${ARG_<KEYWORD>}, ${ARGN} or a named parameter).
It reads the text only: a link made in another way (set_target_properties, a name assembled from pieces, a helper that calls
a second helper) is not seen. Every add_library target (not an ALIAS, not a name built from a variable) must have a layer row
or sit in the `unlayered` list of layers.toml, otherwise it is reported: a new library cannot escape the rule by not being
listed. Exit code: 0 clean, 1 a violation or a failed self-test.
--selftest first runs the checker on fixtures that link upward and requires each link to be reported (a checker that finds
nothing is not a checker), then checks the real tree.
"""

import os
import re
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SKIPPED_DIRS = ("ThirdParty", "thirdparty", ".git", ".tooling")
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
    return tomllib.loads((root / "Tools" / "layers.toml").read_text(encoding="utf-8"))["layers"]


def load_unlayered(root):
    return set(tomllib.loads((root / "Tools" / "layers.toml").read_text(encoding="utf-8")).get("unlayered", []))


def cmake_files(root):
    paths = []
    for folder, dirs, files in os.walk(root):
        if Path(folder) == root:
            dirs[:] = [name for name in dirs if name not in SKIPPED_DIRS and not name.startswith("build")]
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


def check_tree(root, layers, unlayered=frozenset()):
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
            problems.append(f"{name_of_file}: library {name} has no layer in Tools/layers.toml and is not in `unlayered`")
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


def selftest(layers):
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "CMakeLists.txt").write_text(
            "add_library(engine_jobs STATIC a.cpp)\n"
            "target_link_libraries(engine_jobs PUBLIC engine::core\n    engine::ui)\n",  # jobs (2) -> ui (4): upward
            encoding="utf-8",
        )
        found = check_tree(fixture, layers)
        if len(found) != 1 or "engine_jobs" not in found[0]:
            print("selftest failed: the fixture's upward link was not reported:", found)
            return 1
        # A library missing from layers.toml is a violation too.
        (fixture / "CMakeLists.txt").write_text("add_library(brand_new_library STATIC a.cpp)\n", encoding="utf-8")
        found = check_tree(fixture, layers)
        if len(found) != 1 or "brand_new_library" not in found[0]:
            print("selftest failed: an unlisted library was not reported:", found)
            return 1
        if check_tree(fixture, layers, {"brand_new_library"}):
            print("selftest failed: a library in `unlayered` was reported")
            return 1
        (fixture / "CMakeLists.txt").write_text("target_link_libraries(engine_ui PUBLIC engine::jobs)\n", encoding="utf-8")
        if check_tree(fixture, layers):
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
            found = check_tree(fixture, layers)
            if len(found) != 1 or "engine_jobs" not in found[0] or "engine::ui" not in found[0]:
                print("selftest failed: a hidden upward link was not reported:", hidden.strip(), found)
                return 1
        (fixture / "CMakeLists.txt").write_text("add_part(engine_jobs LIBS engine::core)\nadd_view(some_program)\n", encoding="utf-8")
        (fixture / "Link.cmake").write_text("target_link_libraries(engine_jobs PUBLIC engine::ui)\n", encoding="utf-8")
        found = check_tree(fixture, layers)
        if len(found) != 1 or not found[0].startswith("Link.cmake:"):
            print("selftest failed: a link in a .cmake file was not reported alone:", found)
            return 1
    return 0


# design rule (testable by construction): every Source module that has .cpp files keeps a Tests folder beside them, so its
# systems can run without a window or a device. Source/Test is the test-support library itself.
MODULES_WITHOUT_TESTS = ("Test",)


def modules_without_tests(root):
    missing = []
    for module in sorted((root / "Source").iterdir()):
        if not module.is_dir() or module.name in MODULES_WITHOUT_TESTS:
            continue
        if any(module.glob("*.cpp")) and not (module / "Tests").is_dir():
            missing.append(module.name)
    return missing


def main():
    layers = load_layers(ROOT)
    failures = selftest(layers) if "--selftest" in sys.argv else 0
    problems = check_tree(ROOT, layers, load_unlayered(ROOT))
    for problem in problems:
        print("layer violation:", problem)
    untested = modules_without_tests(ROOT)
    for module in untested:
        print(f"no tests: Source/{module} has .cpp files but no Tests folder")
    problems = problems + untested
    if not problems and not failures:
        print(f"layers ok: {len(layers)} targets")
    return 1 if failures or problems else 0


if __name__ == "__main__":
    sys.exit(main())
