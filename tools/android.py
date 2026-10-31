# tools/android.py
# Android: finds the SDK, NDK, JDK and AVD, generates the SDL Gradle host, builds the APK, runs it on the emulator.
"""Usage: python -I tools/android.py <command> [--abi x86_64|arm64-v8a] [--avd NAME]

  doctor    show what was found (SDK, NDK, JDK, AVD, Gradle home) and what is missing
  host      generate the disposable Gradle project from the pinned SDL source into build/android-host/<abi>
  build     host (if missing) + gradlew assembleDebug --offline -> build/android-host/<abi>/<package>/app/build/outputs/apk
  run       build, start the AVD headless, install the APK, launch it, read logcat, stop the emulator
            (run it on an otherwise idle machine)

Nothing is hard-coded: every folder is found, in this order, through an environment variable, then the workspace
folder next to this repository (`.tooling/android-sdk`, `.tooling/android-avd`, `.tooling/gradle-home`), then the
usual install folders:
  ANDROID_HOME or ANDROID_SDK_ROOT   SDK          ANDROID_NDK_HOME   NDK (else the newest under <sdk>/ndk)
  JAVA_HOME                          JDK 17 or 21 (else Program Files/Eclipse Adoptium, Program Files/Java)
  ANDROID_AVD_HOME                   AVD folder   GRADLE_USER_HOME   Gradle cache (the build runs --offline)

Baseline: minSdk 29 (Android 10), Vulkan 1.1; compileSdk and targetSdk 36.
Evidence: a built APK is evidence level 3 (compiles); a logged startup on the emulator is evidence level 4.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORKSPACE = ROOT.parent  # the folder that holds prismlab, engine, .tooling
SDL_DIR = ROOT / "thirdparty" / "sdl"
PACKAGE = "org.prismlab.editor"
ACTIVITY = ".EditorActivity"  # SDL's create-android-project.py names it from the last package component
MAIN_SOURCE = ROOT / "source" / "editor" / "main.cpp"
HOST_PARENT = ROOT / "build" / "android-host"
LOG_DIR = ROOT / "build" / "android-logs"
MIN_SDK = 29
TARGET_SDK = 36
COMPILE_SDK = 36
ABIS = ("x86_64", "arm64-v8a")
FRAMES_LOG = "rendered 3 frames"  # printed by source/editor/main.cpp through core::Log (logcat tag "engine")
WINDOWS = os.name == "nt"


def first_existing(candidates):
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return Path(candidate)
    return None


def find_sdk():
    return first_existing([os.environ.get("ANDROID_HOME"), os.environ.get("ANDROID_SDK_ROOT"),
                           WORKSPACE / ".tooling" / "android-sdk",
                           Path(os.environ.get("LOCALAPPDATA", "")) / "Android" / "Sdk"])


def find_ndk(sdk):
    if os.environ.get("ANDROID_NDK_HOME") and Path(os.environ["ANDROID_NDK_HOME"]).exists():
        return Path(os.environ["ANDROID_NDK_HOME"])
    if sdk and (sdk / "ndk").exists():
        versions = sorted((p for p in (sdk / "ndk").iterdir() if (p / "build" / "cmake" / "android.toolchain.cmake").exists()),
                          key=lambda p: [int(x) if x.isdigit() else 0 for x in re.split(r"\D+", p.name)])
        if versions:
            return versions[-1]
    return None


def java_major(home):
    java = Path(home) / "bin" / ("java.exe" if WINDOWS else "java")
    if not java.exists():
        return None
    result = subprocess.run([str(java), "-version"], capture_output=True, text=True)
    match = re.search(r'version "(\d+)', result.stderr + result.stdout)
    return int(match.group(1)) if match else None


def find_jdk():
    candidates = [os.environ.get("JAVA_HOME")]
    for base in ("C:/Program Files/Eclipse Adoptium", "C:/Program Files/Java", "/usr/lib/jvm"):
        if Path(base).exists():
            candidates += sorted((str(p) for p in Path(base).iterdir()), reverse=True)
    for candidate in candidates:
        if candidate and java_major(candidate) in (17, 21):
            return Path(candidate)
    return None


def discover():
    sdk = find_sdk()
    ndk = find_ndk(sdk)
    jdk = find_jdk()
    avd_home = first_existing([os.environ.get("ANDROID_AVD_HOME"), WORKSPACE / ".tooling" / "android-avd"])
    gradle_home = first_existing([os.environ.get("GRADLE_USER_HOME"), WORKSPACE / ".tooling" / "gradle-home"])
    exe = ".exe" if WINDOWS else ""
    found = dict(sdk=sdk, ndk=ndk, jdk=jdk, avd_home=avd_home, gradle_home=gradle_home,
                 adb=(sdk / "platform-tools" / f"adb{exe}") if sdk else None,
                 emulator=(sdk / "emulator" / f"emulator{exe}") if sdk else None,
                 sdk_cmake=None, avds=[])
    if sdk and (sdk / "cmake").exists():
        found["sdk_cmake"] = sorted((sdk / "cmake").iterdir())[-1]
    if avd_home:
        found["avds"] = sorted(p.stem for p in Path(avd_home).glob("*.ini"))
    return found


def environment(found):
    """Process environment for Gradle, CMake presets and the emulator."""
    env = dict(os.environ)
    paths = []
    if found["jdk"]:
        env["JAVA_HOME"] = str(found["jdk"])
        paths.append(found["jdk"] / "bin")
    if found["sdk"]:
        env["ANDROID_HOME"] = env["ANDROID_SDK_ROOT"] = str(found["sdk"])
        paths += [found["sdk"] / "platform-tools"]
    if found["ndk"]:
        env["ANDROID_NDK_HOME"] = str(found["ndk"])
    if found["sdk_cmake"]:
        paths.append(found["sdk_cmake"] / "bin")  # ninja
    if found["avd_home"]:
        env["ANDROID_AVD_HOME"] = str(found["avd_home"])
    if found["gradle_home"]:
        env["GRADLE_USER_HOME"] = str(found["gradle_home"])
    env["PATH"] = os.pathsep.join([str(p) for p in paths] + [env.get("PATH", "")])
    return env


def missing(found, need):
    return [name for name in need if not found.get(name)]


def doctor():
    found = discover()
    for key in ("sdk", "ndk", "jdk", "adb", "emulator", "sdk_cmake", "avd_home", "gradle_home"):
        print(f"{key:<12}{found[key] if found[key] else 'MISSING'}")
    print(f"{'avds':<12}{', '.join(found['avds']) or 'MISSING'}")
    print(f"{'baseline':<12}minSdk {MIN_SDK}, target {TARGET_SDK}, SDL pin {SDL_HEAD()}")
    return 1 if missing(found, ("sdk", "ndk", "jdk")) else 0


def SDL_HEAD():
    result = subprocess.run(["git", "rev-parse", "--short=8", "HEAD"], cwd=SDL_DIR, capture_output=True, text=True)
    return result.stdout.strip() or "?"


def host_dir(abi):
    return HOST_PARENT / abi / PACKAGE


def replace_once(text, old, new):
    if old not in text:
        raise SystemExit(f"android.py: the SDL Android template changed; text not found: {old}")
    return text.replace(old, new)


def generate_host(abi, found):
    need = missing(found, ("sdk", "ndk", "jdk"))
    if need:
        raise SystemExit("android.py: missing " + ", ".join(need) + " (run `doctor`)")
    generator = SDL_DIR / "build-scripts" / "create-android-project.py"
    if not generator.exists():
        raise SystemExit("android.py: SDL source missing; run python -I tools/deps.py init")
    host = host_dir(abi)
    if host.exists():
        # delete only the generated folder, after checking it sits where this script puts it
        if host.resolve().parent.parent.parent != HOST_PARENT.resolve():
            raise SystemExit(f"android.py: refusing to delete {host}")
        shutil.rmtree(host)
    host.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run([sys.executable, str(generator), "--output", str(host.parent), PACKAGE, str(MAIN_SOURCE)],
                            env=environment(found), capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit("android.py: SDL project generator failed:\n" + result.stdout + result.stderr)

    gradle = host / "app" / "build.gradle"
    text = gradle.read_text(encoding="utf-8")
    text = replace_once(text, "compileSdkVersion 35", f"compileSdkVersion {COMPILE_SDK}")
    text = replace_once(text, 'ndkVersion = "28.2.13676358"', f'ndkVersion = "{found["ndk"].name}"')
    text = replace_once(text, "minSdkVersion 21", f"minSdkVersion {MIN_SDK}")
    text = replace_once(text, "targetSdkVersion 35", f"targetSdkVersion {TARGET_SDK}")
    text = replace_once(text, 'arguments "-DANDROID_PLATFORM=android-21", "-DANDROID_STL=c++_static"',
                        f'arguments "-DANDROID_PLATFORM=android-{MIN_SDK}", "-DANDROID_STL=c++_shared", "-DPRISMLAB_BUILD_TESTS=OFF"')
    text = replace_once(text, "abiFilters 'arm64-v8a'", f"abiFilters '{abi}'")
    text = replace_once(text, "path 'jni/CMakeLists.txt'", f"path file('{(ROOT / 'CMakeLists.txt').as_posix()}')")
    gradle.write_text(text, encoding="utf-8", newline="")
    # the project-local SDK path keeps the global configuration untouched
    (host / "local.properties").write_text("sdk.dir=" + found["sdk"].as_posix(), encoding="utf-8", newline="")
    print(f"generated {abi} host: {host}")
    return host


def run_logged(command, cwd, env, log_name):
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(command, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
    (LOG_DIR / log_name).write_text(result.stdout + result.stderr, encoding="utf-8")
    return result.returncode, result.stdout + result.stderr


def build_apk(abi, found):
    host = host_dir(abi)
    if not (host / "app" / "build.gradle").exists():
        host = generate_host(abi, found)
    gradlew = host / ("gradlew.bat" if WINDOWS else "gradlew")
    code, out = run_logged([str(gradlew), "-PBUILD_WITH_CMAKE", "assembleDebug", "--offline", "--no-daemon", "--console=plain"],
                           host, environment(found), f"gradle-{abi}.log")
    apk = host / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk"
    if code != 0 or not apk.exists():
        print("\n".join(out.strip().splitlines()[-40:]))
        raise SystemExit(f"android.py: APK build failed (full log build/android-logs/gradle-{abi}.log)")
    print(f"APK built: {apk} ({apk.stat().st_size // 1024} KiB)")
    return apk


def adb(found, serial, *args, timeout=60):
    command = [str(found["adb"])] + (["-s", serial] if serial else []) + list(args)
    result = subprocess.run(command, env=environment(found), capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=timeout)
    return result.returncode, result.stdout + result.stderr


def emulator_serial(found):
    _, out = adb(found, None, "devices")
    for line in out.splitlines():
        match = re.match(r"^(emulator-\d+)\s+device$", line)
        if match:
            return match.group(1)
    return None


def run_on_emulator(abi, avd, found, boot_timeout=240, start_timeout=90):
    if abi != "x86_64":
        raise SystemExit("android.py: the emulator image on this PC is x86_64; arm64-v8a is build-only")
    need = missing(found, ("adb", "emulator", "avd_home"))
    if need or not found["avds"]:
        raise SystemExit("android.py: missing " + ", ".join(need or ["avd"]))
    avd = avd or found["avds"][0]
    apk = build_apk(abi, found)
    if emulator_serial(found):
        raise SystemExit("android.py: an emulator is already running; stop it first (this run starts and stops its own)")

    LOG_DIR.mkdir(parents=True, exist_ok=True)
    emulator_log = open(LOG_DIR / "emulator.log", "w", encoding="utf-8")
    process = subprocess.Popen([str(found["emulator"]), "-avd", avd, "-no-window", "-no-audio", "-no-boot-anim",
                                "-gpu", "swiftshader_indirect", "-no-snapshot-save"], env=environment(found),
                               stdout=emulator_log, stderr=subprocess.STDOUT)
    serial, evidence, ok = None, [], False
    try:
        deadline = time.time() + boot_timeout
        while not serial and time.time() < deadline:
            time.sleep(2)
            serial = emulator_serial(found)
        if not serial:
            raise SystemExit("android.py: the emulator did not connect to adb")
        while time.time() < deadline:
            _, out = adb(found, serial, "shell", "getprop", "sys.boot_completed")
            if out.strip() == "1":
                break
            time.sleep(2)
        else:
            raise SystemExit("android.py: the emulator did not finish booting")
        evidence.append(f"emulator {avd} booted as {serial}")

        adb(found, serial, "logcat", "-c")
        code, out = adb(found, serial, "install", "-r", str(apk), timeout=180)
        if code != 0 or "Success" not in out:
            raise SystemExit("android.py: install failed: " + out.strip())
        evidence.append("apk installed")
        code, out = adb(found, serial, "shell", "am", "start", "-n", f"{PACKAGE}/{ACTIVITY}")
        if code != 0 or "Error" in out:
            raise SystemExit("android.py: launch failed: " + out.strip())

        log = ""
        deadline = time.time() + start_timeout
        while time.time() < deadline:
            time.sleep(3)
            _, log = adb(found, serial, "logcat", "-d", "-v", "brief")
            if FRAMES_LOG in log:
                break
        (LOG_DIR / f"logcat-{abi}.txt").write_text(log, encoding="utf-8")
        _, pid = adb(found, serial, "shell", "pidof", PACKAGE)
        sdl_lines = [l for l in log.splitlines() if "SDL" in l]
        engine_lines = [l for l in log.splitlines() if re.search(r"\bengine\b", l) and "rendered" in l]
        evidence.append(f"process pid {pid.strip() or 'NONE'}")
        evidence.append(f"{len(sdl_lines)} SDL log lines")
        evidence += engine_lines[:2]
        ok = bool(pid.strip()) and FRAMES_LOG in log and bool(sdl_lines)
        if not ok:
            evidence.append("FAILED: need a live process, SDL log lines and the line '" + FRAMES_LOG + "'")
    finally:
        if serial:
            adb(found, serial, "emu", "kill")
        try:
            process.wait(timeout=60)
        except subprocess.TimeoutExpired:
            process.kill()
        emulator_log.close()
        evidence.append("emulator stopped" + ("" if not emulator_serial(found) else " (STILL LISTED)"))
    print("\n".join(evidence))
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(description="PrismLab Android tool")
    parser.add_argument("command", choices=["doctor", "host", "build", "run"])
    parser.add_argument("--abi", default="x86_64", choices=ABIS)
    parser.add_argument("--avd", default=None)
    options = parser.parse_args()
    if options.command == "doctor":
        return doctor()
    found = discover()
    if options.command == "host":
        generate_host(options.abi, found)
        return 0
    if options.command == "build":
        build_apk(options.abi, found)
        return 0
    return run_on_emulator(options.abi, options.avd, found)


if __name__ == "__main__":
    sys.exit(main())
