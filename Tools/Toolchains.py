# Tools/Toolchains.py
# Finds the compilers behind the CMake presets on the build host and runs commands inside their environment.
"""Usage:
  python -I Tools/Toolchains.py list                      table of presets: found or missing, and where
  python -I Tools/Toolchains.py run <preset> -- <command>  run a command in the preset's environment (PATH, MSVC, WSL)
  python -I Tools/Toolchains.py host-metagen              build Tools/Metagen for this machine; prints its path
  python -I Tools/Toolchains.py build-tools               build the tools into Tools/Bin
  python -I Tools/Toolchains.py selftest                  checks this script's own judgements

Commands:
  build-tools
      Builds Metagen, PrismLabLint and CodeFormat (Release).
      Each only when the copy there was built from other sources. A clean of Build/ keeps them.

  selftest
      Checks the stale-cache test (foreign_cache_tools) on synthetic cache text, the quoting for cmd and the host tool copy.

Presets:
  - window: MinGW GCC + Ninja + ccache.
  - msvc, clang-cl.
  - clang: clang++ with the MSVC libraries.
  - zig.
  - android-arm64 and android-x86_64: NDK, native build only. The APK is Tools/Android.py.
  - ohos-arm64 and ohos-x86_64: OpenHarmony/HarmonyOS, native build only.
  - linux-gcc, linux-clang: WSL.

Cross builds (android-*, ohos-*):
  They generate their reflection code with a metagen built for the build host.
      LLVM cross builds take a host llvm-tblgen the same way (LLVM_TABLEGEN, https://llvm.org/docs/CMake.html).

  `run` with a cross preset and Tools/Check.py build that metagen first.
      It is built in Build/HostTools/Metagen, then copied to Tools/Bin.
      The copy is passed to CMake as METAGEN_EXECUTABLE through the environment variable PRISMLAB_HOST_METAGEN.
      The cross presets read it. Without it the configure stops (Source/Reflect/Cmake/MetagenTool.cmake).

  The copy keeps the permission bits of the built program, so a Linux host can run it.

Commands through cmd:
  A command that runs through Tools/VSDev.cmd is read by cmd.
  So an argument holding ^ & | < > ( or ) is put in double quotes (a test regex keeps its ^).

Time limit:
  A command over its time limit, or interrupted, is killed with everything it started.
      - Windows: `taskkill /T`.
      - Elsewhere: it runs in a session of its own. Its process group and every descendant `ps` lists are killed.

Finding compilers:
  Committed presets name compilers only (gcc, clang++, zig). Nothing machine specific is written into the repository.
  No drive letter is written in this file.

  Where a compiler lives is resolved here, in this order:
      - An environment variable.
      - The per-user file CMakeUserPresets.json.
      - PATH.
      - The folder the vendor's own installer uses (%ProgramFiles%/LLVM, %ChocolateyInstall%/bin).

  ToolCommon.py copies the "prismlab-local" environment of CMakeUserPresets.json into the missing variables.
      Example and the full list: CMakeUserPresets.example.json, Docs/BUILDING.md.

Variables to set:
  MINGW_ROOT
      Folder with bin/gcc.exe (MinGW-w64).

  ZIG_ROOT
      Folder with zig.exe.

  LLVM_ROOT
      Folder with bin/clang++.exe.

  CCACHE
      Path of ccache.exe.

  PRISMLAB_WSL_DISTRO
      WSL distribution for linux-gcc and linux-clang.

  OHOS_SDK_NATIVE
      The `native` folder of the OpenHarmony/HarmonyOS SDK. It holds build/cmake/ohos.toolchain.cmake.

clang-format:
  find_clang_format is used by Tools/Check.py and Tools/Style/TestGolden.py.
  It comes from LLVM_ROOT/bin, then PATH, then the folder of the clang++ found as above.
  So every formatting step runs the same one.
"""

import functools
import importlib.util
import ntpath
import os
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import NamedTuple

ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

VSDEV = ROOT / "Tools" / "VSDev.cmd"
VS_PIN = ROOT / "Build" / "VSInstall.txt"  # the Visual Studio this build folder uses (find_visual_studio)
# Sanitizer presets (CMakePresets.json, Tools/Sanitize.py): resolved like their plain compilers, never part of "all" (they are slow).
SANITIZER_PRESETS = ("msvc-asan", "linux-clang-asan-ubsan", "linux-clang-tsan")
WINDOWS_PRESETS = ("window", "msvc", "clang-cl", "clang", "zig")  # presets that build Windows executables (.exe, native here)
CROSS_PRESETS = ("android-arm64", "android-x86_64", "ohos-arm64", "ohos-x86_64")  # cross builds: they cannot run what they build
# Time limit of each build step in seconds, for Tools/Check.py and Tools/Sanitize.py: a hung step (a deadlock, a dialog, a stuck
# compiler) would block the whole run for hours.
STEP_TIMEOUT_SECONDS = {"configure": 1800, "build": 5400, "test": 3600, "smoke": 300}

PRESETS = (
    "window",
    "msvc",
    "clang-cl",
    "clang",
    "zig",
    "android-arm64",
    "android-x86_64",
    "ohos-arm64",
    "ohos-x86_64",
    "linux-gcc",
    "linux-clang",
)

# The folder below Build/ of each configure preset. Preset names stay as they are typed on a command line; the folders are
# PascalCase. Every CMakePresets.json names the same folder in its binaryDir (selftest).
PRESET_FOLDERS = {
    "window": "Window",
    "msvc": "MSVC",
    "msvc-asan": "MSVCASan",
    "msvc-unity": "MSVCUnity",
    "clang-cl": "ClangCL",
    "clang": "Clang",
    "zig": "Zig",
    "gcc": "GCC",
    "linux-gcc": "LinuxGCC",
    "linux-clang": "LinuxClang",
    "linux-clang-asan-ubsan": "LinuxClangASanUBSan",
    "linux-clang-fuzz": "LinuxClangFuzz",
    "linux-clang-tsan": "LinuxClangTSan",
    "android-arm64": "AndroidARM64",
    "android-x86_64": "AndroidX86_64",
    "ohos-arm64": "OHOSARM64",
    "ohos-x86_64": "OHOSX86_64",
    "native": "Native",  # HOST_TOOL_PRESETS on a host that is not Windows
}

PRESET_FILES = (
    "CMakePresets.json",
    "Tools/CodeFormat/Formatter/CMakePresets.json",
    "Tools/Lint/CMakePresets.json",
    "Tools/Metagen/CMakePresets.json",
)


def installer_folders(variable, *subfolders):
    """Folders a vendor installer uses below a Windows system folder (variable: ProgramFiles, ChocolateyInstall, ...), taken from
    the environment so a PC with another drive or language gets its own path. Empty when the variable is not set (not Windows)."""

    base = os.environ.get(variable)

    return [Path(base) / sub for sub in subfolders] if base else []


def which_in(name, folders):
    for folder in folders:
        found = shutil.which(name, path=str(folder))

        if found:
            return Path(found)

    return None


def run_quiet(args, **kwargs):
    try:
        return subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", **kwargs)
    except OSError:
        return None


def find_mingw():
    candidates = []

    if os.environ.get("MINGW_ROOT"):
        candidates.append(Path(os.environ["MINGW_ROOT"]) / "bin")

    on_path = shutil.which("gcc")

    if on_path:
        candidates.append(Path(on_path).parent)

    for folder in candidates:
        gcc = shutil.which("gcc", path=str(folder))

        if gcc:
            machine = run_quiet([gcc, "-dumpmachine"])

            if machine and "mingw" in machine.stdout:
                return Path(gcc).parent

    return None


def find_ccache():
    if os.environ.get("CCACHE") and Path(os.environ["CCACHE"]).exists():
        return Path(os.environ["CCACHE"]).parent

    found = shutil.which("ccache") or which_in("ccache", installer_folders("ChocolateyInstall", "bin"))

    return Path(found).parent if found else None


def find_ninja():
    found = shutil.which("ninja")

    return Path(found).parent if found else None


def find_visual_studio(pin=True):
    """The Visual Studio installation every MSVC-family build of this build folder uses. The first one found is written to
    Build/VSInstall.txt and reused while it still exists: without the pin, a lookup that finds no 17.x install (while an
    installer holds it, or after one more Visual Studio appears) falls back to the newest, and one build folder ends up with
    objects of one MSVC linked by another (LNK1236 "corrupt or invalid COFF sections"). If the pinned install
    is gone the search runs again and the new choice is pinned; the stale objects then need `rmdir Build\\MSVC`."""

    pinned = pinned_visual_studio()

    if pinned is not None:
        return pinned

    found = search_visual_studio()

    if found is not None and pin:
        pin_visual_studio(found)

    return found


def pinned_visual_studio():
    try:
        text = VS_PIN.read_text(encoding="utf-8").strip()
    except OSError:
        return None

    path = Path(text) if text else None

    return path if path is not None and (path / "VC" / "Auxiliary" / "Build" / "vcvars64.bat").exists() else None


def pin_visual_studio(install):
    try:
        VS_PIN.parent.mkdir(parents=True, exist_ok=True)
        VS_PIN.write_text(str(install), encoding="utf-8")
    except OSError:
        pass  # an unwritable build folder only costs the pin


VISUAL_STUDIO_2022 = "[17.0,18.0)"  # version ranges of vswhere; an older one cannot build PrismLab
NEWER_VISUAL_STUDIO = "[18.0,)"


def search_visual_studio(versions=(VISUAL_STUDIO_2022, NEWER_VISUAL_STUDIO)):
    program_files = os.environ.get("ProgramFiles(x86)")  # the Visual Studio Installer always puts vswhere here
    vswhere = Path(program_files) / "Microsoft Visual Studio/Installer/vswhere.exe" if program_files else None

    if vswhere is None or not vswhere.exists():
        return None

    for version in versions:
        args = [
            str(vswhere),
            "-products",
            "*",
            "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property",
            "installationPath",
            "-latest",
            "-version",
            version,
        ]

        result = run_quiet(args)

        if result and result.stdout.strip():
            return Path(result.stdout.strip().splitlines()[0])

    return None


def find_llvm(pin=True):
    candidates = []

    if os.environ.get("LLVM_ROOT"):
        candidates.append(Path(os.environ["LLVM_ROOT"]) / "bin")

    install = find_visual_studio(pin)

    if install:
        candidates += [install / "VC/Tools/Llvm/x64/bin", install / "VC/Tools/Llvm/bin"]

    candidates += [folder / "bin" for folder in installer_folders("ProgramFiles", "LLVM")]
    on_path = shutil.which("clang++")

    if on_path:
        candidates.append(Path(on_path).parent)

    for folder in candidates:
        if shutil.which("clang++", path=str(folder)):
            return folder

    return None


def find_clang_format():
    """The clang-format every formatting step runs: $LLVM_ROOT/bin, then PATH, then beside find_llvm()'s clang++; or None."""

    if os.environ.get("LLVM_ROOT"):
        found = which_in("clang-format", [Path(os.environ["LLVM_ROOT"]) / "bin"])

        if found:
            return found

    on_path = shutil.which("clang-format")

    if on_path:
        return Path(on_path)

    llvm = find_llvm()

    return which_in("clang-format", [llvm]) if llvm else None


def find_zig():
    candidates = []

    if os.environ.get("ZIG_ROOT"):
        candidates.append(Path(os.environ["ZIG_ROOT"]))

    on_path = shutil.which("zig")

    if on_path:
        candidates.append(Path(on_path).parent)

    for folder in candidates:
        if shutil.which("zig", path=str(folder)):
            return folder

    return None


def wsl_distro(needs):
    """First WSL distribution (not docker-desktop) that has every program in `needs`; None if there is none."""

    if not shutil.which("wsl"):
        return None

    wanted = os.environ.get("PRISMLAB_WSL_DISTRO")
    listing = run_quiet(["wsl", "-l", "-q"])

    if not listing:
        return None

    names = [n.replace("\x00", "").strip() for n in listing.stdout.splitlines()]

    for name in ([wanted] if wanted else []) + [n for n in names if n and not n.startswith("docker-desktop")]:
        probe = run_quiet(["wsl", "-d", name, "--", "which", *needs])

        if probe and probe.returncode == 0:
            return name

    return None


def wsl_path(path):
    drive, rest = ntpath.splitdrive(str(path))  # ntpath, so a Windows path is read the same on any host
    has_rooted_path = rest.startswith(("\\", "/"))  # C:foo is relative to the current folder of that drive: no /mnt form

    if not (len(drive) == 2 and drive[1] == ":" and has_rooted_path):  # a UNC share or a relative path has no /mnt/<drive> form
        raise ValueError(f"{path} has no drive letter, so it has no /mnt path for WSL")

    return "/mnt/" + drive[0].lower() + rest.replace("\\", "/")


def version_order(path):
    """A sort key that puts ohos10 after ohos9: the numbers of the path compared as numbers, not as text."""

    return [int(part) if part.isdigit() else part for part in re.split(r"(\d+)", str(path))]


def find_ohos():
    """The `native` folder of the OpenHarmony/HarmonyOS SDK, or None."""

    workspace = ROOT.parent
    tooling = workspace / ".tooling"  # optional folder with SDKs beside the checkout

    # A new SDK or command-line-tools version is found by its folder pattern, newest name first, without an edit here.
    sdks = [
        os.environ.get("OHOS_SDK_NATIVE"),
        *sorted(tooling.glob("ohos*/windows/native"), key=version_order, reverse=True),
        *sorted(
            tooling.glob("ohos*/command-line-tools*/command-line-tools/sdk/default/openharmony/native"),
            key=version_order,
            reverse=True,
        ),
    ]

    sdk = next((Path(p) for p in sdks if p and (Path(p) / "build" / "cmake" / "ohos.toolchain.cmake").exists()), None)

    return sdk


MINIMUM_CMAKE = (3, 25)  # version 6 of CMakePresets.json


def cmake_version(text):
    """(major, minor) from the output of `cmake --version`, or None."""

    found = re.search(r"cmake version (\d+)\.(\d+)", text)

    return (int(found[1]), int(found[2])) if found else None


@functools.lru_cache(maxsize=None)
def is_cmake_new_enough(program):
    result = run_quiet([program, "--version"])
    version = cmake_version(result.stdout) if result else None

    return version is not None and version >= MINIMUM_CMAKE


def has_cmake(info):
    """Whether the environment of a found toolchain holds a cmake that reads our presets. Tools/VSDev.cmd also puts the one of Visual
    Studio on PATH; a WSL distribution was already asked for its own. The cmake of an Android SDK (last_path) is too old."""

    if info["wsl"]:
        return True

    programs = [shutil.which("cmake", path=environment({**info, "last_path": []})["PATH"])]

    if info["vsdev"]:
        bundled = Path(info["env"]["PRISMLAB_VSROOT"]) / "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
        programs.append(str(bundled) if bundled.is_file() else None)

    return any(program and is_cmake_new_enough(program) for program in programs)


def with_cmake(info):
    """`info` of a found toolchain, or not found when it has no cmake that is new enough."""

    if info["found"] and not has_cmake(info):
        info.update(found=False, detail=f"CMake {MINIMUM_CMAKE[0]}.{MINIMUM_CMAKE[1]} or newer not found")

    return info


def visual_studio_toolchain(install, path):
    """The toolchain of the compiler of one Visual Studio install."""

    return dict(
        found=True,
        detail=f"Visual Studio {install.name}",
        path=path,
        env={"PRISMLAB_VSROOT": str(install)},
        vsdev=True,
        wsl=None,
    )


def resolve(preset, pin=True):
    """Returns dict: found (bool), detail (str), path (list of folders to put first on PATH), env, vsdev, wsl, and with an Android
    SDK last_path (folders to put last on PATH)."""

    return with_cmake(find_toolchain(preset, pin))


def find_toolchain(preset, pin):
    """resolve() without its look at cmake."""

    info = dict(found=False, detail="", path=[], env={}, vsdev=False, wsl=None)

    if preset == "window":
        mingw, ninja, ccache = find_mingw(), find_ninja(), find_ccache()

        if os.name != "nt":
            info["detail"] = "Windows only"
        elif not mingw:
            info["detail"] = "MinGW-w64 gcc not found (set MINGW_ROOT to its folder, or put gcc on PATH; Docs/BUILDING.md)"
        elif not ninja:
            info["detail"] = "ninja not found"
        else:
            info.update(
                found=True,
                detail=f"gcc {mingw}" + (", ccache" if ccache else ", no ccache"),
                path=[mingw, ninja] + ([ccache] if ccache else []),
                env={"MINGW_ROOT": str(mingw.parent)},
            )
    elif preset in ("msvc", "clang-cl", "clang", "msvc-asan"):
        install = find_visual_studio(pin) if os.name == "nt" else None
        ninja = find_ninja()

        if not install:
            info["detail"] = "Visual Studio C++ tools not found"
        elif not ninja:
            info["detail"] = "ninja not found"
        elif preset == "clang":
            llvm = find_llvm(pin)

            if llvm:
                info.update(found=True, detail=f"clang++ {llvm}", path=[llvm, ninja], vsdev=True, env={"PRISMLAB_VSROOT": str(install)})
            else:
                info["detail"] = "clang++ not found (set LLVM_ROOT to its folder, or put clang++ on PATH; Docs/BUILDING.md)"
        else:
            info = visual_studio_toolchain(install, [ninja])
    elif preset == "zig":
        zig, ninja = find_zig(), find_ninja()
        mingw = find_mingw()

        if os.name != "nt":
            info["detail"] = "Windows only"
        elif not zig:
            info["detail"] = "zig not found (set ZIG_ROOT to the folder with zig.exe, or put zig on PATH; Docs/BUILDING.md)"
        elif not ninja:
            info["detail"] = "ninja not found"
        else:
            info.update(found=True, detail=f"zig {zig}", path=[zig, ninja] + ([mingw] if mingw else []), env={"ZIG_ROOT": str(zig)})
    elif preset in ("android-arm64", "android-x86_64"):
        android = tool_common.load_tool("Android")
        found = android.discover()
        ninja = find_ninja()

        if not found["ndk"]:
            info["detail"] = "Android NDK not found (set ANDROID_NDK_HOME or ANDROID_HOME)"
        elif not (ninja or found["sdk_cmake"]):
            info["detail"] = "ninja not found"
        else:
            env = android.environment(found)

            info.update(
                found=True,
                detail=f"NDK {found['ndk'].name}",
                env={"ANDROID_NDK_HOME": env["ANDROID_NDK_HOME"]},
                path=[ninja] if ninja else [],
                # last: the SDK's ninja where there is no other, but not its cmake 3.22, which cannot read CMakePresets.json
                last_path=[found["sdk_cmake"] / "bin"] if found["sdk_cmake"] else [],
            )
    elif preset in ("ohos-arm64", "ohos-x86_64"):
        sdk = find_ohos()
        ninja = find_ninja()

        if not sdk:
            info["detail"] = "OpenHarmony/HarmonyOS SDK not found (set OHOS_SDK_NATIVE to its native folder)"
        elif not ninja:
            info["detail"] = "ninja not found"
        else:
            info.update(
                found=True, detail=f"OpenHarmony/HarmonyOS {sdk.parent.name}/{sdk.name}", env={"OHOS_SDK_NATIVE": str(sdk)}, path=[ninja]
            )
    elif preset in ("linux-gcc", "linux-clang") + SANITIZER_PRESETS[1:]:
        compiler = "g++" if preset == "linux-gcc" else "clang++"
        distro = wsl_distro([compiler, "cmake", "ninja"]) if os.name == "nt" else None

        if os.name != "nt":
            native = shutil.which(compiler) and shutil.which("cmake") and shutil.which("ninja")
            info.update(found=bool(native), detail=compiler if native else f"{compiler}, cmake or ninja missing")
        elif distro:
            info.update(found=True, detail=f"WSL {distro}", wsl=distro)
        else:
            info["detail"] = f"no WSL distribution with {compiler}, cmake and ninja"
    else:
        raise SystemExit(f"unknown preset {preset}; known: {', '.join(PRESETS)}")

    return info


class ToolBuild(NamedTuple):
    """One way to build a C++ tool below Tools/ that has its own CMakePresets.json."""

    toolchain: str  # the preset of this file whose environment the commands run in
    is_visual_studio: bool  # with the tool's "msvc" preset, whose generator is Visual Studio 2022; else with Ninja
    compiler: str  # CMAKE_CXX_COMPILER of a Ninja build


# The first one that is installed builds the tool. A newer Visual Studio has no generator in older versions of CMake, so it builds
# with Ninja.
TOOL_BUILDS = (
    (ToolBuild("msvc", True, "cl"), ToolBuild("msvc", False, "cl"), ToolBuild("window", False, "g++"))
    if os.name == "nt"
    else (ToolBuild("linux-gcc", False, "g++"), ToolBuild("linux-clang", False, "clang++"))
)


def find_tool_build():
    """(ToolBuild, its toolchain, "") of the first of TOOL_BUILDS that is installed, or (None, None, what is missing)."""

    missing = {}

    for build in TOOL_BUILDS:
        if build.is_visual_studio:  # not resolve(): the install it pins can be a newer one, and this build needs no Ninja
            install = search_visual_studio((VISUAL_STUDIO_2022,))

            if install is None:
                continue

            info = with_cmake(visual_studio_toolchain(install, []))
        else:
            info = resolve(build.toolchain)

        if info["found"]:
            return build, info, ""

        missing[build.toolchain] = info["detail"]

    return None, None, ", ".join(f"{toolchain}: {detail}" for toolchain, detail in missing.items())


def ninja_tool_options(build):
    """The cmake arguments that turn a tool's GCC preset into a Ninja build with the compiler of `build`."""

    # -static: a program built with MinGW must start without MinGW's DLLs on PATH.
    return [f"-DCMAKE_CXX_COMPILER={build.compiler}", *(["-DCMAKE_EXE_LINKER_FLAGS=-static"] if build.toolchain == "window" else [])]


# Presets that link with the Visual Studio install pinned in Build/VSInstall.txt (CMAKE_LINKER and CMAKE_AR come from it), and the
# ones whose compiler must come from it too (clang-cl and clang use LLVM's compiler, so only their MSVC-side tools are compared).
VS_LINKED_PRESETS = ("msvc", "clang-cl", "clang", "msvc-asan")
VS_COMPILED_PRESETS = ("msvc", "msvc-asan")
CACHE_TOOL_VARIABLES = ("CMAKE_LINKER", "CMAKE_AR", "CMAKE_CXX_COMPILER")  # the cached tool paths that can name another install
VS_FOLDER_MARKER = "/microsoft visual studio/"  # every Visual Studio and Build Tools install lives under this folder name
MSVC_VERSION_IN_PATH = re.compile(r"/VC/Tools/MSVC/(\d+\.\d+\.\d+)/", re.IGNORECASE)


def build_folder(preset):
    return ROOT / "Build" / PRESET_FOLDERS[preset]


def preset_folder_problems(name, presets):
    """The configure presets of one CMakePresets.json whose binaryDir is not the folder PRESET_FOLDERS names."""

    by_name = {preset["name"]: preset for preset in presets}

    def binary_dir(preset):
        if "binaryDir" in preset:
            return preset["binaryDir"]

        parents = preset.get("inherits", [])

        for parent in [parents] if isinstance(parents, str) else parents:
            found = binary_dir(by_name[parent])

            if found:
                return found

        return None

    problems = []

    for preset in presets:
        if preset.get("hidden"):
            continue

        folder = PRESET_FOLDERS.get(preset["name"])
        expected = "${sourceDir}/Build/" + str(folder)

        if folder is None or binary_dir(preset) != expected:
            problems.append(f"{name}: preset {preset['name']}: binaryDir {binary_dir(preset)}, PRESET_FOLDERS says {folder}")

    return problems


def read_cache_tools(cache_text):
    """The tool paths of CMakeCache.txt text: {variable: path} for CACHE_TOOL_VARIABLES that hold a value (lines `NAME:TYPE=value`)."""

    found = {}

    for line in cache_text.splitlines():
        name, separator, rest = line.partition(":")

        if separator and name in CACHE_TOOL_VARIABLES:
            value = rest.partition("=")[2].strip()

            if value and not value.endswith("-NOTFOUND"):
                found[name] = value

    return found


def is_under(path, folder):
    """Whether `path` lies inside `folder`, compared as lower-case forward-slash text (Windows paths are case-insensitive)."""

    normal = str(path).replace("\\", "/").lower().rstrip("/") + "/"

    return normal.startswith(str(folder).replace("\\", "/").lower().rstrip("/") + "/")


def foreign_cache_tools(preset, install, cache_text):
    """The cached tools of a configured MSVC-family build folder that belong to another Visual Studio than `install`, as
    {variable: path}. A stale cache can pin a linker or librarian from an install that is no longer the pinned one (for example
    a Build Tools 18 link.exe, MSVC 14.50, linked objects of Visual Studio 2022, 14.40: LNK1107). msvc presets must
    have all three tools under `install`; the others are only flagged when a tool sits under some other Visual Studio folder."""

    strict = preset in VS_COMPILED_PRESETS
    foreign = {}

    for name, path in read_cache_tools(cache_text).items():
        if name == "CMAKE_CXX_COMPILER" and not strict:
            continue

        if "/" not in str(path).replace("\\", "/"):
            continue  # a bare name (the preset's `cl`) is looked up on PATH, which VSDev.cmd sets from the pinned install

        if is_under(path, install):
            continue

        if strict or VS_FOLDER_MARKER in str(path).replace("\\", "/").lower():
            foreign[name] = path

    return foreign


def msvc_version_used(cache_text):
    """The MSVC toolset version (14.40.33807) of the cached compiler or linker path, or '' when none names one."""

    for path in read_cache_tools(cache_text).values():
        match = MSVC_VERSION_IN_PATH.search(str(path).replace("\\", "/"))

        if match:
            return match.group(1)

    return ""


def read_cache_text(preset):
    try:
        return (build_folder(preset) / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def stale_cache_report(preset):
    """Looks at the configured build folder of an MSVC-family preset. Returns (foreign {variable: path}, msvc version text);
    ({}, '') for any other preset, a folder not configured yet, or a machine without a pinned Visual Studio."""

    if preset not in VS_LINKED_PRESETS or os.name != "nt":
        return {}, ""

    cache_text = read_cache_text(preset)
    install = pinned_visual_studio()

    if not cache_text or install is None:
        return {}, ""

    return foreign_cache_tools(preset, install, cache_text), msvc_version_used(cache_text)


def remove_build_folder(preset):
    """Deletes Build/<PresetFolder> (only that exact child of Build/) so the next configure starts without a cache."""

    folder = build_folder(preset)

    if folder.parent != ROOT / "Build" or not folder.is_dir():
        return

    def make_writable(function, path, _error):
        os.chmod(path, stat.S_IWRITE)  # read-only files (git objects, generated headers) would stop rmtree on Windows
        function(path)

    if sys.version_info >= (3, 12):  # onerror is deprecated there; onexc takes the exception instead of exc_info
        shutil.rmtree(folder, onexc=make_writable)
    else:
        shutil.rmtree(folder, onerror=make_writable)


def selftest():
    """Checks foreign_cache_tools, read_cache_tools and msvc_version_used on synthetic CMakeCache.txt text, cmd_quoted, and
    publish_host_tool on files in a temporary folder. Returns the exit code."""

    base = "C:/Program Files/Microsoft Visual Studio"
    pinned = f"{base}/2022/Community"
    other = f"{base}/18/BuildTools"
    tools = "VC/Tools/MSVC/{v}/bin/Hostx64/x64/{n}"

    def cache(root, version, compiler_root=None):
        return "\n".join(
            [
                "// comment line",
                f"CMAKE_LINKER:FILEPATH={root}/" + tools.format(v=version, n="link.exe"),
                f"CMAKE_AR:FILEPATH={root}/" + tools.format(v=version, n="lib.exe"),
                f"CMAKE_CXX_COMPILER:FILEPATH={compiler_root or root}/" + tools.format(v=version, n="cl.exe"),
                "CMAKE_RC_COMPILER:FILEPATH=C:/Windows Kits/10/bin/rc.exe",
            ]
        )

    failures = []

    def expect(label, actual, wanted):
        if actual != wanted:
            failures.append(f"{label}: got {actual!r}, wanted {wanted!r}")

    good = cache(pinned, "14.40.33807")
    expect("same install", foreign_cache_tools("msvc", pinned, good), {})
    expect("case and slashes", foreign_cache_tools("msvc", pinned.replace("/", "\\").upper(), good), {})
    expect("version read", msvc_version_used(good), "14.40.33807")
    mixed = cache(pinned, "14.40.33807").replace(
        f"{pinned}/VC/Tools/MSVC/14.40.33807/bin/Hostx64/x64/link.exe", f"{other}/VC/Tools/MSVC/14.50.35717/bin/Hostx64/x64/link.exe"
    )
    expect("only the linker is foreign", sorted(foreign_cache_tools("msvc", pinned, mixed)), ["CMAKE_LINKER"])

    expect(
        "all foreign",
        sorted(foreign_cache_tools("msvc", pinned, cache(other, "14.50.35717"))),
        ["CMAKE_AR", "CMAKE_CXX_COMPILER", "CMAKE_LINKER"],
    )

    # clang-cl keeps LLVM's compiler: a compiler outside Visual Studio is fine, a linker from another install is not.
    llvm_cache = cache(pinned, "14.40.33807", compiler_root="C:/Program Files/LLVM").replace(
        f"{pinned}/VC/Tools/MSVC/14.40.33807/bin/Hostx64/x64/cl.exe", "C:/Program Files/LLVM/bin/clang-cl.exe"
    )
    expect("clang-cl LLVM compiler", foreign_cache_tools("clang-cl", pinned, llvm_cache), {})
    expect("clang-cl foreign linker", sorted(foreign_cache_tools("clang-cl", pinned, mixed)), ["CMAKE_LINKER"])

    expect(
        "bare compiler name",
        foreign_cache_tools("msvc", pinned, good.replace(f"{pinned}/VC/Tools/MSVC/14.40.33807/bin/Hostx64/x64/cl.exe", "cl")),
        {},
    )

    expect("empty cache", foreign_cache_tools("msvc", pinned, ""), {})
    expect("NOTFOUND ignored", read_cache_tools("CMAKE_LINKER:FILEPATH=CMAKE_LINKER-NOTFOUND"), {})
    expect("plain argument", cmd_quoted("--preset"), "--preset")
    expect("anchored regex", cmd_quoted("^engine_|natvis$"), '"^engine_|natvis$"')
    expect("already quoted", cmd_quoted("a ^b"), '"a ^b"')
    expect("trailing backslash", cmd_quoted("(x)\\"), '"(x)\\\\"')
    expect("a drive path maps to /mnt", wsl_path("C:\\Work\\x"), "/mnt/c/Work/x")

    try:
        wsl_path("\\\\server\\share\\x")
        failures.append("a UNC path has no WSL path and must raise ValueError")
    except ValueError:
        pass

    try:
        wsl_path("C:foo")
        failures.append("a drive-relative path has no WSL path and must raise ValueError")
    except ValueError:
        pass

    no_cmake = dict(path=[], env={"PATH": ""}, vsdev=False, wsl=None)
    expect("a toolchain without cmake is not found", has_cmake(no_cmake), False)
    sdk_cmake = shutil.which("cmake")

    if sdk_cmake:
        with_sdk = {**no_cmake, "last_path": [Path(sdk_cmake).parent]}
        expect("the cmake of an Android SDK does not count", has_cmake(with_sdk), False)

    expect("a WSL distribution was asked for cmake before", has_cmake({**no_cmake, "wsl": "Ubuntu"}), True)
    expect("a Ninja build names its compiler", ninja_tool_options(ToolBuild("msvc", False, "cl")), ["-DCMAKE_CXX_COMPILER=cl"])
    expect("a MinGW tool needs no DLLs", "-static" in ninja_tool_options(ToolBuild("window", False, "g++"))[-1], True)
    expect("ohos10 sorts after ohos9", sorted(["ohos9/x", "ohos10/x"], key=version_order), ["ohos9/x", "ohos10/x"])

    with tempfile.TemporaryDirectory() as folder:
        built, target = Path(folder) / "built", Path(folder) / "target"
        built.write_bytes(b"tool")
        built.chmod(built.stat().st_mode | stat.S_IXUSR)
        target.write_bytes(b"tool")  # the same bytes without the execute bit, as a copy of the contents alone leaves them
        publish_host_tool(built, target)
        expect("host tool bytes", target.read_bytes(), b"tool")

        if os.name != "nt":
            expect("host tool execute bit", bool(target.stat().st_mode & stat.S_IXUSR), True)

    for failure in failures:
        print("FAIL", failure)

    print("toolchains selftest:", "FAIL" if failures else "ok")

    return 1 if failures else 0


def environment(info):
    env = dict(os.environ)
    env.update(info["env"])
    env["PATH"] = os.pathsep.join([str(p) for p in info["path"]] + [env.get("PATH", "")] + [str(p) for p in info.get("last_path", [])])

    return env


EXIT_TIMEOUT = 124  # the exit code `timeout` uses: the command was killed after its time limit

# The environment variable that hands the host metagen to a cross build, which cannot run what it builds
# (CMakePresets.json reads it into METAGEN_EXECUTABLE).
HOST_METAGEN_ENV = "PRISMLAB_HOST_METAGEN"
HOST_TOOLS_DIR = ROOT / "Build" / "HostTools"
METAGEN_SOURCE = ROOT / "Tools" / "Metagen"
# Host compilers tried in order for the host tools: the first that configures and builds metagen wins (one that fails, such as
# an MSVC whose linker is broken, falls through to the next).
HOST_TOOL_PRESETS = ("msvc", "clang", "window") if os.name == "nt" else ("native",)
HOST_TOOL_COMPILERS = {"msvc": "cl", "clang": "clang++", "window": "g++", "native": "c++"}
HOST_TOOL_TIMEOUT_SECONDS = 900  # configure plus build of metagen; a clean build takes about a minute


def host_metagen_path():
    """Where host_metagen() puts the executable (it may not exist yet): Tools/Bin, git-ignored and outside Build/, so a clean
    that deletes Build/ keeps it."""

    return ROOT / "Tools" / "Bin" / ("Metagen.exe" if os.name == "nt" else "Metagen")


def publish_host_tool(built, target):
    """Copies a built program to its stable path when the bytes differ, and always its permission bits."""

    if not target.exists() or target.read_bytes() != built.read_bytes():
        shutil.copyfile(built, target)

    shutil.copymode(built, target)


def host_metagen(timeout=HOST_TOOL_TIMEOUT_SECONDS):
    """Configures and builds Tools/Metagen with a compiler of the build host into Build/HostTools/Metagen (Release, Ninja,
    no tests). Incremental: a second call only checks that nothing changed. Returns (path or None, log text).
    A current copy in Tools/Bin is returned without building anything."""

    tool_sources = tool_common.load_tool("ToolSources")

    if tool_sources.is_tool_current(host_metagen_path(), "Metagen", ROOT):
        return host_metagen_path(), "host-metagen: the Tools/Bin copy was built from these sources, nothing built"

    build = HOST_TOOLS_DIR / "Metagen"
    log = []

    for preset in HOST_TOOL_PRESETS:
        info = dict(found=True, detail="", path=[], env={}, vsdev=False, wsl=None) if preset == "native" else resolve(preset)

        if not info["found"]:
            log.append(f"host-metagen: {preset}: {info['detail']}")
            continue

        # One build folder per compiler: CMake refuses to switch the compiler of a configured folder.
        folder = build / PRESET_FOLDERS[preset]

        configure = [
            "cmake",
            "-S",
            METAGEN_SOURCE.as_posix(),
            "-B",
            folder.as_posix(),
            "-G",
            "Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DCMAKE_CXX_COMPILER={HOST_TOOL_COMPILERS[preset]}",
            "-DMETAGEN_BUILD_TESTS=OFF",
        ]

        code, out = invoke(preset, configure, ROOT, info, timeout)
        log.append(f"host-metagen: {preset} configure (exit {code})\n{out}")

        if code != 0:
            continue

        code, out = invoke(preset, ["cmake", "--build", folder.as_posix(), "--target", "Metagen"], ROOT, info, timeout)
        log.append(f"host-metagen: {preset} build (exit {code})\n{out}")
        built = folder / host_metagen_path().name

        if code == 0 and tool_sources.is_tool_current(built, "Metagen", ROOT):
            # A stable path for the presets, whichever compiler built it.
            target = host_metagen_path()
            target.parent.mkdir(parents=True, exist_ok=True)
            publish_host_tool(built, target)

            return target, "\n".join(log)

        if code == 0:
            log.append(f"host-metagen: {built} is missing or of other sources (did a source change meanwhile?)")

    return None, "\n".join(log)


def cross_environment(preset, info, timeout=HOST_TOOL_TIMEOUT_SECONDS):
    """For a cross preset: builds the host metagen and adds HOST_METAGEN_ENV to info["env"]. Returns (ok, log text)."""

    if preset not in CROSS_PRESETS:
        return True, ""

    path, log = host_metagen(timeout)

    if path is None:
        return False, log + "\nhost-metagen: no host compiler built Tools/Metagen; the cross build cannot generate its code"

    info["env"][HOST_METAGEN_ENV] = str(path)

    return True, log


def descendant_process_ids(parent_id):
    """The ids of every process below parent_id on a POSIX host, from one `ps` listing; empty when ps cannot run."""

    listing = run_quiet(["ps", "-A", "-o", "pid=", "-o", "ppid="])
    children = {}

    for line in listing.stdout.splitlines() if listing else []:
        fields = line.split()

        if len(fields) == 2:
            children.setdefault(int(fields[1]), []).append(int(fields[0]))

    found, waiting = [], [parent_id]

    while waiting:
        for child in children.get(waiting.pop(), []):
            found.append(child)
            waiting.append(child)

    return found


def kill_tree(process):
    """Kills a process and everything it started (cmd -> cmake -> ninja -> compiler would survive a plain kill). On POSIX the
    caller starts it with start_new_session, so its process group also holds descendants whose parent already exited."""

    if os.name == "nt":
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)

        return

    descendants = descendant_process_ids(process.pid)  # listed first: a killed parent no longer links its children

    try:
        os.killpg(process.pid, signal.SIGKILL)  # only ever the group this process leads
    except (ProcessLookupError, PermissionError):
        pass

    for process_id in [process.pid, *descendants]:
        try:
            os.kill(process_id, signal.SIGKILL)  # one that moved to another group
        except (ProcessLookupError, PermissionError):
            pass


CMD_SPECIAL_CHARACTERS = "^&|<>()"  # outside double quotes cmd reads these as escapes, operators or block brackets


def cmd_quoted(argument):
    """One argument as text of a cmd command line: quoted for the called program (subprocess.list2cmdline), and put in double
    quotes when that left a character cmd would act on bare."""

    text = subprocess.list2cmdline([argument])

    if text.startswith('"') or not any(character in text for character in CMD_SPECIAL_CHARACTERS):
        return text

    trailing_backslashes = len(text) - len(text.rstrip("\\"))

    return f'"{text}{chr(92) * trailing_backslashes}"'  # doubled, so the last one does not escape the closing quote


def vsdev_command_line(args):
    """The command line that runs `args` through Tools/VSDev.cmd. cmd reads it twice (cmd /c, then %* in the script). /s makes
    cmd remove exactly the outer pair of quotes; /d skips the AutoRun commands of this machine."""

    line = " ".join(cmd_quoted(argument) for argument in [str(VSDEV), *args])

    return f'cmd /d /s /c "{line}"'


def invoke(preset, args, cwd, info=None, timeout=None, live=False):
    """Run args (a list) in the preset's environment; returns (exit code, combined output).
    `live`: the output goes straight to this program's own output, and the returned text is empty.
    `timeout` (seconds): the whole process tree is killed after it and the code is EXIT_TIMEOUT with a final line saying so."""

    info = info or resolve(preset)

    if info["wsl"]:
        # No display variables: a Linux test must not open a window on the Windows desktop through WSLg.
        script = f"unset DISPLAY WAYLAND_DISPLAY; cd {shlex.quote(wsl_path(cwd))} && " + " ".join(shlex.quote(a) for a in args)
        command = ["wsl", "-d", info["wsl"], "--", "bash", "-c", script]
    elif info["vsdev"]:
        command = vsdev_command_line(args)
    else:
        # Windows looks a program up in the PATH of this process, not in the one it is given.
        command = [shutil.which(args[0], path=environment(info)["PATH"]) or args[0], *args[1:]]

    process = subprocess.Popen(
        command,
        cwd=cwd,
        env=environment(info),
        stdout=None if live else subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        start_new_session=os.name != "nt",
    )

    try:
        out, _ = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        kill_tree(process)

        try:
            out, _ = process.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            out = ""

        return EXIT_TIMEOUT, (out or "") + f"\nTIMEOUT: killed after {timeout} s ({' '.join(args[:3])} ...)\n"
    except BaseException:  # Ctrl-C does not reach a session of its own: end the tree before passing the exception on
        kill_tree(process)
        raise

    return process.returncode, out or ""


def build_tools():
    """Metagen, PrismLabLint and CodeFormat as Release programs in Tools/Bin (git-ignored, outside Build/), each rebuilt only
    when the copy was built from other sources (Tools/ToolSources.py). Prints one line per tool; returns 0 when all three are there."""

    failures = 0
    path, log = host_metagen()
    print(f"Metagen: {path}" if path else f"Metagen: FAILED\n{log}")
    failures += path is None
    program, problem = tool_common.load_tool("Lint").find_engine()
    print(f"PrismLabLint: {program}" if program else f"PrismLabLint: FAILED: {problem}")
    failures += program is None
    state, detail, preset = tool_common.load_tool("Check").ensure_codeformat()
    print(f"CodeFormat: {state} ({preset or detail})")
    failures += state != "ok"  # "skip" (no compiler for it) is not a tool in Tools/Bin either

    # Each of the three can have been built and not copied, because an editor runs the program that is there.
    for tool in ("Metagen", "PrismLabLint", "CodeFormat"):
        target = host_metagen_path().with_name(tool + host_metagen_path().suffix)

        if target.is_file() and not tool_common.load_tool("ToolSources").is_tool_current(target, tool, ROOT):
            print(f"{tool}: FAILED: {target} was not replaced: close the program that runs it and try again")
            failures += 1

    return 1 if failures else 0


def main():
    # The output of a tool can hold characters the code page of a redirected stdout lacks: shown as "?", not a traceback.
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")

    if len(sys.argv) == 2 and sys.argv[1] == "build-tools":
        return build_tools()

    if len(sys.argv) >= 2 and sys.argv[1] == "list":
        for preset in PRESETS:
            info = resolve(preset, pin=False)
            print(f"{preset:<16}{'found' if info['found'] else 'MISSING':<8}{info['detail']}")

        return 0

    if len(sys.argv) == 2 and sys.argv[1] == "selftest":
        return selftest()

    if len(sys.argv) == 2 and sys.argv[1] == "host-metagen":
        path, log = host_metagen()

        if path is None:
            print(log, file=sys.stderr)

            return 1

        print(path)

        return 0

    if len(sys.argv) >= 4 and sys.argv[1] == "run" and sys.argv[3] == "--":
        info = resolve(sys.argv[2])

        if not info["found"]:
            print(f"{sys.argv[2]}: {info['detail']}", file=sys.stderr)

            return 2

        ok, log = cross_environment(sys.argv[2], info)

        if not ok:
            print(log, file=sys.stderr)

            return 2

        sys.stdout.flush()

        return invoke(sys.argv[2], sys.argv[4:], Path.cwd(), info, live=True)[0]

    print(__doc__)

    return 1


if __name__ == "__main__":
    sys.exit(main())
