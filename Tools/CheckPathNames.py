# Tools/CheckPathNames.py
# Every folder and file name of ours is PascalCase, and every path written in a text file spells it that way.
"""Usage:
  python -I Tools/CheckPathNames.py              checks the tracked files; exit 1 with one line per problem
  python -I Tools/CheckPathNames.py --full       the same, and a tracked file that is not on disk (a sparse work tree) is a problem too
  python -I Tools/CheckPathNames.py --selftest   checks the rules on a synthetic tree

Kept in their native spelling: folders that start with a dot, the names a tool or a linker looks up exactly (NATIVE_NAMES), the
bundled libraries under ThirdParty and the patches for them.

Two rules: (1) each part of a tracked path starts with a capital and joins no lower-case word with `-` or `_`; (2) a path
written in a text file that names a tracked file or folder uses its spelling (a case-sensitive file system finds nothing
otherwise), and a folder below Build/ starts with a capital (Tools/Toolchains.py, PRESET_FOLDERS).
Rule 2 also covers: a bare file name (`Courtyard.exr`), the folders our tools write (`Build`, `Out`, `Tools/Bin`, `Build/<Folder>/Bin`,
also in a Python join), the relative imports of TypeScript and JavaScript files, and the compiled files a TypeScript project names
(`Out/Source/Extension.js` is built from `Source/Extension.ts`). Rule 3: the name of a tracked file on disk is spelled as in git
(a case-insensitive disk keeps the old case of a renamed file until it is checked out again).
A line that holds `path-names: ignore` is skipped: it quotes a path of another repository or an old name shown as history.
Without all files on disk (a sparse work tree) the text of the missing files is not checked; the run says how many, and --full fails.
"""

import os
import posixpath
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

NATIVE_NAMES = frozenset(
    (
        "package.json",
        "package-lock.json",
        "tsconfig.json",
        "c_cpp_properties.json",
        "pyproject.toml",
        "compile_flags.txt",
        "commit-msg",
        "pre-commit",
        "libmincore.a",
        "libmincore.dll.a",
        "mincore.lib",
        "basisu_miniz.h",
    )
)
ALLOWED_STEMS = frozenset(("Gcc_x86_64-pc-windows",))  # a target triple
NATIVE_BUILD_NAMES = frozenset(("vcvars64.bat",))  # VC\Auxiliary\Build\vcvars64.bat is the path of Visual Studio

# Folders beside the program and inside the phone packages, as the running program names them.
RUNTIME_FOLDERS = ("Examples/", "Fonts/", "Models/", "Shaders/", "Tours/")

URL = re.compile(r"https?://[^\s)\]\"'`<>]+")
WRITTEN_PATH = re.compile(r"[A-Za-z0-9_.\-]+(?:(?:\\\\|[/\\])[A-Za-z0-9_.\-]+)+")
BUILD_FOLDER = re.compile(r"\bBuild(?:\\\\|[/\\])([a-z][A-Za-z0-9_.\-]*)")
BUILD_JOINED = re.compile(r"\"Build\" / f?\"([a-z][A-Za-z0-9_.\-]*)")

IGNORE_MARKER = "path-names: ignore"  # on a line: its paths are quoted (another repository, an old name shown as history)
GENERATED_ROOTS = {
    "build": "Build",
    "out": "Out",
    "dist": "Dist",
}  # folders our tools write; lower case at the start of a written path is wrong
NATIVE_PATH_TAILS = ("build/cmake/",)  # a folder of an SDK (the Android NDK and the OpenHarmony SDK keep build/cmake)
# What our tools write below those folders: the first part after build/ is a preset (Tools/Toolchains.py), after out/ the compiled
# TypeScript. Anything else (build/install, build/outputs of Gradle, `out/inout` in prose) is not ours.
GENERATED_CHILDREN = {
    "build": ("msvc", "clang", "window", "zig", "gcc", "linux", "android", "ohos", "native"),
    "out": ("source", "tests"),
    "dist": ("prismlab", "codeformat", "sha256sums"),
}
SOURCE_EXTENSIONS = (".c", ".cc", ".cpp", ".h", ".hpp", ".inl", ".ts", ".tsx", ".js", ".py", ".java", ".kt")  # a single \ is an escape
STANDARD_HEADERS = frozenset(
    (
        "assert.h",
        "complex.h",
        "ctype.h",
        "errno.h",
        "fenv.h",
        "float.h",
        "inttypes.h",
        "limits.h",
        "locale.h",
        "math.h",
        "setjmp.h",
        "signal.h",
        "stdalign.h",
        "stdarg.h",
        "stdatomic.h",
        "stdbool.h",
        "stddef.h",
        "stdint.h",
        "stdio.h",
        "stdlib.h",
        "string.h",
        "threads.h",
        "time.h",
        "uchar.h",
        "wchar.h",
        "wctype.h",
        "pthread.h",
        "unistd.h",
        "windows.h",
    )
)  # headers of the system: a comment that names one is not naming a file of ours
QUOTES_AROUND = ("\"'`<(", "\"'`>)")
PATH_START_CHARACTERS = " \t\"'`(=,:[<"  # what may stand in front of a written path that starts at one of GENERATED_ROOTS
BUILD_BIN = re.compile(r"\bBuild/[A-Za-z0-9_.\-]+/(bin)\b")  # CMake writes Build/<Folder>/Bin/<Config>
PYTHON_BUILD_BIN = re.compile(r"[A-Za-z_]*[bB]uild[A-Za-z_]*(?:\([^()]*\))?\s*/\s*\"(bin)\"")  # build_folder(preset) / "bin"
BARE_NAME = re.compile(r"(?<![A-Za-z0-9_.\-/\\])[A-Za-z0-9_][A-Za-z0-9_.\-]*\.[A-Za-z][A-Za-z0-9]{0,7}(?![A-Za-z0-9_\-/\\])")
IMPORT_SPECIFIER = re.compile(r"(?:\bfrom\s*|\brequire\(\s*|\bimport\(\s*)['\"](\.[^'\"]*)['\"]")
INCLUDE_ROOTS = ("Source", "Tools")  # the folders a quoted #include is also looked up in
IMPORT_SUFFIXES = ("", ".ts", ".tsx", ".js", ".json", "/index.ts", "/index.js")
COMPILED_OUTPUT = re.compile(r"\bOut/([A-Za-z0-9_./\-]+)\.js\b")  # tsc writes Out/<path of the source>.js


def is_bundled(path):
    """A file of a library under ThirdParty, or a patch for one: its name is the library's."""
    parts = path.split("/")
    if parts[0] != "ThirdParty" or len(parts) < 3:
        return False
    return parts[1] != "Patches" or len(parts) > 3


def name_problem(name):
    """Why one part of a path is not PascalCase, or an empty string."""
    if name.startswith(".") or name in NATIVE_NAMES:
        return ""
    stem = re.sub(r"^\d+[-_]", "", name.partition(".")[0])
    if stem in ALLOWED_STEMS:
        return ""
    return f"`{name}` is not PascalCase" if stem[:1].islower() or re.search(r"[-_][a-z]", stem) else ""


def tracked_name_problems(paths):
    problems = {}
    for path in paths:
        if path.startswith(".") or is_bundled(path):
            continue
        parts = path.split("/")
        if parts[:2] == ["ThirdParty", "Patches"]:
            parts = parts[:2]  # the folders in it are named as the libraries are
        elif parts[0] == "ThirdParty" and len(parts) == 2 and "." not in parts[1]:
            parts = parts[:1]  # a submodule is named as its library is
        for index, part in enumerate(parts):
            problem = name_problem(part)
            if problem:
                problems.setdefault("/".join(parts[: index + 1]), problem)
    return [f"{path}: {problem}" for path, problem in problems.items()]


def spellings_of(paths):
    """Lower-cased path of every tracked file and folder -> its spelling."""
    spellings = {}
    for path in paths:
        parts = path.split("/")
        for length in range(1, len(parts) + 1):
            name = "/".join(parts[:length])
            spellings[name.lower()] = name
    return spellings


def base_names_of(paths):
    """Lower-cased file name -> the set of its spellings, over the tracked files that are ours (not the bundled libraries)."""
    names = {}
    for path in paths:
        if not is_bundled(path) and not path.startswith("ThirdParty/"):
            name = posixpath.basename(path)
            names.setdefault(name.lower(), set()).add(name)
    return names


def typescript_projects(paths):
    """The folders that hold a tracked tsconfig.json; tsc writes their compiled files below <folder>/Out."""
    return sorted(posixpath.dirname(path) for path in paths if posixpath.basename(path) == "tsconfig.json")


def generated_folder_problems(path, number, line):
    """Our output folders written in the wrong case: build/..., out/..., Tools/bin, Build/<Folder>/bin, `build_folder(x) / "bin"`."""
    problems = []
    for match in WRITTEN_PATH.finditer(line):
        raw = match.group(0)
        parts = re.sub(r"\\\\|\\", "/", raw).split("/")
        if "\\" in raw and "\\\\" not in raw and "/" not in raw and path.endswith(SOURCE_EXTENSIONS):
            continue  # `build\nthen` in a C string is a word and an escape, not a folder
        before = line[match.start() - 1] if match.start() > 0 else " "
        written = "/".join(parts)
        wanted = GENERATED_ROOTS.get(parts[0])
        children = GENERATED_CHILDREN.get(parts[0], ())
        is_ours = len(parts) > 1 and parts[1].lower().startswith(children)
        if wanted and is_ours and before in PATH_START_CHARACTERS and not written.startswith(NATIVE_PATH_TAILS):
            problems.append(f"{path}:{number}: `{written}`: the folder is `{wanted}`")
        if parts[0] == "Tools" and len(parts) > 1 and parts[1] == "bin":
            problems.append(f"{path}:{number}: `{written}`: the folder is `Tools/Bin`")
    for pattern in (BUILD_BIN, PYTHON_BUILD_BIN):
        for match in pattern.finditer(line):
            problems.append(f"{path}:{number}: `{match.group(0)}`: the folder CMake writes is `Bin`")
    return problems


def is_quoted(line, match):
    """True when the match stands directly between quotes, backticks, <> or ()."""
    before = line[match.start() - 1] if match.start() > 0 else " "
    after = line[match.end()] if match.end() < len(line) else " "
    return before in QUOTES_AROUND[0] and after in QUOTES_AROUND[1]


def bare_name_problems(path, number, line, base_names):
    """A file name without a folder (`courtyard.exr`) whose only tracked spelling has another case."""
    problems = []
    if re.match(r"\s*#\s*include\s*<", line):
        return problems  # <assert.h>: a header of the system
    for match in BARE_NAME.finditer(line):
        token = match.group(0).rstrip(".")
        if token in STANDARD_HEADERS:
            continue
        if len(token.rsplit(".", 1)[-1]) == 1 and not is_quoted(line, match):
            continue  # `color.h` and `device.w` in code are member accesses; a header is named in quotes, backticks or <>
        spelled = base_names.get(token.lower())
        if spelled and token not in spelled:
            problems.append(f"{path}:{number}: `{token}` is spelled `{sorted(spelled)[0]}`")
    return problems


def import_problems(path, text, spellings):
    """The relative imports of a TypeScript or JavaScript file: each names a tracked file with exactly this spelling."""
    problems = []
    if not path.endswith((".ts", ".tsx", ".js")):
        return problems
    for number, line in enumerate(text.splitlines(), 1):
        if IGNORE_MARKER in line:
            continue
        for match in IMPORT_SPECIFIER.finditer(line):
            wanted = posixpath.normpath(posixpath.join(posixpath.dirname(path), match.group(1)))
            found = [spellings.get((wanted + suffix).lower()) for suffix in IMPORT_SUFFIXES]
            if any(spelled == wanted + suffix for spelled, suffix in zip(found, IMPORT_SUFFIXES)):
                continue
            real = next((spelled for spelled in found if spelled), None)
            if real:
                problems.append(f"{path}:{number}: the import `{match.group(1)}` is the file `{real}`")
    return problems


def compiled_output_problems(path, text, spellings, projects):
    """`Out/Source/Extension.js` in a TypeScript project names the source `Source/Extension.ts` with exactly this spelling."""
    project = next((folder for folder in projects if path.startswith(folder + "/")), None)
    problems = []
    if project is None:
        return problems
    for number, line in enumerate(text.splitlines(), 1):
        if IGNORE_MARKER in line:
            continue
        for match in COMPILED_OUTPUT.finditer(line.replace("\\", "/")):
            stem = f"{project}/{match.group(1)}"
            sources = [spellings.get((stem + extension).lower()) for extension in (".ts", ".tsx", ".js")]
            if stem + ".ts" in sources or stem + ".tsx" in sources or stem + ".js" in sources:
                continue
            real = next((spelled for spelled in sources if spelled), None)
            if real:
                problems.append(f"{path}:{number}: `Out/{match.group(1)}.js` is built from `{real}`")
    return problems


def disk_spelling_problems(paths, root=ROOT, listdir=os.listdir):
    """A tracked path whose folder on disk holds the same name in another case (a case-insensitive disk keeps the old case)."""
    problems = {}
    listings = {}
    for path in paths:
        if path.startswith(".") or path.startswith("ThirdParty/") or is_bundled(path):
            continue
        folder = str(root)
        for index, part in enumerate(path.split("/")):
            if folder not in listings:
                try:
                    listings[folder] = listdir(folder)
                except OSError:
                    listings[folder] = None  # not on disk: a sparse work tree
            names = listings[folder]
            if names is None:
                break
            if part not in names:
                other = next((name for name in names if name.lower() == part.lower()), None)
                if other:
                    where = "/".join(path.split("/")[: index + 1])
                    problems.setdefault(
                        where,
                        f"{where}: the name on disk is `{other}`, git has `{part}` (rename the folder on disk; Out, build and other ignored folders: delete them and build again)",
                    )
                break
            folder = os.path.join(folder, part)
    return list(problems.values())


def case_collision_problems(paths):
    """Two tracked paths that differ only in case: a case-insensitive disk (Windows, macOS) cannot hold both."""
    seen = {}
    for path in paths:
        seen.setdefault(path.lower(), []).append(path)
    return [f"{names[0]}: also tracked as `{names[1]}` (the paths differ only in case)" for names in seen.values() if len(names) > 1]


def written_path_problems(path, text, spellings, base_names=None, projects=()):
    problems = []
    folder = posixpath.dirname(path)
    if base_names is not None:
        problems += import_problems(path, text, spellings)
        problems += compiled_output_problems(path, text, spellings, projects)
    for number, line in enumerate(text.splitlines(), 1):
        if IGNORE_MARKER in line:
            continue
        line = URL.sub("", line)
        problems += generated_folder_problems(path, number, line)
        if base_names is not None:
            problems += bare_name_problems(path, number, line, base_names)
        for match in WRITTEN_PATH.finditer(line):
            written = re.sub(r"\\\\|\\", "/", match.group(0)).rstrip(".")
            if written.startswith(RUNTIME_FOLDERS):
                continue
            candidates = [posixpath.normpath(written), posixpath.normpath(posixpath.join(folder, written))]
            if re.match(r"\s*#\s*include\s*\"", line):
                candidates += [posixpath.normpath(posixpath.join(root, written)) for root in INCLUDE_ROOTS]  # -I Source, -I Tools
            for candidate in candidates:
                spelled = spellings.get(candidate.lower())
                if spelled is None:
                    continue
                if spelled != candidate:
                    problems.append(f"{path}:{number}: `{written}` is spelled `{spelled}`")
                break
        for pattern in (BUILD_FOLDER, BUILD_JOINED):
            for match in pattern.finditer(line):
                name = match.group(1).rstrip(".")
                if name not in NATIVE_BUILD_NAMES:
                    problems.append(f"{path}:{number}: `{name}` below Build/ is not PascalCase")
    return problems


def tracked_files():
    listed = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, capture_output=True, check=True, timeout=120).stdout
    return [name for name in listed.decode("utf-8").split("\0") if name]


def check(is_full=False):
    paths = tracked_files()
    spellings = spellings_of(paths)
    base_names = base_names_of(paths)
    projects = typescript_projects(paths)
    problems = tracked_name_problems(paths) + disk_spelling_problems(paths) + case_collision_problems(paths)
    not_on_disk = []
    for path in paths:
        source = ROOT / path
        if is_bundled(path) or path.endswith((".patch", "package-lock.json")) or path == "Tools/CheckPathNames.py":
            continue
        if not source.is_file():
            if not source.is_dir() and not path.startswith("ThirdParty/"):  # a folder is a submodule
                not_on_disk.append(path)
            continue
        data = source.read_bytes()
        if b"\0" in data[:65536]:
            continue
        problems += written_path_problems(path, data.decode("utf-8", errors="replace"), spellings, base_names, projects)
    if not_on_disk:
        note = f"{len(not_on_disk)} tracked files are not on disk (a sparse work tree), so their text was not checked"
        if is_full:
            problems.append(f"{not_on_disk[0]}: {note}")
        else:
            print(f"path names: note: {note}; --full makes that a problem")
    for problem in problems:
        print(problem)
    print(f"path names: {len(problems)} problems")
    return 1 if problems else 0


def selftest_generated_names(check_equal):
    """The folders our tools write, a bare file name, and the marker that skips a quoted line."""
    tracked = ["Tools/Check.py", "Assets/Courtyard.exr", "Source/Editor/Tours/AllFeatures.tour.json", "Source/App/EngineContext.h"]
    tracked += ["Source/Core/Color.h", "Source/Core/Assert.h", "Source/Render/Device.h"]
    spellings = spellings_of(tracked)
    names = base_names_of([*tracked, "ThirdParty/x/Readme.txt"])

    def problems(text):
        return written_path_problems("Docs/A.md", text, spellings, names, ())

    check_equal("a bare name in another case is reported", len(problems('load("courtyard.exr"); see allfeatures.tour.json')), 2)
    check_equal("a system include and a C escape pass", problems('#include <check.py>\nstd::printf("not in this build\\n");'), [])
    check_equal("a bare name in its spelling passes", problems("Courtyard.exr and Check.py, even readme.txt and main.cpp"), [])
    check_equal("lower-case build and out folders are reported", len(problems("run build/msvc/x.exe and `out/Source/a.js`")), 2)
    check_equal(
        "an SDK's build/cmake, a path inside another folder and a bare word pass",
        problems("(`build/cmake/a.cmake`, app/build/outputs, $env{X}/build/cmake/b.cmake) build/"),
        [],
    )
    check_equal(
        "Tools/bin is reported, Tools/Bin passes",
        [len(problems("copy Tools/bin/codeformat")), len(problems("copy Tools/Bin/CodeFormat"))],
        [1, 0],
    )
    check_equal("Build/<Folder>/bin is reported", len(problems("Build/Window/bin/Debug/x.exe")), 1)
    check_equal("Build/<Folder>/Bin passes", problems("Build/Window/Bin/Debug/x.exe"), [])
    check_equal(
        "a Python join with build ... / bin is reported",
        len(problems('call([build / "bin" / configuration, build_folder(preset) / "bin"])')),
        2,
    )
    check_equal("a Python join with an SDK folder passes", problems('java = Path(home) / "bin" / "java"'), [])
    check_equal(
        "member access and a system header in a comment pass", problems("a = color.w * color.h; // device.h hash.h graph.h, assert.h"), []
    )
    check_equal(
        "a header in quotes, backticks or an include is reported", len(problems('see `color.h`, "device.h" and #include "color.h"')), 3
    )
    check_equal("the folders of other tools pass", problems("build/install, Gradle's build/outputs and `out/inout` in prose"), [])
    check_equal(
        "a C string with build and an escape passes",
        written_path_problems("Source/A.cpp", 'puts("a build\\nthen");', spellings, names, ()),
        [],
    )
    check_equal("a quoted include is also looked up below Source", len(problems('#include "app/enginecontext.h"')), 1)
    check_equal("a quoted include in its spelling passes", problems('#include "App/EngineContext.h"'), [])
    check_equal("a quoted line is skipped", problems("upstream keeps docs/testing.md and build/x.exe  # path-names: ignore"), [])


def selftest_other_files(check_equal):
    """Imports, the compiled files of a TypeScript project, the spelling on disk and the names of files."""
    spellings = spellings_of(
        ["Tools/E/Source/Resolver.ts", "Tools/E/Source/Format.ts", "Tools/E/Tests/Unit/A.test.ts", "Tools/E/tsconfig.json"]
    )
    projects = typescript_projects(["Tools/E/tsconfig.json", "Docs/A.md"])
    check_equal("a TypeScript project is a tracked tsconfig.json", projects, ["Tools/E"])
    test = "Tools/E/Tests/Unit/A.test.ts"
    check_equal("an import in its spelling passes", import_problems(test, "import { a } from '../../Source/Resolver';", spellings), [])
    check_equal(
        "an import in another case is reported", len(import_problems(test, "import { a } from '../../Source/resolver';", spellings)), 1
    )
    check_equal(
        "a require in another case is reported", len(import_problems(test, "const f = require('../../Source/format');", spellings)), 1
    )
    check_equal(
        "a package import and a missing file are not judged",
        import_problems(test, "import x from 'node:fs'; import y from './Missing';", spellings),
        [],
    )
    check_equal(
        "the marker skips an import",
        import_problems(test, "import { a } from '../../Source/resolver'; // path-names: ignore", spellings),
        [],
    )
    manifest = "Tools/E/package.json"
    check_equal(
        "the compiled file of an existing source passes",
        compiled_output_problems(manifest, '"main": "./Out/Source/Resolver.js"', spellings, projects),
        [],
    )
    check_equal(
        "the compiled file named in another case is reported",
        len(compiled_output_problems(manifest, '"main": "./Out/Source/resolver.js"', spellings, projects)),
        1,
    )
    check_equal(
        "a glob and a file outside a project are not judged",
        compiled_output_problems(manifest, "node --test Out/Tests/Unit/*.test.js", spellings, projects)
        + compiled_output_problems("Docs/A.md", "Out/Source/resolver.js", spellings, projects),
        [],
    )
    marked = '"main": "./Out/Source/resolver.js" // path-names: ignore'
    check_equal("the marker skips a compiled file name", compiled_output_problems(manifest, marked, spellings, projects), [])
    check_equal("two paths that differ only in case are reported", len(case_collision_problems(["Docs/A.md", "docs/a.md", "Docs/B.md"])), 1)
    listing = {"/r": ["Tools", "build"], "/r/Tools": ["Bin", "check.py"]}

    def listdir(folder):
        folder = folder.replace("\\", "/")
        if folder in listing:
            return listing[folder]
        raise OSError(folder)

    check_equal("a tracked name that is lower case on disk is reported", len(disk_spelling_problems(["Tools/Check.py"], "/r", listdir)), 1)
    check_equal(
        "the right case and a folder missing on disk pass",
        disk_spelling_problems(["Tools/Bin", "Docs/A.md", "Tools/check.py"], "/r", listdir),
        [],
    )
    check_equal(
        "names: a capital after an underscore passes",
        tracked_name_problems(["Tools/PrismLab_Editor.cpp", "Samples/PbrMaterial.prismdoc"]),
        [],
    )
    check_equal(
        "names: a lower-case first letter is reported",
        len(tracked_name_problems(["Tools/iOSHelper.cpp", "Samples/pbrMaterial.prismdoc"])),
        2,
    )


def selftest():
    failures = []

    def check_equal(label, actual, wanted):
        if actual != wanted:
            failures.append(f"{label}: got {actual!r}, wanted {wanted!r}")

    good = ["Tools/Check.py", ".github/workflows/ci.yml", "ThirdParty/sdl", "ThirdParty/Patches/stb/0001-a-fix.patch"]
    check_equal("native and bundled names pass", tracked_name_problems([*good, "ThirdParty/libktx/lib/a_b.c"]), [])
    bad = ["tools/Check.py", "Docs/read-me.md", "Docs/01-some_page.md", "ThirdParty/my_config.h"]
    check_equal("lower case and joined words are reported", len(tracked_name_problems(bad)), 4)
    spellings = spellings_of(["Tools/Check.py", "Docs/Testing.md"])
    check_equal("a right path passes", written_path_problems("Docs/A.md", "run Tools/Check.py, see Testing.md", spellings), [])
    wrong = "run tools/check.py, see [this](../Docs/testing.md) and https://example.org/tools/check.py"
    check_equal("a wrong spelling is reported once each", len(written_path_problems("Docs/A.md", wrong, spellings)), 2)
    built = 'Build/msvc Build\\\\window ROOT / "Build" / "trace" VC\\Auxiliary\\Build\\vcvars64.bat Build/<PresetFolder>'
    check_equal("lower-case build folders are reported", len(written_path_problems("A.md", built, spellings)), 3)
    selftest_generated_names(check_equal)
    selftest_other_files(check_equal)
    for failure in failures:
        print(f"path names selftest: {failure}")
    print(f"path names selftest: {'FAILED' if failures else 'ok'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv[1:] else check("--full" in sys.argv[1:]))
