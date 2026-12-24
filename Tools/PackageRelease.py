# Tools/PackageRelease.py
# Builds the Release programs and packs them into the archives a user downloads (Docs/TESTING.md), then proves they run from a clean folder.
"""Usage: python -IB Tools/PackageRelease.py --out dist --smoke-test
       python -IB Tools/PackageRelease.py --out dist --skip-build        pack what is already built (Release)
       python -IB Tools/PackageRelease.py --out dist --tools-only        only the tools archive (the Linux release job)
       python -IB Tools/PackageRelease.py --selftest                     checks the helpers below; builds and packs nothing

Windows x64 writes
    <out>/prismlab-tools-win-x64.zip    prismlab_lint.exe, codeformat.exe, metagen.exe, README.txt, LICENSE.txt, THIRD_PARTY_NOTICES.md,
                                        licences/
    <out>/prismlab-editor-win-x64.zip   prismlab_editor.exe, prismlab_cli.exe, the DLLs built next to them (SDL3.dll, dxcompiler.dll,
                                        dxil.dll when the build or the SDKs have them), fonts/, tours/, shaders, Assets/, Examples/,
                                        README.txt, LICENSE.txt, THIRD_PARTY_NOTICES.md, licences/
Linux x64 writes <out>/prismlab-tools-linux-x64.tar.gz (the same three tools and files); the editor is Windows only here.
Every archive carries the repository's LICENSE, Docs/THIRD_PARTY_NOTICES.md and, below licences/, the licence text of every bundled
library (LICENCE_TEXTS): most licences ask for their text beside a binary. Packing fails when one of them is missing.
dxil.dll (the DXIL signer) is packed beside the editor when found, so a machine without a Windows SDK still signs live DXIL.
Both write <out>/SHA256SUMS.txt (name it with --sums-name when two machines upload to one release).

The builds are the repository's own: Tools/Lint, Tools/CodeFormat/Formatter and Tools/Metagen from their folders (tests off), and
the msvc-release preset of the root for the editor, all Release, incremental (a second run builds nothing). On Windows they run
through Tools/Toolchains.py, which finds Visual Studio. --skip-build packs the existing Release outputs and fails when one is missing.

--smoke-test unpacks every archive into a new folder below the system temp folder (outside the repository), and runs the programs
from there with a PATH of the Windows folders only, so a DLL found through the developer PATH, a build folder or the repository
cannot hide a missing file: prismlab_lint --version --root . (it looks for a repository first and exits 2 without --root), codeformat --help, metagen --help, prismlab_editor --smoke --scene material (the packaged editor has no --selftest: ENGINE_EDITOR_SELFTEST=OFF).
(codeformat has no --version; --help is its cheapest run that proves the program starts.)
Exit codes: 0 packed (and the smoke test passed), 1 a step failed, 2 bad usage."""

import argparse
import gzip
import hashlib
import io
import os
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
import CheckBuildPaths  # noqa: E402
import ToolCommon as tool_common  # noqa: E402

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

IS_WINDOWS = os.name == "nt"
EXE = ".exe" if IS_WINDOWS else ""
PLATFORM = "win-x64" if IS_WINDOWS else "linux-x64"
BUILD_TIMEOUT_SECONDS = 3 * 60 * 60  # a cold editor build
COMPILER_CHECK_TIMEOUT_SECONDS = 180  # Tools/CompileShaders.py compiles one small shader
MISSING_DLL_EXIT_CODE = 0xC0000135  # STATUS_DLL_NOT_FOUND as Windows reports it
SMOKE_TIMEOUT_SECONDS = 120  # the headless smoke run
RUNTIME_DLL_SUFFIX = ".dll"
GPU_SKIP_EXIT_CODE = 77  # CTest's convention in this repository: no GPU or shaders here, not a failure
# Optional runtime files of the editor: copied when found (build folder, then the SDKs), reported when not.
OPTIONAL_DLLS = ("dxcompiler.dll", "dxil.dll")
# Licence files every archive carries: (name in the archive, path below the root).
NOTICE_FILES = (("LICENSE.txt", "LICENSE"), ("THIRD_PARTY_NOTICES.md", "Docs/THIRD_PARTY_NOTICES.md"))
# Licence texts of the bundled libraries and of the code that some of them carry, paths below ThirdParty/; packed as
# licences/<the same path>.
LICENCE_FOLDER = "licences"
LICENCE_TEXTS = (
    "astcenc/LICENSE.txt",
    "bc7enc_rdo/LICENSE",
    "cgltf/LICENSE",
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
FOLDERS_NOT_SHIPPED = ("doctest", "patches")
# Run order of the smoke test: (archive key, program, arguments).
SMOKE_RUNS = (
    ("tools", "prismlab_lint" + EXE, ["--version", "--root", "."]),  # without --root it looks for a repository and exits 2
    ("tools", "codeformat" + EXE, ["--help"]),
    ("tools", "metagen" + EXE, ["--help"]),
    ("editor", "prismlab_editor" + EXE, ["--smoke", "--scene", "material"]),
)

TOOLS = (  # (folder below the root, Windows preset, program); Linux configures directly (the folders' presets differ: Formatter has no gcc one)
    ("Tools/Lint", "msvc", "prismlab_lint"),
    ("Tools/CodeFormat/Formatter", "msvc", "codeformat"),
    ("Tools/Metagen", "msvc", "metagen"),
)
LINUX_BUILD_FOLDER = "build/linux-release"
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
TOOL_TEST_OPTIONS = ("-DPRISMLINT_BUILD_TESTS=OFF", "-DCODEFORMAT_BUILD_TESTS=OFF", "-DMETAGEN_BUILD_TESTS=OFF")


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
        run(under_msvc(["cmake", "--preset", windows_preset, *TOOL_TEST_OPTIONS]), ROOT / folder)
        run(under_msvc(["cmake", "--build", "--preset", windows_preset]), ROOT / folder)
        return
    build = ROOT / folder / LINUX_BUILD_FOLDER
    # Linked statically: a program built on this machine's glibc and libstdc++ would not start on an older system.
    options = ["-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_EXE_LINKER_FLAGS=-static", *TOOL_TEST_OPTIONS]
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
        try:
            run(under_msvc(["cmake", "--preset", "msvc", *EDITOR_OPTIONS]), ROOT)
            run(under_msvc(["cmake", "--build", "--preset", "msvc-release"]), ROOT)
        finally:
            # build/msvc is the developer tree too: give it its selftest back, also after a failed or interrupted build (a
            # configure only, nothing is rebuilt here).
            run(under_msvc(["cmake", "--preset", "msvc", "-DENGINE_EDITOR_SELFTEST=ON"]), ROOT)


def is_debug_path(path):
    """True when a folder of `path` is named Debug (any case): a Debug build must never be packed."""
    return any(part.lower() == "debug" for part in Path(path).parts)


def tool_build_folder(folder, windows_preset, root=ROOT):
    """The one build tree of a tool that build_tool fills: build/<preset> on Windows, LINUX_BUILD_FOLDER elsewhere. A stray tree of
    another compiler (build/gcc, build/clang-cl) beside it is never packed."""
    return root / folder / ("build/" + windows_preset if IS_WINDOWS else LINUX_BUILD_FOLDER)


def find_tool(folder, program, windows_preset, root=ROOT):
    """The exact Release output of the build configured by build_tool."""
    name = program + EXE
    build = tool_build_folder(folder, windows_preset, root)
    found = build / "Release" / name if IS_WINDOWS else build / name
    if not found.is_file():
        raise PackagingError(f"{name} not found: build {folder} (Release) or run without --skip-build")
    return found


def editor_bin_dir():
    """Folder of the Release editor build: build/msvc/bin/Release (CMAKE_RUNTIME_OUTPUT_DIRECTORY of the root CMakeLists.txt)."""
    folder = ROOT / "build" / "msvc" / "bin" / "Release"
    if is_debug_path(folder):
        raise PackagingError(f"{folder} is a Debug path")
    if not (folder / ("prismlab_editor" + EXE)).is_file():
        raise PackagingError(f"{folder / ('prismlab_editor' + EXE)} not found: build the msvc-release preset or run without --skip-build")
    return folder


def find_sdk_dll(name):
    """dxcompiler.dll / dxil.dll from the Vulkan SDK (VULKAN_SDK/Bin), else the newest Windows SDK; None when neither has it."""
    candidates = []
    vulkan = os.environ.get("VULKAN_SDK")
    if vulkan:
        candidates.append(Path(vulkan) / "Bin" / name)
    program_files = os.environ.get("ProgramFiles(x86)") or os.environ.get("ProgramFiles")
    if program_files:
        candidates += sorted((Path(program_files) / "Windows Kits" / "10" / "bin").glob("*/x64/" + name), reverse=True)
    return next((path for path in candidates if path.is_file()), None)


def add_tree(entries, source_folder, archive_folder):
    """Add every file below source_folder as archive_folder/<relative path>, except the build's bookkeeping."""
    for path in sorted(source_folder.rglob("*")):
        is_bookkeeping = path.name in BOOKKEEPING_FILE_NAMES or path.suffix in BOOKKEEPING_SUFFIXES
        if path.is_file() and not is_bookkeeping:
            entries[(Path(archive_folder) / path.relative_to(source_folder)).as_posix()] = path


TOOLS_README = """PrismLab tools {version} ({platform})
=================================

prismlab_lint{exe}   the repository lint rules (Tools/lint_rules.toml)   prismlab_lint --help
codeformat{exe}      the C++/HLSL formatter (.codeformat)                codeformat --help
metagen{exe}         reflection and table code generator                 metagen --help

Run them from a PrismLab checkout (they read its .codeformat, lint_rules.toml and sources), or point them at any folder.
Nothing is installed: the programs are standalone, put this folder on PATH if you like.
LICENSE.txt is the licence of these programs; THIRD_PARTY_NOTICES.md lists the third-party code of PrismLab, licences/ holds its licence texts.
"""

TOOLS_README_LINUX = """Linux: x86-64. The programs are statically linked, so they need no particular glibc or libstdc++ version.
Check the download, beside the archive:  sha256sum -c {sums}
"""

TOOLS_README_WINDOWS = """If a program reports a missing VCRUNTIME140.dll or MSVCP140.dll, install the Microsoft Visual C++ Redistributable 2015-2022 (x64):
https://aka.ms/vs/17/release/vc_redist.x64.exe
Check the download with {sums}:  certutil -hashfile <archive> SHA256   (PowerShell: Get-FileHash <archive>)
"""

EDITOR_README = """PrismLab editor {version} (win-x64)

prismlab_editor.exe   the node-graph material editor (SDL3 + ImGui)   double-click, or: prismlab_editor.exe --help
prismlab_cli.exe      the command line tool (headless)                prismlab_cli.exe --version
Assets/ Examples/     sample models, environments and .mtlx materials
fonts/ tours/         read by the editor from beside the executable; keep them next to it

Requires the Microsoft Visual C++ Redistributable 2015-2022 (x64), https://aka.ms/vs/17/release/vc_redist.x64.exe, when VCRUNTIME140.dll
or MSVCP140.dll is reported missing. Keep the DLLs next to the executables. Check the editor without a window:  prismlab_editor.exe --smoke --scene material
The editor draws with Vulkan 1.3 when the GPU has it, else through an SDL renderer (Docs/RUNNING.md, --renderer).
dxcompiler.dll and dxil.dll compile and sign live materials for Direct3D 12; an installed Windows SDK's dxil.dll is used first.
LICENSE.txt is the licence of PrismLab; THIRD_PARTY_NOTICES.md lists the libraries, fonts and assets it includes,
licences/ holds the licence texts of the libraries and fonts.
Check the download with SHA256SUMS.txt:  Get-FileHash <archive> -Algorithm SHA256
"""


def tools_readme(version, platform, sums_name):
    """README.txt of the tools archive of `platform` (win-x64 or linux-x64), whose checksums are in `sums_name`."""
    is_windows = platform.startswith("win")
    template = TOOLS_README + (TOOLS_README_WINDOWS if is_windows else TOOLS_README_LINUX)
    return template.format(version=version, platform=platform, exe=".exe" if is_windows else "", sums=sums_name)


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


def tools_entries():
    top = f"prismlab-tools-{PLATFORM}"
    entries = {}
    for folder, windows_preset, program in TOOLS:
        entries[f"{top}/{program}{EXE}"] = find_tool(folder, program, windows_preset)
    add_notices(entries, top)
    return top, entries


def has_entry(entries, key):
    """True when `entries` holds `key`, names compared without case: DXCOMPILER.DLL and dxcompiler.dll collide when a zip is extracted on Windows."""
    return key.lower() in {entry.lower() for entry in entries}


def split_runtime_dlls(bin_dir):
    """(DLLs of `bin_dir` that are packed, DLLs that are left out). Only the names of OPTIONAL_DLLS travel: the desktop editor links
    SDL statically, so any other DLL (a stale SDL3d.dll of a Debug build, say) is a leftover, not a runtime file."""
    wanted = {name.lower() for name in OPTIONAL_DLLS}
    found = sorted(bin_dir.glob("*" + RUNTIME_DLL_SUFFIX))
    return [dll for dll in found if dll.name.lower() in wanted], [dll for dll in found if dll.name.lower() not in wanted]


def refuse_build_paths(program, root=None):
    """Raises PackagingError when `program` names the folder it was built from (Tools/CheckBuildPaths.py)."""
    found = CheckBuildPaths.paths_in(program.read_bytes(), root or ROOT)
    if found:
        raise PackagingError(f"{program.name} names the folder it was built from, {len(found)} path(s), first: {found[0]}")


def editor_entries():
    top = f"prismlab-editor-{PLATFORM}"
    bin_dir = editor_bin_dir()
    entries = {}
    for program in ("prismlab_editor", "prismlab_cli"):
        path = bin_dir / (program + EXE)
        if not path.is_file():
            raise PackagingError(f"{path} not found")
        refuse_build_paths(path)
        entries[f"{top}/{path.name}"] = path
    packed, left_out = split_runtime_dlls(bin_dir)
    for dll in packed:
        entries[f"{top}/{dll.name}"] = dll
    for dll in left_out:
        say(f"note: {dll.name} beside the editor is not packed (a stale or Debug file; the smoke run fails if the editor needs it)")
    for name in OPTIONAL_DLLS:
        if not has_entry(entries, f"{top}/{name}"):
            found = find_sdk_dll(name)
            if found:
                entries[f"{top}/{name}"] = found
            else:
                say(f"note: {name} is not in the build or the SDKs; the editor package goes without it")
    for sub in sorted(p for p in bin_dir.iterdir() if p.is_dir()):  # fonts, tours, shaders: whatever the build put beside the exe
        add_tree(entries, sub, f"{top}/{sub.name}")
    for folder in ("Assets", "Examples"):
        add_tree(entries, ROOT / folder, f"{top}/{folder}")
    add_notices(entries, top)
    prefix = f"{top}/shaders/".lower()  # Windows folders are case-insensitive
    if not any(name.lower().startswith(prefix) and name.lower().endswith(SHADER_BLOB_SUFFIXES) for name in entries):
        raise PackagingError(
            f"no compiled shaders ({' / '.join(SHADER_BLOB_SUFFIXES)}) in {bin_dir / 'shaders'}: build the msvc-release preset "
            "(shader compilation needs the Vulkan SDK or dxc); raw HLSL sources are never substituted"
        )
    return top, entries


def archive_mode(name):
    executable_names = {program + EXE for _, _, program in TOOLS} | {"prismlab_editor.exe", "prismlab_cli.exe"}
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
                    with path.open("rb") as source:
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
                    info.size = path.stat().st_size
                    with path.open("rb") as source:
                        packed.addfile(info, source)
                else:
                    data = readme.encode("utf-8")
                    info.mode = 0o644
                    info.size = len(data)
                    packed.addfile(info, io.BytesIO(data))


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


def smoke_test(archives):
    """Unpack into a new temp folder outside the repository and run SMOKE_RUNS from there. Raises PackagingError on a failure."""
    scratch = Path(tempfile.mkdtemp(prefix="prismlab-smoke-"))
    try:
        if ROOT in scratch.resolve().parents or scratch.resolve() == ROOT:
            raise PackagingError(f"smoke folder {scratch} is inside the repository")
        say(f"smoke test folder: {scratch}")
        folders = {key: unpack(path, scratch / key) for key, path in archives.items()}
        for key, folder in folders.items():
            for archive_name, _relative in notice_files():
                if not (folder / archive_name).is_file():
                    raise PackagingError(f"smoke: {archive_name} is not in the {key} archive")
        for key, program, arguments in SMOKE_RUNS:
            if key not in folders:
                continue
            exe = folders[key] / program
            if not exe.is_file():
                raise PackagingError(f"smoke: {program} is not in the {key} archive")
            say(f"smoke: {program} {' '.join(arguments)}")
            try:
                completed = subprocess.run(
                    [str(exe), *arguments],
                    cwd=str(folders[key]),
                    env=clean_environment(),
                    capture_output=True,
                    text=True,
                    errors="replace",
                    timeout=SMOKE_TIMEOUT_SECONDS,
                )
            except (OSError, subprocess.TimeoutExpired) as error:
                raise PackagingError(f"smoke: {program}: {error}") from error
            text = (completed.stdout + completed.stderr).strip()
            say("    " + (text.splitlines()[-1] if text else "(no output)") + f"   [exit {completed.returncode}]")
            if completed.returncode not in (0, GPU_SKIP_EXIT_CODE):
                missing = " (a DLL is missing)" if completed.returncode & 0xFFFFFFFF == MISSING_DLL_EXIT_CODE else ""
                raise PackagingError(
                    f"smoke: {program} exited {completed.returncode}{missing}\n{text[-1500:]}"
                )  # 0xC0000135 names the DLL case
        say("smoke test PASS")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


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
    expect("the Windows readme names the programs", "prismlab_lint.exe " in windows_readme)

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
        shaders = Path(folder) / "shaders"
        shaders.mkdir()
        for name in ("A.VSMain.spv", "B.hlsli", "compile_shaders.stamp", "compile_shaders.outputs", "A.VSMain.dxil.part"):
            (shaders / name).write_bytes(b"x")
        tree = {}
        add_tree(tree, shaders, "top/shaders")
        expect("add_tree leaves out the shader build's bookkeeping", sorted(tree) == ["top/shaders/A.VSMain.spv", "top/shaders/B.hlsli"])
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
    commands = []

    def failing_run(command, cwd, **_options):
        commands.append([str(part) for part in command])
        if "msvc-release" in commands[-1]:
            raise PackagingError("the build failed")

    with mock.patch.dict(globals(), run=failing_run, under_msvc=list):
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
    bundled = [path.name for path in (ROOT / "ThirdParty").iterdir() if path.is_dir()]
    expect(f"a licence text for each of {libraries_without_licence(bundled)}", not libraries_without_licence(bundled))
    expect("a new library without a licence text is found", libraries_without_licence(["zstd", "new_library"]) == ["new_library"])
    expect("dxcompiler.dll and dxil.dll are packed when found", set(OPTIONAL_DLLS) == {"dxcompiler.dll", "dxil.dll"})
    with tempfile.TemporaryDirectory() as folder:
        bin_dir = Path(folder)
        for name in ("dxcompiler.dll", "SDL3d.dll", "dxil.dll"):
            (bin_dir / name).write_bytes(b"x")
        packed, left_out = split_runtime_dlls(bin_dir)
        expect("only the listed DLLs are packed", [dll.name for dll in packed] == ["dxcompiler.dll", "dxil.dll"])
        expect("an archive name is found whatever its case", has_entry({"top/DXCOMPILER.DLL": 1}, "top/dxcompiler.dll"))
        expect("another name is not", not has_entry({"top/DXCOMPILER.DLL": 1}, "top/dxil.dll"))
        expect("a stale SDL3d.dll is left out", [dll.name for dll in left_out] == ["SDL3d.dll"])
        tool_name = "prismlab_lint" + EXE
        release = tool_build_folder("Tools/Lint", "msvc", bin_dir) / ("Release" if IS_WINDOWS else "") / tool_name
        for tool, mtime in ((bin_dir / "Tools" / "Lint" / "build" / "gcc" / tool_name, 2000), (release, 1000)):
            tool.parent.mkdir(parents=True, exist_ok=True)
            tool.write_bytes(b"x")
            os.utime(tool, (mtime, mtime))
        expect("a newer stray gcc build is not picked", find_tool("Tools/Lint", "prismlab_lint", "msvc", bin_dir) == release)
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
        mock.patch.dict(os.environ, clean_environment(), clear=True),
        mock.patch.dict(globals(), run=lambda *args: build_commands.append(args)),
    ):
        try:
            build_all(tools_only=False)
            expect("the editor is not packed without a shader compiler", False)
        except PackagingError as error:
            expect("the message says what to install", "VULKAN_SDK" in str(error))
    expect("a missing shader compiler is found before anything is built", not build_commands)
    for failure in failures:
        print("FAIL:", failure)
    print("package_release selftest:", "FAIL" if failures else "ok")
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description="Build the Release programs and pack the user archives (see the top of this file).")
    parser.add_argument("--out", default="dist", help="output folder (default dist, git-ignored)")
    parser.add_argument("--skip-build", action="store_true", help="pack the existing Release builds without building")
    parser.add_argument("--tools-only", action="store_true", help="only the tools archive (always so on Linux)")
    parser.add_argument("--smoke-test", action="store_true", help="unpack into a clean temp folder and run the programs from there")
    parser.add_argument("--sums-name", default="SHA256SUMS.txt", help="checksum file name (default SHA256SUMS.txt)")
    parser.add_argument("--selftest", action="store_true", help="check the helpers; builds nothing")
    arguments = parser.parse_args()
    if arguments.selftest:
        return selftest()
    tools_only = arguments.tools_only or not IS_WINDOWS
    out = Path(arguments.out)
    out = out if out.is_absolute() else ROOT / out
    try:
        if not arguments.skip_build:
            build_all(tools_only)
        out.mkdir(parents=True, exist_ok=True)
        archives = {}
        top, entries = tools_entries()
        readme = tools_readme(tool_common.project_version(), PLATFORM, arguments.sums_name)
        if IS_WINDOWS:
            archives["tools"] = out / f"{top}.zip"
            write_zip(archives["tools"], top, entries, readme)
        else:
            archives["tools"] = out / f"{top}.tar.gz"
            write_tar(archives["tools"], top, entries, readme)
        if not tools_only:
            top, entries = editor_entries()
            archives["editor"] = out / f"{top}.zip"
            write_zip(archives["editor"], top, entries, EDITOR_README.format(version=tool_common.project_version()))
        for path in archives.values():
            say(f"wrote {path}  ({path.stat().st_size / 1e6:.1f} MB)")
        for line in write_sums(out, archives.values(), arguments.sums_name):
            say(line)
        if arguments.smoke_test:
            smoke_test(archives)
    except PackagingError as error:
        print(f"package_release: FAILED: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
