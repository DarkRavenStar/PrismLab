# tools/toolchains.py
# Finds the compilers behind the CMake presets on the build host and runs commands inside their environment.
"""Usage:
  python -I tools/toolchains.py list                      table of presets: found or missing, and where
  python -I tools/toolchains.py run <preset> -- <command>  run a command in the preset's environment (PATH, MSVC, WSL)

Committed presets name compilers only (gcc, clang++, zig); nothing machine specific is written into the repository.
Where a compiler lives is resolved here, in this order: an environment variable, then PATH, then the usual install
folders. Override with:
  MINGW_ROOT   folder with bin/gcc.exe (MinGW-w64)         ZIG_ROOT   folder with zig.exe
  LLVM_ROOT    folder with bin/clang++.exe                  CCACHE     path of ccache.exe
  PRISMLAB_WSL_DISTRO   WSL distribution for linux-gcc and linux-clang

Presets: window (MinGW GCC + Ninja + ccache), msvc, clang-cl, clang (clang++ with the MSVC libraries), zig,
android-arm64 and android-x86_64 (NDK, native build only; the APK is tools/android.py), ohos-arm64 (OpenHarmony NDK, native build
only), linux-gcc, linux-clang (WSL).
  OHOS_SDK_NATIVE   the `native` folder of the OpenHarmony SDK (holds build/cmake/ohos.toolchain.cmake)
"""
import glob
import importlib.util
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VSDEV = ROOT / "tools" / "vsdev.cmd"
# Sanitizer presets (CMakePresets.json, tools/sanitize.py): resolved like their plain compilers, never part of "all" (they are slow).
SANITIZER_PRESETS = ("msvc-asan", "linux-clang-asan-ubsan", "linux-clang-tsan")
PRESETS = ("window", "msvc", "clang-cl", "clang", "zig", "android-arm64", "android-x86_64", "ohos-arm64", "linux-gcc", "linux-clang")
# Usual install folders, tried last. Only used to find a compiler, never written into committed files.
USUAL_MINGW = ("C:/mingw64", "C:/msys64/ucrt64", "C:/msys64/mingw64")
USUAL_ZIG = "C:/Program Files/zig-windows-*"
USUAL_LLVM = ("C:/Program Files/LLVM",)
USUAL_CCACHE = ("C:/ProgramData/chocolatey/bin",)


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
    candidates += [Path(p) / "bin" for p in USUAL_MINGW]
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
    found = shutil.which("ccache") or which_in("ccache", USUAL_CCACHE)
    return Path(found).parent if found else None


def find_ninja():
    found = shutil.which("ninja")
    return Path(found).parent if found else None


def find_visual_studio():
    vswhere = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if not vswhere.exists():
        return None
    for version in ("[17.0,18.0)", None):
        args = [str(vswhere), "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                "-property", "installationPath"]
        args += ["-version", version] if version else ["-latest"]
        result = run_quiet(args)
        if result and result.stdout.strip():
            return Path(result.stdout.strip().splitlines()[0])
    return None


def find_llvm():
    candidates = []
    if os.environ.get("LLVM_ROOT"):
        candidates.append(Path(os.environ["LLVM_ROOT"]) / "bin")
    install = find_visual_studio()
    if install:
        candidates += [install / "VC/Tools/Llvm/x64/bin", install / "VC/Tools/Llvm/bin"]
    candidates += [Path(p) / "bin" for p in USUAL_LLVM]
    on_path = shutil.which("clang++")
    if on_path:
        candidates.append(Path(on_path).parent)
    for folder in candidates:
        if shutil.which("clang++", path=str(folder)):
            return folder
    return None


def find_zig():
    candidates = []
    if os.environ.get("ZIG_ROOT"):
        candidates.append(Path(os.environ["ZIG_ROOT"]))
    on_path = shutil.which("zig")
    if on_path:
        candidates.append(Path(on_path).parent)
    candidates += [Path(p) for p in sorted(glob.glob(USUAL_ZIG), reverse=True)]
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
    drive, rest = os.path.splitdrive(str(path))
    return "/mnt/" + drive[0].lower() + rest.replace("\\", "/")


def find_ohos():
    """The `native` folder of the OpenHarmony SDK, or None."""
    workspace = ROOT.parent
    sdks = [os.environ.get("OHOS_SDK_NATIVE"), workspace / ".tooling" / "ohos20" / "windows" / "native",
            workspace / ".tooling" / "ohos20" / "command-line-tools-5.1.1" / "command-line-tools" / "sdk" / "default" / "openharmony" / "native"]
    sdk = next((Path(p) for p in sdks if p and (Path(p) / "build" / "cmake" / "ohos.toolchain.cmake").exists()), None)
    return sdk


def resolve(preset):
    """Returns dict: found (bool), detail (str), path (list of folders to put first on PATH), env, vsdev, wsl."""
    info = dict(found=False, detail="", path=[], env={}, vsdev=False, wsl=None)
    if preset == "window":
        mingw, ninja, ccache = find_mingw(), find_ninja(), find_ccache()
        if os.name != "nt":
            info["detail"] = "Windows only"
        elif not mingw:
            info["detail"] = "MinGW-w64 gcc not found (set MINGW_ROOT)"
        elif not ninja:
            info["detail"] = "ninja not found"
        else:
            info.update(found=True, detail=f"gcc {mingw}" + (", ccache" if ccache else ", no ccache"),
                        path=[mingw, ninja] + ([ccache] if ccache else []), env={"MINGW_ROOT": str(mingw.parent)})
    elif preset in ("msvc", "clang-cl", "clang", "msvc-asan"):
        install = find_visual_studio() if os.name == "nt" else None
        ninja = find_ninja()
        if not install:
            info["detail"] = "Visual Studio C++ tools not found"
        elif not ninja:
            info["detail"] = "ninja not found"
        elif preset == "clang":
            llvm = find_llvm()
            if llvm:
                info.update(found=True, detail=f"clang++ {llvm}", path=[llvm, ninja], vsdev=True)
            else:
                info["detail"] = "clang++ not found (set LLVM_ROOT)"
        else:
            info.update(found=True, detail=f"Visual Studio {install.name}", path=[ninja], vsdev=True)
    elif preset == "zig":
        zig, ninja = find_zig(), find_ninja()
        mingw = find_mingw()
        if os.name != "nt":
            zig = None
        if not zig:
            info["detail"] = "zig not found (set ZIG_ROOT)"
        elif not ninja:
            info["detail"] = "ninja not found"
        else:
            info.update(found=True, detail=f"zig {zig}", path=[zig, ninja] + ([mingw] if mingw else []),
                        env={"ZIG_ROOT": str(zig)})
    elif preset in ("android-arm64", "android-x86_64"):
        spec = importlib.util.spec_from_file_location("android_tool", ROOT / "tools" / "android.py")
        android = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(android)
        found = android.discover()
        ninja = find_ninja()
        if not found["ndk"]:
            info["detail"] = "Android NDK not found (set ANDROID_NDK_HOME or ANDROID_HOME)"
        elif not (ninja or found["sdk_cmake"]):
            info["detail"] = "ninja not found"
        else:
            env = android.environment(found)
            info.update(found=True, detail=f"NDK {found['ndk'].name}", env={"ANDROID_NDK_HOME": env["ANDROID_NDK_HOME"]},
                        path=([ninja] if ninja else []) + [found["sdk_cmake"] / "bin"] * bool(found["sdk_cmake"]))
    elif preset == "ohos-arm64":
        sdk = find_ohos()
        ninja = find_ninja()
        if not sdk:
            info["detail"] = "OpenHarmony SDK not found (set OHOS_SDK_NATIVE to its native folder)"
        elif not ninja:
            info["detail"] = "ninja not found"
        else:
            info.update(found=True, detail=f"OpenHarmony native SDK {sdk.parent.name}/{sdk.name}",
                        env={"OHOS_SDK_NATIVE": str(sdk)}, path=[ninja])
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


def environment(info):
    env = dict(os.environ)
    env.update(info["env"])
    env["PATH"] = os.pathsep.join([str(p) for p in info["path"]] + [env.get("PATH", "")])
    return env


EXIT_TIMEOUT = 124  # the exit code `timeout` uses: the command was killed after its time limit


def kill_tree(process):
    """Kills a process and everything it started (cmd -> cmake -> ninja -> compiler would survive a plain kill)."""
    if os.name == "nt":
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)
    else:
        process.kill()


def invoke(preset, args, cwd, info=None, timeout=None):
    """Run args (a list) in the preset's environment; returns (exit code, combined output).
    `timeout` (seconds): the whole process tree is killed after it and the code is EXIT_TIMEOUT with a final line saying so."""
    info = info or resolve(preset)
    if info["wsl"]:
        script = f"cd {shlex.quote(wsl_path(cwd))} && " + " ".join(shlex.quote(a) for a in args)
        command = ["wsl", "-d", info["wsl"], "--", "bash", "-c", script]
    elif info["vsdev"]:
        command = ["cmd", "/c", str(VSDEV), *args]
    else:
        command = list(args)
    process = subprocess.Popen(command, cwd=cwd, env=environment(info), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               text=True, encoding="utf-8", errors="replace")
    try:
        out, _ = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        kill_tree(process)
        try:
            out, _ = process.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            out = ""
        return EXIT_TIMEOUT, (out or "") + f"\nTIMEOUT: killed after {timeout} s ({' '.join(args[:3])} ...)\n"
    return process.returncode, out


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == "list":
        for preset in PRESETS:
            info = resolve(preset)
            print(f"{preset:<12}{'found' if info['found'] else 'MISSING':<8}{info['detail']}")
        return 0
    if len(sys.argv) >= 4 and sys.argv[1] == "run" and sys.argv[3] == "--":
        info = resolve(sys.argv[2])
        if not info["found"]:
            print(f"{sys.argv[2]}: {info['detail']}", file=sys.stderr)
            return 2
        code, out = invoke(sys.argv[2], sys.argv[4:], Path.cwd(), info)
        print(out, end="")
        return code
    print(__doc__)
    return 1


if __name__ == "__main__":
    sys.exit(main())
