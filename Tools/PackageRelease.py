# Tools/PackageRelease.py
# Builds the Release programs and packs them into the archives a user downloads (Docs/TESTING.md), then proves they run from a clean folder.
"""Usage:
  python -IB Tools/PackageRelease.py --out Dist --smoke-test
  python -IB Tools/PackageRelease.py --out Dist --skip-build        pack what is already built (Release)
  python -IB Tools/PackageRelease.py --out Dist --tools-only        only the tools archive
  python -IB Tools/PackageRelease.py --selftest                     checks the helpers below; builds and packs nothing

Options:
  --skip-build
      Packs the existing Release outputs and fails when one is missing.

  --sums-name
      Names the SHA256SUMS.txt file. Use it when two machines upload to one release.

  --smoke-test
      Tries the packed archives (see "Smoke test").

Windows x64 writes:
  <out>/PrismLabTools-Win-x64.zip
      PrismLabLint.exe, CodeFormat.exe, Metagen.exe, clang-format.exe, the C++ runtime DLLs, the VS Code extension,
      README.txt, LICENSE.txt, THIRD_PARTY_NOTICES.md, licences/, GettingStarted.md

  <out>/PrismLabEditor-Win-x64.zip
      All of that, and PrismLabEditor.exe, PrismLabCLI.exe, dxcompiler.dll and dxil.dll (from the build or the SDKs),
      Fonts/, Tours/, Shaders/, Assets/, Examples/, Samples/*.prismdoc, GettingStarted.md,
      README.txt, LICENSE.txt, THIRD_PARTY_NOTICES.md, licences/

  <out>/PrismLab-CodeFormat-<version>.vsix
      The VS Code extension.

Linux x64 writes:
  <out>/PrismLabTools-Linux-x64.tar.gz
      The same three tools and files.

  <out>/PrismLabEditor-Linux-x64.tar.gz
      All of that, and PrismLabEditor, PrismLabCLI and the folders and samples of the Windows archive.
      It holds no shader compiler: the editor compiles live materials with the glslang that is built in.
      The .dxil shaders stay out, because only Direct3D 12 reads them.
      It is built on the system that it is for: Ubuntu 24.04 (Docs/BUILDING.md lists the packages, PRISMLAB_DXC names DXC).

Both write:
  <out>/SHA256SUMS.txt

Licences:
  Every archive carries the repository's LICENSE and Docs/THIRD_PARTY_NOTICES.md.
  Below licences/ it carries the licence text of every bundled library (LICENCE_TEXTS).
      Most licences ask for their text beside a binary.
  Packing fails when one of them is missing.

Runtime files:
  The Linux editor may need only the libraries of LINUX_SYSTEM_LIBRARIES, which every system has.
      SDL opens X11, Wayland, Vulkan and the sound libraries itself, when they are there.
      Packing fails when the program needs another one.

  The C++ runtime of Visual Studio (msvcp140.dll, vcruntime140.dll, ...) is packed beside the Windows programs that import it.
      A new PC does not have it.
      Packing fails when Visual Studio lacks one of these files, or clang-format.

  dxil.dll (the DXIL signer) is packed beside the editor, so a machine without a Windows SDK still signs live DXIL.

Builds:
  The builds are the repository's own, all Release and incremental (a second run builds nothing):
      - Tools/Lint, Tools/CodeFormat/Formatter and Tools/Metagen from their folders, with tests off.
      - The editor: the msvc-release preset of the root on Windows, Build/LinuxRelease with GCC on Linux.

  On Windows they run through Tools/Toolchains.py, which finds Visual Studio.
  A tool is packed only when it was built from the sources of this checkout:
      its --source-hash must be the hash of Tools/ToolSources.py.

Smoke test:
  Unpacks every archive into a new folder below the system temp folder, outside the repository.
  Runs the programs from there with a PATH of the Windows folders only.
      So a DLL found through the developer PATH, a build folder or the repository cannot hide a missing file.
      System32 of this PC can hide one, so the import tables are read as well (Tools/CheckBinaries.py --rule dlls).

  The programs:
      - PrismLabLint --version, CodeFormat --help, Metagen --help.
      - Each of the three with --source-hash (as above).
      - PrismLabEditor --smoke --scene material. The packaged editor has no --selftest: ENGINE_EDITOR_SELFTEST=OFF.
      CodeFormat has no --version; --help is its cheapest run that proves the program starts.

  Samples:
      Every packed sample is opened: PrismLabEditor --smoke --document Samples/<name>.
      Each must exit 0 or 77 and print no line that starts with [WARN] or [ERROR].
      77 is no graphics adapter: counted as skipped, "samples: N opened, M skipped".

      At least MINIMUM_SAMPLE_COUNT samples must exist, and with none skipped all must open.
      When all are skipped the last line says that no sample was opened.

      Samples/ holds only .prismdoc files. Another file stops the packing.
      --save-document leaves X.prismdoc.undo and .bak, which are such files.

  Also checked:
      Each archive must carry a non-empty GettingStarted.md.
      The Windows editor archive is checked together with its .vsix.

Exit code:
  - 0: packed, and the smoke test passed.
  - 1: a step failed.
  - 2: bad usage.
"""

import argparse
import gzip
import hashlib
import io
import json
import os
import posixpath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I leaves the script's folder out
import CheckBinaries  # noqa: E402
import ToolCommon as tool_common  # noqa: E402
import Toolchains  # noqa: E402
import ToolSources  # noqa: E402

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

IS_WINDOWS = os.name == "nt"
EXE = ".exe" if IS_WINDOWS else ""
PLATFORM = "win-x64" if IS_WINDOWS else "linux-x64"
ARCHIVE_PLATFORM = "Win-x64" if IS_WINDOWS else "Linux-x64"  # as it stands in the archive names
BUILD_TIMEOUT_SECONDS = 3 * 60 * 60  # a cold editor build
COMPILER_CHECK_TIMEOUT_SECONDS = 180  # Tools/CompileShaders.py compiles one small shader
MISSING_DLL_EXIT_CODE = 0xC0000135  # STATUS_DLL_NOT_FOUND as Windows reports it
SMOKE_TIMEOUT_SECONDS = 120  # the headless smoke run
RUNTIME_DLL_SUFFIX = ".dll"
GPU_SKIP_EXIT_CODE = 77  # CTest's convention in this repository: no GPU or shaders here, not a failure (but not for a sample)
# The shader compiler and the signer of its Direct3D 12 output, from the build folder or the SDKs; packing stops without them.
SHADER_DLLS = ("dxcompiler.dll", "dxil.dll")
CLANG_FORMAT = "clang-format.exe"  # CodeFormat and the VS Code extension run it
CLANG_FORMAT_VERSION = "19."  # the version that .clang-format is written for; another one formats differently
# Licence files every archive carries: (name in the archive, path below the root).
NOTICE_FILES = (("LICENSE.txt", "LICENSE"), ("THIRD_PARTY_NOTICES.md", "Docs/THIRD_PARTY_NOTICES.md"))
# Licence texts of the bundled libraries and of the code that some of them carry, paths below ThirdParty/; packed as
# licences/<the same path>.
LICENCE_FOLDER = "licences"

LICENCE_TEXTS = (
    "astcenc/LICENSE.txt",
    "bc7enc_rdo/LICENSE",
    "cgltf/LICENSE",
    "clang-format/LICENSE.TXT",
    "dxc/LICENSE-MS.txt",
    "dxc/LICENSE.TXT",
    "fonts/OFL.txt",
    "freetype/FTL.TXT",
    "freetype/LICENSE.TXT",
    "glslang/LICENSE.txt",
    "imgui/LICENSE.txt",
    "libktx/Apache-2.0.txt",
    "libktx/LICENSE.dfdutils.adoc",
    "libktx/LICENSE.md",
    "materialx/LICENSE",
    "materialx/THIRD-PARTY.md",
    "meshoptimizer/LICENSE.md",
    "mikktspace/LICENSE.txt",
    "mimalloc/LICENSE",
    "miniz/LICENSE.txt",
    "msdfgen/LICENSE.txt",
    "offset_allocator/LICENSE",
    "renderdoc/LICENSE.txt",
    "sdl/LICENSE.txt",
    "sdl/src/hidapi/LICENSE-orig.txt",
    "sdl/src/video/yuv2rgb/LICENSE",
    "stb/LICENSE",
    "stb_truetype/LICENSE.txt",
    "tinyexr/LICENSE.txt",
    "tracy/LICENSE",
    "tracy/LICENSE-bundled-code.txt",
    "tracy/public/libbacktrace/LICENSE",
    "vma/LICENSE.txt",
    "volk/LICENSE.md",
    "vulkan/LICENSE.md",
    "xxhash/LICENSE",
    "zstd/LICENSE",
)

# Folders of ThirdParty/ that reach no archive: our own patch files, and the test framework (shipped programs are built without tests).
FOLDERS_NOT_SHIPPED = ("doctest", "Patches")
FOLDERS_BESIDE_PROGRAM = ("Fonts", "Shaders", "Tours")  # what the build puts beside the editor, spelled as the program opens them

# Run order of the smoke test: (archive key, program, arguments).
TOOL_RUNS = (
    ("PrismLabLint" + EXE, ["--version"]),
    ("CodeFormat" + EXE, ["--help"]),
    ("Metagen" + EXE, ["--help"]),
    *(((CLANG_FORMAT, ["--version"]),) if IS_WINDOWS else ()),
)

SMOKE_RUNS = (
    *(("tools", program, arguments) for program, arguments in TOOL_RUNS),
    *(("editor", program, arguments) for program, arguments in TOOL_RUNS),
    ("editor", "PrismLabEditor" + EXE, ["--smoke", "--scene", "material"]),
)

TOOLS = (  # (folder below the root, Windows preset, program); Linux configures directly (the folders' presets differ: Formatter has no gcc one)
    ("Tools/Lint", "msvc", "PrismLabLint"),
    ("Tools/CodeFormat/Formatter", "msvc", "CodeFormat"),
    ("Tools/Metagen", "msvc", "Metagen"),
)

LINUX_BUILD_FOLDER = "Build/LinuxRelease"
# The options of the linux-gcc preset, as a Release build. GCC's own libraries are linked in, so that the program needs those of
# LINUX_SYSTEM_LIBRARIES only.
LINUX_EDITOR_OPTIONS = (
    "-DCMAKE_BUILD_TYPE=Release",
    "-DCMAKE_C_COMPILER=gcc",
    "-DCMAKE_CXX_COMPILER=g++",
    "-DCMAKE_EXE_LINKER_FLAGS=-static-libgcc -static-libstdc++",
    "-DSDL_X11_XTEST=OFF",
    "-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON",
    "-DPRISMLAB_REQUIRE_DXC=ON",
)
LINUX_EDITOR_TARGETS = ("PrismLabEditor", "PrismLabCLI", "PrismLabRender", "prismlab_render_shaders")
LINUX_SYSTEM_LIBRARIES = ("libc.so.6", "libm.so.6", "ld-linux-x86-64.so.2")
NEEDED_LIBRARY = re.compile(r"\(NEEDED\)[^\[]*\[([^\]]+)\]")  # a line of `readelf --dynamic`
DIRECT3D_SHADER_SUFFIX = ".dxil"
SHADER_BLOB_SUFFIXES = (".spv", ".dxil")  # compiled shaders the editor package must hold (raw HLSL alone is not enough)
# The shipped editor leaves out --selftest and the --demo scripts (Source/Editor/SelfTestDisabled.cpp).
EDITOR_OPTIONS = ("-DENGINE_EDITOR_SELFTEST=OFF",)
# What Tools/CompileShaders.py leaves beside the blobs for its own next run (the stamp names this machine's DXC and checkout).
# No program reads it, so it is not packed.
BOOKKEEPING_FILE_NAMES = ("compile_shaders.stamp", "compile_shaders.outputs")
BOOKKEEPING_SUFFIXES = (".part",)  # a blob that was being written

# A path of the build machine: a drive letter path (C:\x, C:/x, also C:\\x as JSON writes it), or one below /home/ or /Users/.
# A drive letter has no letter or digit before it (https://) and a name after the separators ("label:\n" in a string still
# counts). /home/ and /Users/ inside a URL or a relative path do not count; after file:// they do.
ABSOLUTE_PATH = re.compile(
    r"(?<![A-Za-z0-9])[A-Za-z]:[\\/]+(?=[\w$.~])[^\s\"'<>|]*"
    r"|(?:(?<![\w./~-])|(?<=file://))/(?:home|Users)/\w[^\s\"'<>|]*"
)

TOOL_OPTIONS = (
    "-DPRISMLINT_BUILD_TESTS=OFF",
    "-DCODEFORMAT_BUILD_TESTS=OFF",
    "-DMETAGEN_BUILD_TESTS=OFF",
    # A developer may have switched these on in the same build folder, and the source hash does not see it.
    "-DPRISMLINT_AVX2=OFF",
    "-DMETAGEN_PROFILE=OFF",
)

MINIMUM_SAMPLE_COUNT = 3
SAMPLE_SUFFIX = ".prismdoc"
SAMPLES_FOLDER = ROOT / "Samples"
GUIDE_NAME = "GettingStarted.md"
GUIDE_FILE = ROOT / "Docs" / GUIDE_NAME
GUIDE_ARCHIVE_KEYS = ("tools", "editor")  # the archives that carry the guide
# What the guide must not say (working notes) and must say (the extension install command with the file name).
GUIDE_FORBIDDEN_TEXTS = ("(Source:", "maintainer")
GUIDE_REQUIRED_TEXT = "PrismLab-CodeFormat-"
# The pages of Docs/ that travel in an archive. Their relative links work in the repository; the archive has no Docs/ folder and no
# sources, so the packed copy links to the same files on GitHub.
PACKED_PAGES = (GUIDE_FILE, ROOT / "Docs" / "THIRD_PARTY_NOTICES.md")
REPOSITORY_FILES_URL = "https://github.com/DarkRavenStar/PrismLab/blob/main"
RELATIVE_LINK = re.compile(r"(?<=\]\()(?!#|[a-z]+:)[^)\s]+")
# A log line of the editor that reports a problem: core::LogLevelName (Source/Core/Log.cpp) prints "[WARN] " and "[ERROR] "
# at the start of a line. A line such as "[INFO] no error here" is no problem.
LOG_PROBLEM_LINE = re.compile(r"^\[(?:WARN|ERROR)\]", re.MULTILINE)
EXTENSION_FOLDER = ROOT / "Tools" / "CodeFormat" / "VSCode"


class PackagingError(Exception):
    """A step failed; the message says which and why."""


def say(text):
    print(text, flush=True)


def under_msvc(command):
    """`command` run through Tools/Toolchains.py (Visual Studio found with vswhere) on Windows, as is elsewhere."""

    if IS_WINDOWS:
        return [sys.executable, "-IB", str(ROOT / "Tools" / "Toolchains.py"), "run", "msvc", "--", *command]

    return list(command)


def run(command, cwd, timeout=BUILD_TIMEOUT_SECONDS, env=None):
    """Run `command` in `cwd`, output streamed; raises PackagingError on a non-zero exit."""

    say("$ " + " ".join(str(part) for part in command) + "   (in " + str(cwd) + ")")

    try:
        completed = subprocess.run([str(part) for part in command], cwd=str(cwd), timeout=timeout, env=env)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise PackagingError(f"{command[0]}: {error}") from error

    if completed.returncode != 0:
        raise PackagingError(f"{' '.join(str(p) for p in command[:6])} exited {completed.returncode}")


def build_tool(folder, windows_preset):
    if IS_WINDOWS:
        run(under_msvc(["cmake", "--preset", windows_preset, *TOOL_OPTIONS]), ROOT / folder)
        run(under_msvc(["cmake", "--build", "--preset", windows_preset]), ROOT / folder)

        return

    build = ROOT / folder / LINUX_BUILD_FOLDER
    # Linked statically: a program built on this machine's glibc and libstdc++ would not start on an older system.
    options = ["-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_EXE_LINKER_FLAGS=-static", *TOOL_OPTIONS]
    run(["cmake", "-S", ROOT / folder, "-B", build, "-G", "Ninja", *options], ROOT / folder)
    run(["cmake", "--build", build], ROOT / folder)


def require_shader_compiler():
    """Raises PackagingError when Tools/CompileShaders.py finds no DXC that writes SPIR-V: the editor package needs the compiled
    shaders, and a build without them ends only after an hour, with nothing to pack."""

    command = [sys.executable, "-IB", str(ROOT / "Tools" / "CompileShaders.py"), "--check-dxc"]
    checked = subprocess.run(command, capture_output=True, text=True, timeout=COMPILER_CHECK_TIMEOUT_SECONDS)

    if checked.returncode != 0:
        raise PackagingError((checked.stdout + checked.stderr).strip())


def build_all(tools_only):
    if not tools_only:
        require_shader_compiler()

    for folder, windows_preset, _program in TOOLS:
        build_tool(folder, windows_preset)

    if not tools_only:
        if IS_WINDOWS:
            npm = shutil.which("npm")

            if not npm:
                raise PackagingError("npm not found on PATH; install Node.js and npm to package the VS Code extension")

            run([npm, "ci", "--ignore-scripts"], EXTENSION_FOLDER)
            run([npm, "run", "package"], EXTENSION_FOLDER)
        else:
            build = ROOT / LINUX_BUILD_FOLDER
            run(["cmake", "-S", ROOT, "-B", build, "-G", "Ninja", *LINUX_EDITOR_OPTIONS, *EDITOR_OPTIONS], ROOT)
            run(["cmake", "--build", build, "--target", *LINUX_EDITOR_TARGETS], ROOT)

            return

        try:
            run(under_msvc(["cmake", "--preset", "msvc", *EDITOR_OPTIONS]), ROOT)
            run(under_msvc(["cmake", "--build", "--preset", "msvc-release"]), ROOT)
        finally:
            # Build/MSVC is the developer tree too: turn the self-test on again, also after a failed or interrupted build (a
            # configure only, nothing is rebuilt here).
            run(under_msvc(["cmake", "--preset", "msvc", "-DENGINE_EDITOR_SELFTEST=ON"]), ROOT)


def is_debug_path(path):
    """True when a folder of `path` is named Debug (any case): a Debug build must never be packed."""

    return any(part.lower() == "debug" for part in Path(path).parts)


def tool_build_folder(folder, windows_preset, root=ROOT):
    """The one build tree of a tool that build_tool fills: Build/<PresetFolder> on Windows, LINUX_BUILD_FOLDER elsewhere. A stray tree of
    another compiler (Build/GCC, Build/ClangCL) beside it is never packed."""

    preset_folder = tool_common.load_tool("Toolchains").PRESET_FOLDERS[windows_preset]

    return root / folder / ("Build/" + preset_folder if IS_WINDOWS else LINUX_BUILD_FOLDER)


def program_in(folder, name):
    """The program `name` of `folder`; None without it. The name must have the case the folder lists: on a disk that ignores case,
    is_file() also takes codeformat.exe for CodeFormat.exe, and the archive would carry a name the build does not give."""

    names = [path.name for path in folder.iterdir()] if folder.is_dir() else []

    if name in names:
        return folder / name

    for other in names:
        if other.lower() == name.lower():
            raise PackagingError(
                f"{folder} holds {other}, not {name}: the names differ in case. Use one spelling in the build and in this script; "
                "when the file is left from an older build, delete it and build again"
            )

    return None


def refuse_other_sources(program, tool, run_program):
    """Raises PackagingError unless `program` says with --source-hash that it was built from the sources of this checkout."""

    expected = ToolSources.source_hash(tool)

    if expected == ToolSources.UNKNOWN_HASH:
        raise PackagingError(f"the sources of {tool} are not listed in {ToolSources.SOURCE_LIST} or not in this checkout")

    code, output = run_program([program, "--source-hash"], program.parent)
    found = output.strip()

    if code != 0 or found != expected:
        raise PackagingError(
            f"{program.name} was not built from the sources of this checkout, build it again (run without --skip-build)\n"
            f"  sources: {expected}\n  program: {found[-200:] or '(no output)'}   [exit {code}]"
        )


def find_tool(folder, program, windows_preset, root=ROOT):
    """The exact Release output of the build configured by build_tool."""

    name = program + EXE
    build = tool_build_folder(folder, windows_preset, root)
    found = program_in(build / "Release" if IS_WINDOWS else build, name)

    if not found:
        raise PackagingError(f"{name} not found: build {folder} (Release) or run without --skip-build")

    return found


def editor_bin_dir():
    """Folder of the Release editor build: Bin/Release of Build/MSVC on Windows, of LINUX_BUILD_FOLDER elsewhere
    (CMAKE_RUNTIME_OUTPUT_DIRECTORY of the root CMakeLists.txt)."""

    folder = ROOT / ("Build/MSVC" if IS_WINDOWS else LINUX_BUILD_FOLDER) / "Bin" / "Release"

    if is_debug_path(folder):
        raise PackagingError(f"{folder} is a Debug path")

    if not program_in(folder, "PrismLabEditor" + EXE):
        raise PackagingError(f"{folder / ('PrismLabEditor' + EXE)} not found: build the Release editor or run without --skip-build")

    return folder


def find_sdk_dll(name):
    """dxcompiler.dll / dxil.dll from the Vulkan SDK (VULKAN_SDK/Bin), else the newest Windows SDK; None when neither has it."""

    candidates = []
    vulkan = os.environ.get("VULKAN_SDK")

    if vulkan:
        candidates.append(Path(vulkan) / "Bin" / name)

    program_files = os.environ.get("ProgramFiles(x86)") or os.environ.get("ProgramFiles")

    if program_files:
        kits = Path(program_files) / "Windows Kits" / "10"

        if name == "dxil.dll":  # not open source: Microsoft lets others pass on the copy of this folder
            candidates.append(kits / "Redist" / "D3D" / "x64" / name)

        candidates += sorted((kits / "bin").glob("*/x64/" + name), reverse=True)

    return next((path for path in candidates if path.is_file()), None)


def find_packed_clang_format(run_program=None):
    """The clang-format.exe of Visual Studio; raises PackagingError when it is missing or not version 19. No other copy is taken: one on
    PATH can be a small launcher that works only on this machine."""

    install = Toolchains.find_visual_studio()
    path = install / "VC" / "Tools" / "Llvm" / "x64" / "bin" / CLANG_FORMAT if install else None

    if path is not None and path.is_file():
        code, output = (run_program or run_captured)([path, "--version"], path.parent)

        if code == 0 and f"clang-format version {CLANG_FORMAT_VERSION}" in output:
            return path

    raise PackagingError(f"no clang-format {CLANG_FORMAT_VERSION}x: add 'C++ Clang tools for Windows' in the Visual Studio Installer")


def cpp_runtime_folder(install):
    """The newest folder with the x64 C++ runtime in the Visual Studio `install` (VC/Redist/MSVC/<version>/x64/Microsoft.VC*.CRT), the
    files that Microsoft lets a program carry; None when there is none. A runtime serves every program of an older or equal compiler."""

    folders = (install / "VC" / "Redist" / "MSVC").glob("*/x64/Microsoft.VC*.CRT") if install else ()
    numbered = [(tuple(map(int, folder.parts[-3].split("."))), folder) for folder in folders if re.fullmatch(r"[\d.]+", folder.parts[-3])]

    return max(numbered)[1] if numbered else None


def add_cpp_runtime(entries, top, folder):
    """Add from `folder` every DLL of the C++ runtime that a program of `entries` directly below `top` imports, and what these import."""

    waiting = [path for name, path in entries.items() if name.count("/") == 1 and path.suffix.lower() in CheckBinaries.PROGRAM_SUFFIXES]

    while waiting:
        program = waiting.pop()

        try:
            names = CheckBinaries.imported_dlls(program.read_bytes())
        except ValueError as error:
            raise PackagingError(f"{program.name}: {error}") from error

        for name in names:
            if not CheckBinaries.CPP_RUNTIME.match(name) or has_entry(entries, f"{top}/{name}"):
                continue

            path = folder / name if folder else None

            if path is None or not path.is_file():
                raise PackagingError(f"{program.name} needs {name}, which is not in {folder or 'any Visual Studio'} (VC/Redist)")

            entries[f"{top}/{name}"] = path
            waiting.append(path)


def add_tree(entries, source_folder, archive_folder):
    """Add every file below source_folder as archive_folder/<relative path>, except the build's bookkeeping."""

    for path in sorted(source_folder.rglob("*")):
        is_bookkeeping = path.name in BOOKKEEPING_FILE_NAMES or path.suffix in BOOKKEEPING_SUFFIXES

        if path.is_file() and not is_bookkeeping:
            entries[(Path(archive_folder) / path.relative_to(source_folder)).as_posix()] = path


def refuse_old_folder_names(bin_dir):
    """Windows keeps the old letter case of a folder that already exists, so a build over an old tree fills shaders/ and not
    Shaders/; the archive would carry that name, and the program on a disk that knows the case would not find its files."""

    wanted = {name.lower(): name for name in FOLDERS_BESIDE_PROGRAM}

    for sub in sorted(p for p in bin_dir.iterdir() if p.is_dir()):
        expected = wanted.get(sub.name.lower(), sub.name)

        if sub.name != expected:
            raise PackagingError(f"{bin_dir} holds {sub.name}/, not {expected}/: it is left from an older build; delete it and build again")


TOOLS_README = """PrismLab tools {version} ({platform})
=================================

PrismLabLint{exe}   the repository lint rules (Tools/LintRules.toml)   PrismLabLint --help
CodeFormat{exe}      the C++/HLSL formatter (.codeformat)                CodeFormat --help
Metagen{exe}         reflection and table code generator                 Metagen --help

Run them from a PrismLab checkout (they read its .codeformat, LintRules.toml and sources), or point them at any folder.
Nothing is installed: the programs are standalone, put this folder on PATH if you like.
GettingStarted.md is the editor guide. Install the VS Code extension with
`code --install-extension PrismLab-CodeFormat-{extension_version}.vsix`; it needs `CodeFormat` and `clang-format` on PATH, or set
`codeformat.codeformatPath` and `codeformat.clangFormatPath` to their full paths.
LICENSE.txt is the licence of these programs; THIRD_PARTY_NOTICES.md lists the third-party code of PrismLab, licences/ holds its licence texts.
"""

TOOLS_README_LINUX = """Linux: x86-64. The programs are statically linked, so they need no particular glibc or libstdc++ version.
Check the download, beside the archive:  sha256sum -c {sums}
"""

TOOLS_README_WINDOWS = """clang-format.exe is in this folder, and in a release the extension too. The DLLs are the Microsoft Visual C++ runtime: keep them next to the programs.
Check the download with {sums}:  certutil -hashfile <archive> SHA256   (PowerShell: Get-FileHash <archive>)
"""

EDITOR_README = """PrismLab editor {version} (win-x64)

PrismLabEditor.exe   the node-graph material editor (SDL3 + ImGui)   double-click, or: PrismLabEditor.exe --help
PrismLabCLI.exe      the command line tool (headless)                PrismLabCLI.exe --version
PrismLabLint.exe CodeFormat.exe Metagen.exe    programs for developers of PrismLab: lint, formatter, code generator (each has --help)
clang-format.exe     used by CodeFormat.exe and the VS Code extension
Assets/ Examples/     sample models, environments and .mtlx materials
Samples/              saved material documents
GettingStarted.md     a short guide to using the editor
Fonts/ Tours/         read by the editor from beside the executable; keep them next to it

The editor needs nothing else installed. Keep the DLLs next to the executables: msvcp140*.dll and vcruntime140*.dll are the Microsoft Visual C++ runtime.
Check the editor without a window:  PrismLabEditor.exe --smoke --scene material
The editor draws with Vulkan 1.3 when the GPU has it, else through an SDL renderer (Docs/RUNNING.md, --renderer).
dxcompiler.dll and dxil.dll compile and sign live materials for Direct3D 12; an installed Windows SDK's dxil.dll is used first.
LICENSE.txt is the licence of PrismLab; THIRD_PARTY_NOTICES.md lists the libraries, fonts and assets it includes,
licences/ holds the licence texts of the libraries and fonts.
Check the download with SHA256SUMS.txt:  Get-FileHash <archive> -Algorithm SHA256
Install the VS Code extension with `code --install-extension PrismLab-CodeFormat-{extension_version}.vsix`.
It needs `CodeFormat.exe` and `clang-format.exe`: put this folder on PATH, or set `codeformat.codeformatPath` and
`codeformat.clangFormatPath` to their full paths.
"""

EDITOR_README_LINUX = """PrismLab editor {version} (linux-x64, built and tested on Ubuntu 24.04)

PrismLabEditor       the node-graph material editor (SDL3 + ImGui)   start it in a terminal: ./PrismLabEditor   (--help lists the options)
PrismLabCLI          the command line tool (headless)                ./PrismLabCLI --version
PrismLabLint CodeFormat Metagen    programs for developers of PrismLab: lint, formatter, code generator (each has --help)
Assets/ Examples/     sample models, environments and .mtlx materials
Samples/              saved material documents
GettingStarted.md     a short guide to using the editor
Fonts/ Tours/ Shaders/   read by the editor from beside the program; keep them next to it

Unpack:  tar -xzf PrismLabEditor-Linux-x64.tar.gz
The editor needs glibc 2.38 or newer (Ubuntu 24.04 has 2.39), and a graphics driver with Vulkan 1.3 for its 3D pictures.
On a new Ubuntu the driver comes with:  sudo apt-get install mesa-vulkan-drivers   (NVIDIA: the NVIDIA driver)
Check the editor without a window:  ./PrismLabEditor --smoke --scene material
CodeFormat also needs clang-format on PATH.
LICENSE.txt is the licence of PrismLab; THIRD_PARTY_NOTICES.md lists the libraries, fonts and assets it includes,
licences/ holds the licence texts of the libraries and fonts.
Check the download, beside the archive:  sha256sum -c {sums}
"""


def tools_readme(version, platform, sums_name):
    """README.txt of the tools archive of `platform` (win-x64 or linux-x64), whose checksums are in `sums_name`."""

    is_windows = platform.startswith("win")
    template = TOOLS_README + (TOOLS_README_WINDOWS if is_windows else TOOLS_README_LINUX)

    return template.format(
        version=version, platform=platform, exe=".exe" if is_windows else "", sums=sums_name, extension_version=extension_version()
    )


def editor_readme(version, sums_name):
    """README.txt of the editor archive of this system."""

    if IS_WINDOWS:
        return EDITOR_README.format(version=version, extension_version=extension_version())

    return EDITOR_README_LINUX.format(version=version, sums=sums_name)


def notice_files():
    """(name in the archive, path below the root) of every licence file: NOTICE_FILES, then LICENCE_TEXTS."""

    return [*NOTICE_FILES, *((f"{LICENCE_FOLDER}/{text}", f"ThirdParty/{text}") for text in LICENCE_TEXTS)]


def libraries_without_licence(folders):
    """The names among `folders` (folders of ThirdParty/) that are shipped and have no text in LICENCE_TEXTS."""

    covered = {text.split("/")[0] for text in LICENCE_TEXTS} | set(FOLDERS_NOT_SHIPPED)

    return sorted(set(folders) - covered)


def add_notices(entries, top, root=ROOT):
    """Add notice_files() below `top`; raises PackagingError when one is missing (an archive never ships without its licences)."""

    for archive_name, relative in notice_files():
        path = root / relative

        if not path.is_file():
            raise PackagingError(f"{path} not found: every archive carries it (a submodule needs `git submodule update --init`)")

        entries[f"{top}/{archive_name}"] = path


def walk_strings(value):
    if isinstance(value, str):
        yield value
    elif isinstance(value, dict):
        for item in value.values():
            yield from walk_strings(item)
    elif isinstance(value, list):
        for item in value:
            yield from walk_strings(item)


# A string of a sample that names a place on one machine: a drive path (C:\x, C:/x), a UNC path (\\server\share, //server/share),
# a path below /home/ or /Users/, a file: URL, ~/, a %NAME% variable path. Free text such as a frame title "// Metal" is none of them.
SAMPLE_PATH = re.compile(
    r"^[A-Za-z]:[\\/]"
    r"|^(?:\\\\|//)[\w$.]"
    r"|^/(?:home|Users)/\w"
    r"|^file:/"
    r"|^~[\\/]"
    r"|%[A-Za-z_][\w()]*%(?:[\\/]|$)",
    re.IGNORECASE,
)


def looks_like_sample_path(value):
    """True when `value` names a place on one machine; a `..` counts only as a folder of a path (../x, a/..), not as text."""

    parts = re.split(r"[\\/]", value)

    return bool(SAMPLE_PATH.search(value)) or (len(parts) > 1 and ".." in parts)


def validate_samples(folder=SAMPLES_FOLDER):
    """Validate each saved document and return the sorted sample paths. Samples/ holds only `*.prismdoc` files: a file that
    --save-document leaves beside one (X.prismdoc.undo, X.prismdoc.bak) must not be packed, so it stops the packing."""

    strays = []

    if folder.is_dir():
        strays = sorted(path.name for path in folder.iterdir() if path.suffix != SAMPLE_SUFFIX or not path.is_file())

    if strays:
        raise PackagingError(f"Samples/ must hold only {SAMPLE_SUFFIX} files; remove {', '.join(strays)}")

    samples = sorted(folder.glob("*" + SAMPLE_SUFFIX)) if folder.is_dir() else []

    if len(samples) < MINIMUM_SAMPLE_COUNT:
        raise PackagingError(f"Samples/ must contain at least {MINIMUM_SAMPLE_COUNT} .prismdoc files; found {len(samples)}")

    for path in samples:
        try:
            document = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, UnicodeError, json.JSONDecodeError) as error:
            raise PackagingError(f"invalid sample JSON {path.name}: {error}") from error

        if not isinstance(document, dict) or "m_Type" not in document or "m_Version" not in document:
            raise PackagingError(f"sample {path.name} must contain m_Type and m_Version")

        for value in walk_strings(document):
            if looks_like_sample_path(value):
                raise PackagingError(f"absolute or parent path in sample {path.name}: {value}")

    return samples


def add_samples(entries, top, folder=SAMPLES_FOLDER):
    """Add the validated samples of `folder` below `top`/Samples; nothing else of the folder is packed."""

    for path in validate_samples(folder):
        entries[f"{top}/Samples/{path.name}"] = path


def guide_text(path=GUIDE_FILE):
    """Read the required GettingStarted guide: not empty, no working notes, and it names the extension file."""

    try:
        content = path.read_text(encoding="utf-8")
    except OSError as error:
        raise PackagingError(f"Docs/{GUIDE_NAME} is missing: {error}") from error

    if not content.strip():
        raise PackagingError(f"Docs/{GUIDE_NAME} is empty")

    for text in GUIDE_FORBIDDEN_TEXTS:
        if text.lower() in content.lower():
            raise PackagingError(f"Docs/{GUIDE_NAME} contains {text!r}: a guide for users carries no working notes")

    if GUIDE_REQUIRED_TEXT not in content:
        raise PackagingError(f"Docs/{GUIDE_NAME} does not mention {GUIDE_REQUIRED_TEXT}<version>.vsix (the extension install command)")

    return content


def extension_version():
    """Version from the VS Code extension package manifest."""

    try:
        return json.loads((EXTENSION_FOLDER / "package.json").read_text(encoding="utf-8"))["version"]
    except (OSError, UnicodeError, json.JSONDecodeError, KeyError, TypeError) as error:
        raise PackagingError(f"cannot read VS Code extension version: {error}") from error


def pack_extension(out):
    """Copy the packaged VS Code extension beside the archives."""

    version = extension_version()
    source = EXTENSION_FOLDER / "Dist" / "codeformat-cpp.vsix"

    if not source.is_file():
        raise PackagingError(f"VS Code extension package not found: {source} (run npm run package)")

    target = out / f"PrismLab-CodeFormat-{version}.vsix"
    shutil.copyfile(source, target)

    return target


def validate_extension(path):
    """Check the extension archive name, manifest version and text paths."""

    match = re.fullmatch(r"PrismLab-CodeFormat-(.+)\.vsix", path.name)

    if not match or not path.is_file():
        raise PackagingError(f"VS Code extension package has an invalid name or is missing: {path.name}")

    try:
        with zipfile.ZipFile(path) as packed:
            manifest = json.loads(packed.read("extension/package.json").decode("utf-8"))

            if manifest.get("version") != match.group(1):
                raise PackagingError(f"VS Code extension version {manifest.get('version')} differs from its file name {match.group(1)}")

            hits = []

            for name in packed.namelist():
                data = packed.read(name)

                if b"\0" not in data:
                    hits += absolute_paths_in(name, data)

            if hits:
                raise PackagingError("absolute paths in VS Code extension text files:\n  " + "\n  ".join(hits))
    except (OSError, zipfile.BadZipFile, KeyError, UnicodeError, json.JSONDecodeError) as error:
        raise PackagingError(f"invalid VS Code extension package {path.name}: {error}") from error


def add_tools(entries, top, extension=None):
    """Add the three tools below `top`; on Windows also clang-format, and `extension` (the .vsix) when there is one."""

    for folder, windows_preset, program in TOOLS:
        path = find_tool(folder, program, windows_preset)
        refuse_other_sources(path, program, run_captured)
        entries[f"{top}/{path.name}"] = path

    if IS_WINDOWS:
        entries[f"{top}/{CLANG_FORMAT}"] = find_packed_clang_format()

    if extension is not None:
        entries[f"{top}/{extension.name}"] = extension


def tools_entries(extension=None):
    top = f"PrismLabTools-{ARCHIVE_PLATFORM}"
    entries = {}
    add_tools(entries, top, extension)

    if IS_WINDOWS:
        add_cpp_runtime(entries, top, cpp_runtime_folder(Toolchains.find_visual_studio()))

    add_notices(entries, top)
    guide_text()
    entries[f"{top}/{GUIDE_NAME}"] = GUIDE_FILE

    return top, entries


def has_entry(entries, key):
    """True when `entries` holds `key`, names compared without case: DXCOMPILER.DLL and dxcompiler.dll collide when a zip is extracted on Windows."""

    return key.lower() in {entry.lower() for entry in entries}


def split_runtime_dlls(bin_dir):
    """(DLLs of `bin_dir` that are packed, DLLs that are left out). Only the names of SHADER_DLLS travel: the desktop editor links
    SDL statically, so any other DLL (a stale SDL3d.dll of a Debug build, say) is a leftover, not a runtime file."""

    wanted = {name.lower() for name in SHADER_DLLS}
    found = sorted(bin_dir.glob("*" + RUNTIME_DLL_SUFFIX))

    return [dll for dll in found if dll.name.lower() in wanted], [dll for dll in found if dll.name.lower() not in wanted]


def refuse_build_paths(program, root=None):
    """Raises PackagingError when `program` names the folder it was built from (Tools/CheckBinaries.py --rule paths)."""

    found = CheckBinaries.paths_in(program.read_bytes(), root or ROOT)

    if found:
        raise PackagingError(f"{program.name} names the folder it was built from, {len(found)} path(s), first: {found[0]}")


def needed_libraries(program):
    """The shared libraries the Linux `program` names in its dynamic section."""

    command = ["readelf", "--dynamic", "--wide", str(program)]
    listed = subprocess.run(command, capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"})

    if listed.returncode != 0:
        raise PackagingError(f"{program}: {listed.stderr.strip()}")

    return NEEDED_LIBRARY.findall(listed.stdout)


def refuse_other_libraries(program):
    """Raises PackagingError when the Linux `program` needs a library that not every system has."""

    others = sorted(set(needed_libraries(program)) - set(LINUX_SYSTEM_LIBRARIES))

    if others:
        raise PackagingError(f"{program.name} needs {', '.join(others)}: link it in, or open it at run time as SDL does")


def add_shader_compiler(entries, top, bin_dir):
    """Add the DLLs of SHADER_DLLS below `top`, from `bin_dir` or the SDKs (Windows)."""

    packed, left_out = split_runtime_dlls(bin_dir)

    for dll in packed:
        entries[f"{top}/{dll.name}"] = dll

    for dll in left_out:
        say(f"note: {dll.name} beside the editor is not packed (a stale or Debug file; the smoke run fails if the editor needs it)")

    for name in SHADER_DLLS:
        if not has_entry(entries, f"{top}/{name}"):
            found = find_sdk_dll(name)

            if found:
                entries[f"{top}/{name}"] = found
            else:
                raise PackagingError(f"{name} is not in the build or the SDKs: install the Vulkan SDK and the Windows SDK")


def editor_entries(extension):
    top = f"PrismLabEditor-{ARCHIVE_PLATFORM}"
    bin_dir = editor_bin_dir()
    entries = {}

    for program in ("PrismLabEditor", "PrismLabCLI"):
        path = program_in(bin_dir, program + EXE)

        if not path:
            raise PackagingError(f"{bin_dir / (program + EXE)} not found")

        refuse_build_paths(path)

        if not IS_WINDOWS:
            refuse_other_libraries(path)

        entries[f"{top}/{path.name}"] = path

    if IS_WINDOWS:
        add_shader_compiler(entries, top, bin_dir)

    add_tools(entries, top, extension)

    if IS_WINDOWS:
        add_cpp_runtime(entries, top, cpp_runtime_folder(Toolchains.find_visual_studio()))

    refuse_old_folder_names(bin_dir)

    for sub in sorted(p for p in bin_dir.iterdir() if p.is_dir()):  # Fonts, Tours, Shaders: whatever the build put beside the exe
        add_tree(entries, sub, f"{top}/{sub.name}")

    if not IS_WINDOWS:
        entries = {name: path for name, path in entries.items() if not name.endswith(DIRECT3D_SHADER_SUFFIX)}

    for folder in ("Assets", "Examples"):
        add_tree(entries, ROOT / folder, f"{top}/{folder}")

    add_samples(entries, top)
    guide_text()
    entries[f"{top}/{GUIDE_NAME}"] = GUIDE_FILE
    add_notices(entries, top)
    # compared exactly: Windows would open a folder in the wrong case, the program on Linux and in a phone package would not
    prefix = f"{top}/Shaders/"

    if not any(name.startswith(prefix) and name.endswith(SHADER_BLOB_SUFFIXES) for name in entries):
        raise PackagingError(
            f"no compiled shaders ({' / '.join(SHADER_BLOB_SUFFIXES)}) in {bin_dir / 'Shaders'}: build the Release editor "
            "(shader compilation needs the Vulkan SDK or dxc); raw HLSL sources are never substituted"
        )

    return top, entries


def archive_mode(name):
    executable_names = {program + EXE for _, _, program in TOOLS} | {"PrismLabEditor" + EXE, "PrismLabCLI" + EXE, CLANG_FORMAT}

    return 0o755 if Path(name).name in executable_names else 0o644


def absolute_paths_in(name, data):
    """Every build-machine path in `data` as "<name>:<line>: <path>". A file with a NUL byte is binary and is not searched."""

    if b"\0" in data:
        return []

    lines = data.decode("utf-8", errors="replace").split("\n")

    return [f"{name}:{number}: {found}" for number, line in enumerate(lines, 1) for found in ABSOLUTE_PATH.findall(line)]


def require_no_absolute_paths(top, entries, readme):
    """Raises PackagingError, listing every hit, when a text file of the archive names a path of the build machine."""

    hits = absolute_paths_in(f"{top}/README.txt", readme.encode("utf-8"))

    for name, path in sorted(entries.items()):
        hits += absolute_paths_in(name, path.read_bytes())

    if hits:
        raise PackagingError("absolute paths in packed text files:\n  " + "\n  ".join(hits))


def with_repository_links(text, folder):
    """`text` of a page in `folder` (a path below the root, "Docs") with every relative link as a link to the repository."""

    return RELATIVE_LINK.sub(lambda link: f"{REPOSITORY_FILES_URL}/{posixpath.normpath(posixpath.join(folder, link[0]))}", text)


def open_entry(path):
    """The bytes of an archive entry as a stream: the file itself, or a page of PACKED_PAGES with links to the repository."""

    if path not in PACKED_PAGES:
        return path.open("rb")

    folder = path.parent.relative_to(ROOT).as_posix()

    return io.BytesIO(with_repository_links(path.read_text(encoding="utf-8"), folder).encode("utf-8"))


def write_zip(archive, top, entries, readme):
    require_no_absolute_paths(top, entries, readme)

    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zipped:
        for name in sorted([*entries, f"{top}/README.txt"]):
            path = entries.get(name)
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = (0o100000 | (archive_mode(name) if path else 0o644)) << 16
            info.compress_type = zipfile.ZIP_DEFLATED

            with zipped.open(info, "w") as target:
                if path:
                    with open_entry(path) as source:
                        shutil.copyfileobj(source, target)
                else:
                    target.write(readme.encode("utf-8"))


def write_tar(archive, top, entries, readme):
    require_no_absolute_paths(top, entries, readme)

    with open(archive, "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as compressed:
        with tarfile.open(fileobj=compressed, mode="w") as packed:
            for name in sorted([*entries, f"{top}/README.txt"]):
                path = entries.get(name)
                info = tarfile.TarInfo(name)

                if path:
                    info.mode = archive_mode(name)

                    with open_entry(path) as source:
                        info.size = source.seek(0, io.SEEK_END)
                        source.seek(0)
                        packed.addfile(info, source)
                else:
                    data = readme.encode("utf-8")
                    info.mode = 0o644
                    info.size = len(data)
                    packed.addfile(info, io.BytesIO(data))


def write_archive(out, top, entries, readme):
    """Write <out>/<top> as a .zip on Windows, as a .tar.gz elsewhere (a zip loses the right to run a program there); its path."""

    archive = out / (top + (".zip" if IS_WINDOWS else ".tar.gz"))
    (write_zip if IS_WINDOWS else write_tar)(archive, top, entries, readme)

    return archive


def sha256_of(path):
    digest = hashlib.sha256()

    with open(path, "rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)

    return digest.hexdigest()


def write_sums(out, archives, name):
    """<out>/<name> in `sha256sum -c` format ("<hash> *<file>"), one line per archive."""

    lines = [f"{sha256_of(path)} *{path.name}" for path in sorted(archives)]
    (out / name).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")

    return lines


def clean_environment():
    """A PATH of the Windows folders only: a DLL that is found only through the developer PATH fails the smoke test."""

    if not IS_WINDOWS:
        return {"PATH": "/usr/bin:/bin", "HOME": tempfile.gettempdir()}

    system_root = os.environ.get("SystemRoot", r"C:\Windows")

    return {
        "SystemRoot": system_root,
        "windir": system_root,
        "PATH": os.pathsep.join([rf"{system_root}\System32", system_root]),
        "TEMP": tempfile.gettempdir(),
        "TMP": tempfile.gettempdir(),
    }


def unpack(archive, destination):
    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as zipped:
            zipped.extractall(destination)
    else:
        with tarfile.open(archive) as packed:
            packed.extractall(destination, filter="data")

    folders = [p for p in destination.iterdir() if p.is_dir()]

    if len(folders) != 1:
        raise PackagingError(f"{archive.name}: expected one top folder, found {[p.name for p in folders]}")

    return folders[0]


def run_captured(command, cwd):
    """Run `command` in `cwd` with the clean environment; (exit code, stdout + stderr). A program that cannot start or hangs raises."""

    try:
        completed = subprocess.run(
            [str(part) for part in command],
            cwd=str(cwd),
            env=clean_environment(),
            capture_output=True,
            text=True,
            errors="replace",
            timeout=SMOKE_TIMEOUT_SECONDS,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        raise PackagingError(f"smoke: {Path(command[0]).name}: {error}") from error

    return completed.returncode, completed.stdout + completed.stderr


def smoke_samples(editor, run_program):
    """Open every packed sample headlessly. Returns (opened, skipped). A sample fails the run when it exits with a code other than
    0 and GPU_SKIP_EXIT_CODE, or prints a [WARN] or [ERROR] line; exit 77 (no graphics adapter) is counted as skipped. With nothing
    skipped, all samples must have opened, and at least MINIMUM_SAMPLE_COUNT must exist."""

    samples = sorted((editor / "Samples").glob("*" + SAMPLE_SUFFIX))
    opened = 0
    skipped = 0

    for sample in samples:
        code, output = run_program([editor / ("PrismLabEditor" + EXE), "--smoke", "--document", f"Samples/{sample.name}"], editor)

        if code not in (0, GPU_SKIP_EXIT_CODE):
            raise PackagingError(f"smoke: sample {sample.name} exited {code}\n{output[-1500:]}")

        if LOG_PROBLEM_LINE.search(output):
            raise PackagingError(f"smoke: sample {sample.name} output contains a [WARN] or [ERROR] line\n{output[-1500:]}")

        if code == GPU_SKIP_EXIT_CODE:
            skipped += 1
            say(f"    {sample.name}: skipped (exit {GPU_SKIP_EXIT_CODE}: no graphics adapter)")
        else:
            opened += 1
            say(f"    {sample.name}: opened")

    say(f"smoke: samples: {opened} opened, {skipped} skipped")

    if len(samples) < MINIMUM_SAMPLE_COUNT:
        raise PackagingError(f"smoke: {len(samples)} samples in the editor archive; at least {MINIMUM_SAMPLE_COUNT} are needed")

    if skipped == 0 and opened != len(samples):
        raise PackagingError(f"smoke: {opened} of {len(samples)} samples opened; all must")

    return opened, skipped


def smoke_test(archives, extension=None, run_program=run_captured):
    """Unpack into a new temp folder outside the repository and run SMOKE_RUNS from there. Raises PackagingError on a failure.
    `run_program(command, cwd)` returns (exit code, output); the selftest passes a fake. The editor archive needs its extension."""

    scratch = Path(tempfile.mkdtemp(prefix="prismlab-smoke-"))

    try:
        if ROOT in scratch.resolve().parents or scratch.resolve() == ROOT:
            raise PackagingError(f"smoke folder {scratch} is inside the repository")

        say(f"smoke test folder: {scratch}")

        if IS_WINDOWS and "editor" in archives and extension is None:
            raise PackagingError("smoke: the editor archive is checked with its VS Code extension, none was given")

        if extension is not None:
            validate_extension(extension)

        folders = {key: unpack(path, scratch / key) for key, path in archives.items()}

        for key, folder in folders.items():
            for archive_name, _relative in notice_files():
                if not (folder / archive_name).is_file():
                    raise PackagingError(f"smoke: {archive_name} is not in the {key} archive")

            guide = folder / GUIDE_NAME

            if key in GUIDE_ARCHIVE_KEYS and (not guide.is_file() or not guide.read_text(encoding="utf-8").strip()):
                raise PackagingError(f"smoke: {GUIDE_NAME} is missing or empty in the {key} archive")

            problems = CheckBinaries.missing_dlls(folder, CheckBinaries.system_folder()) if IS_WINDOWS else []

            if problems:
                raise PackagingError(f"smoke: the {key} archive does not start on a new PC:\n  " + "\n  ".join(problems))

        no_sample_opened = False

        if "editor" in folders:
            opened, skipped = smoke_samples(folders["editor"], run_program)
            no_sample_opened = opened == 0 and skipped > 0

        for key, program, arguments in SMOKE_RUNS:
            if key not in folders:
                continue

            exe = program_in(folders[key], program)

            if not exe:
                raise PackagingError(f"smoke: {program} is not in the {key} archive")

            say(f"smoke: {program} {' '.join(arguments)}")
            code, output = run_program([exe, *arguments], folders[key])
            text = output.strip()
            say("    " + (text.splitlines()[-1] if text else "(no output)") + f"   [exit {code}]")

            if code not in (0, GPU_SKIP_EXIT_CODE):
                missing = " (a DLL is missing)" if code & 0xFFFFFFFF == MISSING_DLL_EXIT_CODE else ""
                raise PackagingError(f"smoke: {program} exited {code}{missing}\n{text[-1500:]}")  # 0xC0000135 names the DLL case

        for folder in folders.values():
            for _folder, _windows_preset, tool in TOOLS:
                refuse_other_sources(folder / (tool + EXE), tool, run_program)

        say("smoke: the tools were built from the sources of this checkout")
        say("smoke test PASS" + (": NO sample was opened, all were skipped (exit 77: no graphics adapter)" if no_sample_opened else ""))
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def raises_packaging_error(call, *arguments):
    """True when call(*arguments) raises PackagingError."""

    try:
        call(*arguments)
    except PackagingError:
        return True

    return False


def selftest_guide(expect):
    """The guide check: present, not empty, no working notes, names the extension file."""

    with tempfile.TemporaryDirectory() as folder:
        guide = Path(folder) / GUIDE_NAME
        expect("a missing guide fails", raises_packaging_error(guide_text, guide))
        good = f"# Getting started\n\nRun `code --install-extension {GUIDE_REQUIRED_TEXT}<version>.vsix`.\n"

        for label, text, fails in (
            ("an empty guide", "  ", True),
            ("a guide with a source note", good + "(Source: `Docs/RUNNING.md`, lines 1-2.)\n", True),
            ("a guide that names the maintainer", good + "The Maintainer will list the samples.\n", True),
            ("a guide without the extension file name", "# Getting started\n\nOpen a sample.\n", True),
            ("a complete guide", good, False),
        ):
            guide.write_text(text, encoding="utf-8")
            expect(f"{label} {'fails' if fails else 'passes'}", raises_packaging_error(guide_text, guide) == fails)

    # write_zip refuses a page with an absolute path, after the long build: the real pages are checked here too.
    for page in (GUIDE_FILE, *(ROOT / relative for _archive_name, relative in NOTICE_FILES)):
        expect(f"{page.name} has no absolute path", not absolute_paths_in(page.name, page.read_bytes()))

    page_links = "[a](BUILDING.md#build) [b](../Setup.bat) [c](#start) [d](https://example.com/x)"
    packed_links = (
        f"[a]({REPOSITORY_FILES_URL}/Docs/BUILDING.md#build) [b]({REPOSITORY_FILES_URL}/Setup.bat) [c](#start) [d](https://example.com/x)"
    )
    expect("a packed page links to the repository", with_repository_links(page_links, "Docs") == packed_links)

    for page in PACKED_PAGES:
        with open_entry(page) as stream:
            expect(f"the packed {page.name} has no relative link", not RELATIVE_LINK.search(stream.read().decode("utf-8")))


def selftest_sample_paths(expect):
    """Strings of a sample that name a machine are found; free text is not."""

    for value in (
        "C:\\x",
        "C:/x",
        "\\\\server\\share",
        "//server/share",
        "/home/user/a.hdr",
        "/Users/user/a.hdr",
        "file:///a.hdr",
        "FILE:/a",
        "~/a",
        "%APPDATA%\\a",
        "%TEMP%/a",
        "../x",
        "..\\x",
        "a/../b",
        "a/..",
    ):
        expect(f"the path {value!r} is found in a sample", looks_like_sample_path(value))

    for value in ("// Metal", "/ roughness", "..", "Brushed copper", "a/b", "100% of 50%", "http://example.com/a", "file: a note"):
        expect(f"the text {value!r} is not a path", not looks_like_sample_path(value))


def write_fake_vsix(path, version, files=None):
    """A .vsix (a zip) whose extension/package.json holds `version`; `files` adds (name, text) members."""

    with zipfile.ZipFile(path, "w") as packed:
        if version is not None:
            packed.writestr("extension/package.json", json.dumps({"version": version}))

        for name, text in files or ():
            packed.writestr(name, text)


def selftest_extension(expect):
    """pack_extension copies the built package under its versioned name; validate_extension accepts only a consistent one."""

    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        vsix = base / "PrismLab-CodeFormat-0.2.1.vsix"
        expect("a missing VSIX fails", raises_packaging_error(validate_extension, vsix))
        write_fake_vsix(vsix, "9.9.9")
        expect("a VSIX version differing from its name fails", raises_packaging_error(validate_extension, vsix))
        write_fake_vsix(vsix, None)
        expect("a VSIX without package.json fails", raises_packaging_error(validate_extension, vsix))
        write_fake_vsix(vsix, "0.2.1", [("extension/out/a.js", "// built in C:\\work\\prismlab\\a.ts\n")])
        expect("a VSIX with an absolute path in a text file fails", raises_packaging_error(validate_extension, vsix))
        write_fake_vsix(vsix, "0.2.1", [("extension/out/a.js", "// nothing here\n")])
        expect("a consistent VSIX passes", not raises_packaging_error(validate_extension, vsix))
        expect("a VSIX with another name fails", raises_packaging_error(validate_extension, base / "other.vsix"))
        extension_folder = base / "vscode"
        (extension_folder / "Dist").mkdir(parents=True)
        (extension_folder / "package.json").write_text('{"version":"1.2.3"}', encoding="utf-8")
        out = base / "out"
        out.mkdir()

        with mock.patch.dict(globals(), EXTENSION_FOLDER=extension_folder):
            expect("a missing built extension fails", raises_packaging_error(pack_extension, out))
            (extension_folder / "Dist" / "codeformat-cpp.vsix").write_bytes(b"vsix bytes")
            target = pack_extension(out)

        expect("the extension is copied under its versioned name", target == out / "PrismLab-CodeFormat-1.2.3.vsix")
        expect("the copy holds the built file", target.is_file() and target.read_bytes() == b"vsix bytes")


def fake_source_hash(tool):
    """Stands for ToolSources.source_hash in the selftests."""

    return f"hash of {tool}"


def selftest_programs(expect):
    """program_in and refuse_other_sources: the exact name, and a program of the sources of this checkout."""

    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        (base / "CodeFormat.exe").write_bytes(b"x")
        expect("a program is found by its exact name", program_in(base, "CodeFormat.exe") == base / "CodeFormat.exe")
        expect("a missing program is None", program_in(base, "Metagen.exe") is None and program_in(base / "none", "Metagen.exe") is None)

        try:
            program_in(base, "codeformat.exe")
            expect("a program whose name differs in case fails", False)
        except PackagingError as error:
            expect("the message names both spellings", "CodeFormat.exe" in str(error) and "codeformat.exe" in str(error))

        release = tool_build_folder("Tools/Lint", "msvc", base) / ("Release" if IS_WINDOWS else "")
        release.mkdir(parents=True)
        (release / ("Prismlablint" + EXE)).write_bytes(b"x")
        expect("find_tool refuses another case", raises_packaging_error(find_tool, "Tools/Lint", "PrismLabLint", "msvc", base))

        with mock.patch.dict(globals(), ROOT=base):
            editor_folder = base / "Build" / "MSVC" / "Bin" / "Release"
            editor_folder.mkdir(parents=True)
            (editor_folder / ("Prismlab_Editor" + EXE)).write_bytes(b"x")
            expect("editor_bin_dir refuses another case", raises_packaging_error(editor_bin_dir))

        def answer(code, output):
            return lambda _command, _cwd: (code, output)

        program = base / "Metagen.exe"

        with mock.patch.object(ToolSources, "source_hash", fake_source_hash):
            same = answer(0, fake_source_hash("Metagen") + "\n")
            expect("a tool of these sources passes", not raises_packaging_error(refuse_other_sources, program, "Metagen", same))

            for label, run_program in (
                ("a tool of other sources fails", answer(0, "hash of other sources\n")),
                ("a tool without the option fails", answer(2, "unknown option --source-hash")),
                ("a tool that prints nothing fails", answer(0, "")),
                ("a tool that ends with an error fails", answer(1, fake_source_hash("Metagen"))),
            ):
                expect(label, raises_packaging_error(refuse_other_sources, program, "Metagen", run_program))

        with mock.patch.object(ToolSources, "source_hash", return_value=ToolSources.UNKNOWN_HASH):
            unknown = answer(0, ToolSources.UNKNOWN_HASH)
            expect("unknown sources fail", raises_packaging_error(refuse_other_sources, program, "Metagen", unknown))

        stale = answer(0, "hash of other sources")

        with mock.patch.dict(globals(), find_tool=lambda *_arguments: program, run_captured=stale):
            try:
                tools_entries()
                expect("a tool of other sources is not packed", False)
            except PackagingError as error:
                expect("the message says that the tool must be built again", "build it again" in str(error))


def selftest_runtime(expect):
    """The C++ runtime: the newest folder of Visual Studio, every file that is needed, and a stop when one is missing."""

    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)

        for version in ("14.9.1", "14.40.33807", "v143"):
            (base / "VC" / "Redist" / "MSVC" / version / "x64" / "Microsoft.VC143.CRT").mkdir(parents=True)

        runtime = cpp_runtime_folder(base)
        expect("the newest runtime is taken, versions compared as numbers", runtime is not None and runtime.parts[-3] == "14.40.33807")
        expect("no Visual Studio, no runtime folder", cpp_runtime_folder(None) is None and cpp_runtime_folder(base / "none") is None)
        program = base / "a.exe"
        program.write_bytes(CheckBinaries.make_program(["KERNEL32.dll", "MSVCP140.dll"]))
        expect("packing stops without a runtime file", raises_packaging_error(add_cpp_runtime, {"top/a.exe": program}, "top", runtime))
        expect("packing stops without Visual Studio", raises_packaging_error(add_cpp_runtime, {"top/a.exe": program}, "top", None))
        (runtime / "msvcp140.dll").write_bytes(CheckBinaries.make_program(["VCRUNTIME140.dll"]))
        (runtime / "vcruntime140.dll").write_bytes(CheckBinaries.make_program(["KERNEL32.dll"]))
        (runtime / "concrt140.dll").write_bytes(b"x")
        entries = {"top/a.exe": program, "top/Assets/b.dll": program}
        add_cpp_runtime(entries, "top", runtime)
        wanted = ["top/Assets/b.dll", "top/a.exe", "top/msvcp140.dll", "top/vcruntime140.dll"]
        expect("the needed files and what they need are packed, nothing else", sorted(entries) == wanted)

        install = base / "VS"
        formatter = install / "VC" / "Tools" / "Llvm" / "x64" / "bin" / CLANG_FORMAT
        formatter.parent.mkdir(parents=True)
        formatter.write_bytes(b"x")

        with mock.patch.object(Toolchains, "find_visual_studio", return_value=install):
            expect("clang-format 19 is packed", find_packed_clang_format(lambda *_: (0, "clang-format version 19.1.5")) == formatter)
            newer = lambda *_: (0, "clang-format version 20.1.0")  # noqa: E731
            expect("another clang-format is not", raises_packaging_error(find_packed_clang_format, newer))
            formatter.unlink()
            expect("packing stops without clang-format", raises_packaging_error(find_packed_clang_format))

        extension = base / "PrismLab-CodeFormat-1.0.0.vsix"

        parts = {
            "IS_WINDOWS": True,
            "find_tool": lambda _folder, name, _preset: base / f"{name}.exe",
            "refuse_other_sources": lambda *_arguments: None,
            "find_packed_clang_format": lambda: base / CLANG_FORMAT,
            "add_cpp_runtime": lambda entries, top, _folder: entries.update({f"{top}/msvcp140.dll": program}),
            "add_notices": lambda *_arguments: None,
            "editor_bin_dir": lambda: base / "Bin",
            "program_in": lambda folder, name: folder / name,
            "refuse_build_paths": lambda _program: None,
            "find_sdk_dll": lambda name: base / name,
            "add_samples": lambda *_arguments: None,
        }

        shaders = base / "Bin" / "Shaders"
        shaders.mkdir(parents=True)
        (shaders / "A.VSMain.spv").write_bytes(b"x")
        carried = {"PrismLabLint.exe", "CodeFormat.exe", "Metagen.exe", CLANG_FORMAT, "msvcp140.dll", extension.name}

        with mock.patch.dict(globals(), parts), mock.patch.object(Toolchains, "find_visual_studio", return_value=install):
            of_tools = {name.split("/", 1)[1] for name in tools_entries(extension)[1]}
            of_editor = {name.split("/", 1)[1] for name in editor_entries(extension)[1]}
            expect("the tools archive carries the tools, clang-format, the runtime and the extension", carried <= of_tools)
            expect("the editor archive carries the same and the shader compiler", carried | set(SHADER_DLLS) <= of_editor)

            with mock.patch.dict(globals(), find_sdk_dll=lambda _name: None):
                expect("packing stops without the shader compiler", raises_packaging_error(editor_entries, extension))


def selftest_linux_editor(expect):
    """The Linux editor: its build, the libraries it may need, what its archive holds, and its readme. Runs on every system."""

    commands = []
    parts = {"IS_WINDOWS": False, "EXE": "", "ARCHIVE_PLATFORM": "Linux-x64"}

    with mock.patch.dict(globals(), parts, run=lambda command, _cwd: commands.append(command), require_shader_compiler=lambda: None):
        build_all(tools_only=False)

    expect("the Linux editor is configured without its self-test", set(EDITOR_OPTIONS + LINUX_EDITOR_OPTIONS) <= set(commands[-2]))
    expect("the Linux editor is built last, with its shaders", commands[-1][-len(LINUX_EDITOR_TARGETS) :] == [*LINUX_EDITOR_TARGETS])

    listing = " 0x01 (NEEDED)             Shared library: [libm.so.6]\n 0x01 (NEEDED) Shared library: [libSDL3.so.0]\n 0x0e (SONAME) [x]\n"

    with mock.patch.object(subprocess, "run", return_value=subprocess.CompletedProcess([], 0, listing, "")):
        expect("the needed libraries are read", needed_libraries(Path("PrismLabEditor")) == ["libm.so.6", "libSDL3.so.0"])

        try:
            refuse_other_libraries(Path("PrismLabEditor"))
            expect("a program that needs SDL as a library is not packed", False)
        except PackagingError as error:
            expect("the message names only the other library", "libSDL3" in str(error) and "libm" not in str(error))

    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        shaders = base / "Bin" / "Shaders"
        shaders.mkdir(parents=True)

        for name in ("A.VSMain.spv", "A.VSMain.dxil"):
            (shaders / name).write_bytes(b"x")

        parts |= {
            "editor_bin_dir": lambda: base / "Bin",
            "program_in": lambda folder, name: folder / name,
            "refuse_build_paths": lambda _program: None,
            "refuse_other_libraries": lambda _program: None,
            "find_tool": lambda _folder, name, _preset: base / name,
            "refuse_other_sources": lambda *_arguments: None,
            "add_notices": lambda *_arguments: None,
            "add_samples": lambda *_arguments: None,
        }

        with mock.patch.dict(globals(), parts):
            top, entries = editor_entries(None)
            readme = editor_readme("1.2.3", "SUMS-linux.txt")
            program_mode = archive_mode(f"{top}/PrismLabEditor")

    names = {name.removeprefix(top + "/") for name in entries}
    expect("the Linux editor archive has its name", top == "PrismLabEditor-Linux-x64")
    expect("it holds the programs", {"PrismLabEditor", "PrismLabCLI", "PrismLabLint", "CodeFormat", "Metagen"} <= names)
    expect(
        "it holds the Vulkan shaders, not those of Direct3D 12", [n for n in names if n.startswith("Shaders/")] == ["Shaders/A.VSMain.spv"]
    )
    expect("it holds nothing of Windows", not any(name.endswith((".dll", ".exe", ".vsix")) for name in names))
    expect("the editor may be run", program_mode == 0o755)
    expect("the Linux editor readme names its own checksum file", "sha256sum -c SUMS-linux.txt" in readme)
    expect("the Linux editor readme names no Windows program", not any(name in readme for name in (".exe", ".dll", "Get-FileHash")))


def fake_archives(base, sample_names, has_guide=True):
    """The archives of a release as zips of empty programs, with the licence files, the guide and the named samples."""

    archives = {}

    for key in GUIDE_ARCHIVE_KEYS:
        top = f"prismlab-{key}-fake"
        archives[key] = base / f"{key}.zip"

        with zipfile.ZipFile(archives[key], "w") as packed:
            for archive_name, _relative in notice_files():
                packed.writestr(f"{top}/{archive_name}", "licence")

            for run_key, program, _arguments in SMOKE_RUNS:
                if run_key == key:
                    packed.writestr(f"{top}/{program}", CheckBinaries.make_program(["KERNEL32.dll"]))

            if has_guide:
                packed.writestr(f"{top}/{GUIDE_NAME}", "guide")

            for name in sample_names if key == "editor" else ():
                packed.writestr(f"{top}/Samples/{name}", "{}")

    return archives


def unpack_editor(archives, base):
    """The unpacked editor archive of `archives`, in a folder below `base`."""

    return unpack(archives["editor"], base / "unpacked")


def selftest_smoke(expect):
    """smoke_test with a fake runner: every sample must open, at least MINIMUM_SAMPLE_COUNT, the guide and the extension must be there,
    and the tools must be built from the sources of this checkout."""

    names = [f"{index}{SAMPLE_SUFFIX}" for index in range(MINIMUM_SAMPLE_COUNT)]

    def runner(exit_codes=None, text="[INFO] opened", stale_tool=""):
        codes = exit_codes or {}

        def run_program(command, _cwd):
            if command[-1] == "--source-hash":
                tool = Path(command[0]).name.removesuffix(EXE)

                return 0, "hash of other sources" if tool == stale_tool else fake_source_hash(tool)

            return codes.get(Path(str(command[-1])).name, 0), text

        return run_program

    with (
        tempfile.TemporaryDirectory() as folder,
        mock.patch.dict(globals(), say=lambda _text: None),
        mock.patch.object(ToolSources, "source_hash", fake_source_hash),
    ):
        base = Path(folder)
        extension = base / "PrismLab-CodeFormat-1.0.0.vsix"
        write_fake_vsix(extension, "1.0.0")
        archives = fake_archives(base, names)
        expect("a release whose samples open passes", not raises_packaging_error(smoke_test, archives, extension, runner()))
        without_extension = raises_packaging_error(smoke_test, archives, None, runner())
        expect("the editor archive needs its extension on Windows only", without_extension == IS_WINDOWS)
        expect("one sample failing fails", raises_packaging_error(smoke_test, archives, extension, runner({names[1]: 1})))

        expect(
            "exit 77 of a sample is skipped and passes",
            not raises_packaging_error(smoke_test, archives, extension, runner({names[0]: GPU_SKIP_EXIT_CODE})),
        )

        expect(
            "exit 77 is counted as skipped, not opened",
            smoke_samples(unpack_editor(archives, base), runner({names[0]: GPU_SKIP_EXIT_CODE})) == (MINIMUM_SAMPLE_COUNT - 1, 1),
        )

        all_skipped = runner({name: GPU_SKIP_EXIT_CODE for name in names})
        expect("all samples skipped passes", not raises_packaging_error(smoke_test, archives, extension, all_skipped))
        said = []

        with mock.patch.dict(globals(), say=said.append):
            smoke_test(archives, extension, all_skipped)

        expect("all skipped says in the last line that no sample opened", "NO sample was opened" in "".join(said[-1:]))
        expect("the counts are printed", any(f"samples: 0 opened, {MINIMUM_SAMPLE_COUNT} skipped" in line for line in said))

        expect(
            "a skipped sample with another failing fails",
            raises_packaging_error(smoke_test, archives, extension, runner({names[0]: GPU_SKIP_EXIT_CODE, names[1]: 3})),
        )

        expect(
            "a [WARN] line of a skipped sample fails",
            raises_packaging_error(smoke_test, archives, extension, runner({names[0]: GPU_SKIP_EXIT_CODE}, "[WARN] x")),
        )

        expect(
            "a [WARN] line of a sample fails", raises_packaging_error(smoke_test, archives, extension, runner(text="[INFO] a\n[WARN] b"))
        )
        expect("an [ERROR] line of a sample fails", raises_packaging_error(smoke_test, archives, extension, runner(text="[ERROR] b")))

        expect(
            "an [INFO] line that says error passes",
            not raises_packaging_error(smoke_test, archives, extension, runner(text="[INFO] no error here, no warning")),
        )

        expect(
            "the problem pattern needs the level at the start of a line",
            LOG_PROBLEM_LINE.search("[INFO] no error here") is None and LOG_PROBLEM_LINE.search("x\n[WARN] y") is not None,
        )

        (base / "few").mkdir()
        few = fake_archives(base / "few", names[:-1])
        expect("fewer samples than the minimum fails", raises_packaging_error(smoke_test, few, extension, runner()))
        (base / "noguide").mkdir()
        expect(
            "a missing guide fails", raises_packaging_error(smoke_test, fake_archives(base / "noguide", names, False), extension, runner())
        )

        if IS_WINDOWS:
            (base / "runtime").mkdir()
            incomplete = fake_archives(base / "runtime", names)

            with zipfile.ZipFile(incomplete["editor"], "a") as packed:
                packed.writestr("prismlab-editor-fake/b.exe", CheckBinaries.make_program(["VCRUNTIME140.dll"]))

            expect("an archive without the C++ runtime fails", raises_packaging_error(smoke_test, incomplete, extension, runner()))

        (base / "tools").mkdir()
        tools_only = {"tools": fake_archives(base / "tools", names)["tools"]}
        expect("a tools-only release needs no extension", not raises_packaging_error(smoke_test, tools_only, None, runner()))

        for _folder, _windows_preset, tool in TOOLS:
            expect(f"a packed {tool} of other sources fails", raises_packaging_error(smoke_test, tools_only, None, runner(stale_tool=tool)))


def selftest():
    failures = []

    def expect(label, condition):
        if not condition:
            failures.append(label)

    linux_readme = tools_readme("1.2.3", "linux-x64", "SUMS-linux.txt")
    expect("the Linux readme names its own checksum file", "sha256sum -c SUMS-linux.txt" in linux_readme)
    expect("the Linux readme names no Windows program", not any(name in linux_readme for name in ("certutil", ".exe ", "Get-FileHash")))
    expect("the Linux readme says the programs are linked statically", "statically linked" in linux_readme)
    windows_readme = tools_readme("1.2.3", "win-x64", "SUMS.txt")
    expect("the Windows readme says how to check the download", "SUMS.txt:  certutil -hashfile" in windows_readme)
    expect("the Windows readme names the programs", "PrismLabLint.exe " in windows_readme)
    packed = {program for _, _, program in TOOLS}
    named = re.findall(r"^(\S+?)(?:\.exe)?  .* (\S+) --help$", linux_readme + windows_readme, re.MULTILINE)

    expect(
        "every program a readme names is in the archive",
        len(named) == 2 * len(packed) and {name for pair in named for name in pair} == packed,
    )

    with tempfile.TemporaryDirectory() as folder:
        (Path(folder) / "Shaders").mkdir()
        expect("a build folder of this spelling passes", not raises_packaging_error(refuse_old_folder_names, Path(folder)))
        (Path(folder) / "fonts").mkdir()
        expect("a folder left in the old spelling is refused", raises_packaging_error(refuse_old_folder_names, Path(folder)))

    with tempfile.TemporaryDirectory() as folder:
        data = Path(folder) / "a.bin"
        data.write_bytes(b"abc")
        expect("sha256 of abc", sha256_of(data) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
        archive = Path(folder) / "t.zip"
        write_zip(archive, "top", {"top/a.bin": data}, "readme")

        with zipfile.ZipFile(archive) as zipped:
            expect("zip holds the entry and the readme", sorted(zipped.namelist()) == ["top/README.txt", "top/a.bin"])

        archive_bytes = archive.read_bytes()
        tar = Path(folder) / "t.tar.gz"
        write_tar(tar, "top", {"top/a.bin": data}, "readme")
        tar_bytes = tar.read_bytes()
        os.utime(data, (2000, 2000))
        write_zip(archive, "top", {"top/a.bin": data}, "readme")
        write_tar(tar, "top", {"top/a.bin": data}, "readme")
        expect("zip ignores file timestamps", archive.read_bytes() == archive_bytes)
        expect("tar and gzip ignore file timestamps", tar.read_bytes() == tar_bytes)

        with tarfile.open(tar) as packed:
            entry = packed.getmember("top/a.bin")
            expect("tar omits owner metadata", (entry.uid, entry.gid, entry.uname, entry.gname) == (0, 0, "", ""))

        lines = write_sums(Path(folder), [archive], "SUMS.txt")
        expect("sums line format", lines[0].endswith(" *t.zip") and len(lines[0].split(" ")[0]) == 64)
        tree = {}
        (Path(folder) / "sub").mkdir()
        (Path(folder) / "sub" / "x.txt").write_text("x")
        add_tree(tree, Path(folder) / "sub", "top/sub")
        expect("add_tree names", list(tree) == ["top/sub/x.txt"])
        shaders = Path(folder) / "Shaders"
        shaders.mkdir()

        for name in ("A.VSMain.spv", "B.hlsli", "compile_shaders.stamp", "compile_shaders.outputs", "A.VSMain.dxil.part"):
            (shaders / name).write_bytes(b"x")

        tree = {}
        add_tree(tree, shaders, "top/Shaders")
        expect("add_tree leaves out the shader build's bookkeeping", sorted(tree) == ["top/Shaders/A.VSMain.spv", "top/Shaders/B.hlsli"])
        leak = Path(folder) / "leak.txt"

        for text in (
            "dxc C:\\VulkanSDK\\Bin\\dxc.exe",
            "include d:/work/repo/Source",
            '{"environment": "C:\\\\work\\\\sky.hdr"}',
            "file:///C:/work/a.mtlx",
            "built in /home/builder/repo",
            "file:///home/builder/a.mtlx",
            "include /Users/builder/repo",
        ):
            leak.write_text("first line\n" + text + "\n", encoding="utf-8")

            for write, packed_path in ((write_zip, archive), (write_tar, tar)):
                try:
                    write(packed_path, "top", {"top/leak.txt": leak}, "readme")
                    expect(f"{write.__name__} stops on {text!r}", False)
                except PackagingError as error:
                    expect(f"the message names the file and line of {text!r}", "top/leak.txt:2" in str(error))

        for text in (
            "see https://example.com/home/page and http://example.com/Users/list",
            "Assets/Users/readme.txt and ./home/a",
            "a folder such as /home/<name>/",
            "// ratio a:b, 1:/2, label:\\n",
        ):
            leak.write_text(text, encoding="utf-8")

            try:
                write_zip(archive, "top", {"top/leak.txt": leak}, "readme")
            except PackagingError:
                expect(f"{text!r} is not an absolute path", False)

        leak.write_bytes(b"\0 C:\\work\\a")

        try:
            write_zip(archive, "top", {"top/leak.bin": leak}, "readme")
        except PackagingError:
            expect("a binary file is not read as text", False)

        checkout = Path(folder) / "checkout"  # stands for a checkout with its submodules, which this one may lack

        for _archive_name, relative in notice_files():
            (checkout / relative).parent.mkdir(parents=True, exist_ok=True)
            (checkout / relative).write_text("licence")

        notices = {}
        add_notices(notices, "top", root=checkout)
        expect("the licence and the notices are packed", {"top/LICENSE.txt", "top/THIRD_PARTY_NOTICES.md"} <= set(notices))
        expect("the text of a submodule is packed", "top/licences/sdl/LICENSE.txt" in notices)
        expect("every licence text is packed", len(notices) == len(NOTICE_FILES) + len(LICENCE_TEXTS))

        for missing in ("LICENSE", "ThirdParty/sdl/LICENSE.txt"):
            (checkout / missing).unlink()

            try:
                add_notices({}, "top", root=checkout)
                expect(f"packing stops without {missing}", False)
            except PackagingError as error:
                expect(f"the message names {missing}", Path(missing).name in str(error))

            (checkout / missing).write_text("licence")

    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        samples = base / "Samples"
        samples.mkdir()

        try:
            validate_samples(samples)
            expect("fewer than three samples fails", False)
        except PackagingError:
            expect("fewer than three samples fails", True)

        for index in range(3):
            (samples / f"{index}.prismdoc").write_text('{"m_Type":"doc","m_Version":1}', encoding="utf-8")

        expect("three valid samples pass", len(validate_samples(samples)) == 3)
        broken = samples / "0.prismdoc"
        broken.write_text("not json", encoding="utf-8")

        try:
            validate_samples(samples)
            expect("invalid sample JSON fails", False)
        except PackagingError:
            expect("invalid sample JSON fails", True)

        broken.write_text('{"m_Type":"doc","m_Version":1,"path":"C:/model.glb"}', encoding="utf-8")

        try:
            validate_samples(samples)
            expect("absolute path in sample fails", False)
        except PackagingError:
            expect("absolute path in sample fails", True)

        samples_fail = base / "SamplesWithUndo"
        samples_fail.mkdir()

        for index in range(3):
            (samples_fail / f"{index}{SAMPLE_SUFFIX}").write_text('{"m_Type":"doc","m_Version":1}', encoding="utf-8")

        packed_samples = {}
        add_samples(packed_samples, "top", samples_fail)
        expect("three samples are packed", sorted(packed_samples) == [f"top/Samples/{i}{SAMPLE_SUFFIX}" for i in range(3)])
        (samples_fail / f"0{SAMPLE_SUFFIX}.undo").write_text("x", encoding="utf-8")

        try:
            add_samples({}, "top", samples_fail)
            expect("a .undo file in Samples/ stops the packing", False)
        except PackagingError as error:
            expect("the message names the .undo file", ".undo" in str(error))

    selftest_linux_editor(expect)
    selftest_guide(expect)
    selftest_sample_paths(expect)
    selftest_extension(expect)
    selftest_programs(expect)
    selftest_runtime(expect)
    selftest_smoke(expect)

    commands = []

    def failing_run(command, cwd, **_options):
        commands.append([str(part) for part in command])

        if "msvc-release" in commands[-1]:
            raise PackagingError("the build failed")

    with (
        mock.patch.dict(globals(), run=failing_run, under_msvc=list, require_shader_compiler=lambda: None),
        mock.patch.object(shutil, "which", return_value="npm"),
    ):
        try:
            build_all(tools_only=False)
            expect("a failed build stops the packaging", False)
        except PackagingError as error:
            expect("the message of a failed build is kept", str(error) == "the build failed")

    expect("a failed build gives the developer tree its selftest back", "-DENGINE_EDITOR_SELFTEST=ON" in commands[-1])
    commands.clear()

    with mock.patch.dict(globals(), run=failing_run, IS_WINDOWS=False):
        build_tool("Tools/Lint", "msvc")

    expect("the Linux tools are linked statically", "-DCMAKE_EXE_LINKER_FLAGS=-static" in commands[0])
    third_party = ROOT / "ThirdParty"
    expect("ThirdParty/ is there (git submodule update --init)", third_party.is_dir())
    bundled = [path.name for path in third_party.iterdir() if path.is_dir()] if third_party.is_dir() else []

    for library in libraries_without_licence(bundled):
        expect(f"ThirdParty/{library} has a licence text in LICENCE_TEXTS", False)

    expect("a new library without a licence text is found", libraries_without_licence(["zstd", "new_library"]) == ["new_library"])
    expect("dxcompiler.dll and dxil.dll are packed", set(SHADER_DLLS) == {"dxcompiler.dll", "dxil.dll"})

    with tempfile.TemporaryDirectory() as folder:
        bin_dir = Path(folder)

        for name in ("dxcompiler.dll", "SDL3d.dll", "dxil.dll"):
            (bin_dir / name).write_bytes(b"x")

        packed, left_out = split_runtime_dlls(bin_dir)
        expect("only the listed DLLs are packed", [dll.name for dll in packed] == ["dxcompiler.dll", "dxil.dll"])
        expect("an archive name is found whatever its case", has_entry({"top/DXCOMPILER.DLL": 1}, "top/dxcompiler.dll"))
        expect("another name is not", not has_entry({"top/DXCOMPILER.DLL": 1}, "top/dxil.dll"))
        expect("a stale SDL3d.dll is left out", [dll.name for dll in left_out] == ["SDL3d.dll"])
        tool_name = "PrismLabLint" + EXE
        release = tool_build_folder("Tools/Lint", "msvc", bin_dir) / ("Release" if IS_WINDOWS else "") / tool_name

        for tool, mtime in ((bin_dir / "Tools" / "Lint" / "Build" / "GCC" / tool_name, 2000), (release, 1000)):
            tool.parent.mkdir(parents=True, exist_ok=True)
            tool.write_bytes(b"x")
            os.utime(tool, (mtime, mtime))

        expect("a newer stray gcc build is not picked", find_tool("Tools/Lint", "PrismLabLint", "msvc", bin_dir) == release)

    with tempfile.TemporaryDirectory() as folder:
        program = Path(folder) / "program.bin"
        program.write_bytes(b"\0Source/Core/A.cpp\0")
        refuse_build_paths(program, root=Path(folder) / "checkout")
        program.write_bytes(b"\0" + str(Path(folder) / "checkout" / "Source" / "A.cpp").encode() + b"\0")

        try:
            refuse_build_paths(program, root=Path(folder) / "checkout")
            expect("a program that names its build folder is not packed", False)
        except PackagingError as error:
            expect("the message names the program", "program.bin" in str(error))

    expect("clean PATH has no repository", str(ROOT) not in clean_environment()["PATH"])
    build_commands = []

    with (
        mock.patch.object(subprocess, "run", return_value=subprocess.CompletedProcess([], 1, "", "no DXC found: set VULKAN_SDK\n")),
        mock.patch.dict(globals(), run=lambda *args: build_commands.append(args)),
    ):
        try:
            build_all(tools_only=False)
            expect("the editor is not packed without a shader compiler", False)
        except PackagingError as error:
            expect("the message of the compiler check is kept", str(error) == "no DXC found: set VULKAN_SDK")

    expect("a missing shader compiler is found before anything is built", not build_commands)

    for failure in failures:
        print("FAIL:", failure)

    print("package_release selftest:", "FAIL" if failures else "ok")

    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description="Build the Release programs and pack the user archives (see the top of this file).")
    parser.add_argument("--out", default="Dist", help="output folder (default Dist, git-ignored)")
    parser.add_argument("--skip-build", action="store_true", help="pack the existing Release builds without building")
    parser.add_argument("--tools-only", action="store_true", help="only the tools archive")
    parser.add_argument("--smoke-test", action="store_true", help="unpack into a clean temp folder and run the programs from there")
    parser.add_argument("--sums-name", default="SHA256SUMS.txt", help="checksum file name (default SHA256SUMS.txt)")
    parser.add_argument("--selftest", action="store_true", help="check the helpers; builds nothing")
    arguments = parser.parse_args()

    if arguments.selftest:
        return selftest()

    tools_only = arguments.tools_only
    out = Path(arguments.out)
    out = out if out.is_absolute() else ROOT / out

    try:
        if not arguments.skip_build:
            build_all(tools_only)

        out.mkdir(parents=True, exist_ok=True)
        archives = {}
        extension = None

        if IS_WINDOWS and not tools_only:
            extension = pack_extension(out)
            validate_extension(extension)

        top, entries = tools_entries(extension)
        readme = tools_readme(tool_common.project_version(), PLATFORM, arguments.sums_name)

        archives["tools"] = write_archive(out, top, entries, readme)

        if not tools_only:
            top, entries = editor_entries(extension)
            archives["editor"] = write_archive(out, top, entries, editor_readme(tool_common.project_version(), arguments.sums_name))

        for path in archives.values():
            say(f"wrote {path}  ({path.stat().st_size / 1e6:.1f} MB)")

        checksum_files = [*archives.values()]

        if extension is not None:
            checksum_files.append(extension)

        for line in write_sums(out, checksum_files, arguments.sums_name):
            say(line)

        if arguments.smoke_test:
            smoke_test(archives, extension)
    except PackagingError as error:
        print(f"package_release: FAILED: {error}", file=sys.stderr)

        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
