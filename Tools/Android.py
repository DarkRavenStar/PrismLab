# Tools/Android.py
# Android: finds the SDK, NDK, JDK and AVD, generates the SDL Gradle host, builds the APK, runs it on the emulator.
"""Usage: python -I Tools/Android.py <command> [--abi x86_64|arm64-v8a] [--avd NAME]

  doctor    show what was found (SDK, NDK, JDK, AVD, Gradle home) and what is missing
  host      generate the disposable Gradle project from the pinned SDL source into Build/AndroidHost/<abi>
  build     host (if missing) + gradlew assembleDebug -> Build/AndroidHost/<abi>/<package>/app/build/outputs/apk
            Without --shaders: the native build runs first, then the fixed shaders are compiled to SPIR-V into Assets/Shaders
            (a warning, not an error, without DXC, except the PreRotation blobs: without them the build fails,
            as the editor would show a black screen in landscape), then assembleDebug packages them
  run       build, start the AVD headless, install the APK, launch it, read logcat, stop the emulator
  show      build, start the AVD WITH a window (-gpu host), install and launch the editor, leave it running for hand testing (--args "...")
  stop      end the emulator that show left open
  render    build PrismLabRender as the main library of a render-only APK and run it on the emulator with SDL GPU on Vulkan, offscreen: --caps,
            the three golden image checks, PNGs pulled to Build/AndroidRender, the device's Vulkan JSON (--gpu MODE)


Nothing is hard-coded: every folder is found, in this order, through an environment variable, then a `.tooling`
folder next to the checkout (`.tooling/android-sdk`, `.tooling/android-avd`, `.tooling/gradle-home`), then the
usual install folders:
  ANDROID_HOME or ANDROID_SDK_ROOT   SDK          ANDROID_NDK_HOME   NDK (else the newest under <sdk>/ndk)
  JAVA_HOME                          JDK 17 or 21 (else %ProgramFiles%/Eclipse Adoptium, %ProgramFiles%/Java)
  ANDROID_AVD_HOME                   AVD folder (else ~/.android/avd, where Android Studio puts its images)
  GRADLE_USER_HOME                   Gradle cache (else ~/.gradle, Gradle's own default)

Gradle runs offline when its cache holds the Android plugin of the generated project; on a new machine it fetches what it needs.
--offline and --online decide it instead.

Baseline: minSdk 29 (Android 10); compileSdk and targetSdk 36. The native Vulkan renderer needs a Vulkan 1.3 device (the manifest
declares that feature, not required); the shaders and the SDL fallback renderers target Vulkan 1.1, which phones below 1.3 run.
A built APK shows that it compiles; a logged startup on the emulator shows that it runs.
"""

import argparse
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

compile_shaders = tool_common.load_tool("CompileShaders")
WORKSPACE = ROOT.parent  # the folder that holds the checkout
SDL_DIR = ROOT / "ThirdParty" / "sdl"
PACKAGE = "org.prismlab.editor"
APP_NAME = "PrismLab"  # shown under the icon and in the list of recent apps
ACTIVITY = ".EditorActivity"  # SDL's create-android-project.py names it from the last package component
MAIN_SOURCE = ROOT / "Source" / "Editor" / "Main.cpp"
HOST_PARENT = ROOT / "Build" / "AndroidHost"
LOG_DIR = ROOT / "Build" / "AndroidLogs"
MIN_SDK = 29
SHOW_SIZE = "1280x720"  # window and screen size of `show` (wide enough for the whole editor; --size changes it)
DISPLAY_SIZE = "1280x720"  # emulator display during `run` (logical size, set with wm size)
TARGET_SDK = 36
COMPILE_SDK = 36
ABIS = ("x86_64", "arm64-v8a")
FRAMES_LOG = "rendered 3 frames"  # printed by Source/Editor/EditorHostFrameLoop.cpp through core::Log (logcat tag "engine")
WINDOWS = os.name == "nt"


def first_existing(candidates):
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return Path(candidate)

    return None


def find_sdk():
    return first_existing(
        [
            os.environ.get("ANDROID_HOME"),
            os.environ.get("ANDROID_SDK_ROOT"),
            WORKSPACE / ".tooling" / "android-sdk",
            Path(os.environ.get("LOCALAPPDATA", "")) / "Android" / "Sdk",
        ]
    )


def find_ndk(sdk):
    if os.environ.get("ANDROID_NDK_HOME") and Path(os.environ["ANDROID_NDK_HOME"]).exists():
        return Path(os.environ["ANDROID_NDK_HOME"])

    if sdk and (sdk / "ndk").exists():
        versions = sorted(
            (p for p in (sdk / "ndk").iterdir() if (p / "build" / "cmake" / "android.toolchain.cmake").exists()),
            key=lambda p: [int(x) if x.isdigit() else 0 for x in re.split(r"\D+", p.name)],
        )

        if versions:
            return versions[-1]

    return None


def gradle_ndk_lines(sdk, ndk):
    """The NDK lines of build.gradle. Gradle looks for a version under <sdk>/ndk only, where the folder has its name; an NDK
    anywhere else (ANDROID_NDK_HOME) is named by its folder too, with the version its source.properties holds."""

    if Path(ndk).parent == Path(sdk) / "ndk":
        return f'ndkVersion = "{Path(ndk).name}"'

    properties = Path(ndk) / "source.properties"
    text = properties.read_text(encoding="utf-8", errors="replace") if properties.is_file() else ""
    revision = re.search(r"^Pkg\.Revision\s*=\s*(\S+)", text, re.MULTILINE)
    version = f'ndkVersion = "{revision.group(1) if revision else Path(ndk).name}"'
    folder = Path(ndk).as_posix().replace("'", "\\'")  # a Groovy string in single quotes

    return f"{version}\n    ndkPath = '{folder}'"


def find_sdk_cmake(sdk):
    """The newest SDK CMake folder (3.22.1 before 3.9.0 by number, not by text); None when there is none."""

    if not sdk or not (sdk / "cmake").is_dir():
        return None

    versions = sorted(
        (p for p in (sdk / "cmake").iterdir() if p.is_dir() and any(n.is_file() for n in (p / "bin").glob("ninja*"))),
        key=lambda p: [int(x) if x.isdigit() else 0 for x in re.split(r"\D+", p.name)],
    )

    return versions[-1] if versions else None


def java_major(home):
    java = Path(home) / "bin" / ("java.exe" if WINDOWS else "java")

    if not java.exists():
        return None

    result = subprocess.run([str(java), "-version"], capture_output=True, text=True)
    match = re.search(r'version "(\d+)', result.stderr + result.stdout)

    return int(match.group(1)) if match else None


def find_jdk():
    candidates = [os.environ.get("JAVA_HOME")]
    program_files = os.environ.get("ProgramFiles", "")

    for base in (
        Path(program_files) / "Eclipse Adoptium" if program_files else "",
        Path(program_files) / "Java" if program_files else "",
        "/usr/lib/jvm",
    ):
        if base and Path(base).exists():
            candidates += sorted((str(p) for p in Path(base).iterdir()), reverse=True)

    for candidate in candidates:
        if candidate and java_major(candidate) in (17, 21):
            return Path(candidate)

    return None


def discover():
    sdk = find_sdk()
    ndk = find_ndk(sdk)
    jdk = find_jdk()
    avd_home = first_existing(
        [os.environ.get("ANDROID_AVD_HOME"), WORKSPACE / ".tooling" / "android-avd", Path.home() / ".android" / "avd"]
    )
    # Gradle creates the folder the variable names, so it counts before it exists
    gradle_home = os.environ.get("GRADLE_USER_HOME") or first_existing([WORKSPACE / ".tooling" / "gradle-home"])
    exe = ".exe" if WINDOWS else ""
    # packages of their own, which an SDK for building alone does not have
    adb = first_existing([sdk / "platform-tools" / f"adb{exe}"]) if sdk else None
    emulator = first_existing([sdk / "emulator" / f"emulator{exe}"]) if sdk else None

    found = dict(
        sdk=sdk,
        ndk=ndk,
        jdk=jdk,
        avd_home=avd_home,
        gradle_home=gradle_home,
        adb=adb,
        emulator=emulator,
        sdk_cmake=None,
        avds=[],
    )

    found["sdk_cmake"] = find_sdk_cmake(sdk)

    if avd_home:
        found["avds"] = sorted(p.stem for p in Path(avd_home).glob("*.ini"))

    return found


def avd_config_file(found, avd):
    """The config.ini of `avd`. `<avd>.ini` names its folder, which is another one after `avdmanager create avd -p` or a rename."""

    avd_home = Path(found["avd_home"])
    pointer = avd_home / f"{avd}.ini"
    text = pointer.read_text(encoding="utf-8", errors="replace") if pointer.is_file() else ""
    folder = re.search(r"^path\s*=\s*(.+?)\s*$", text, re.MULTILINE)

    if folder and (Path(folder.group(1)) / "config.ini").is_file():
        return Path(folder.group(1)) / "config.ini"

    return avd_home / f"{avd}.avd" / "config.ini"


def image_abis(found, avd):
    """The ABIs the system image of `avd` runs (its build.prop abilist; a translated ABI is listed too). Empty: unknown."""

    config = avd_config_file(found, avd)

    if not config.is_file():
        return []

    sysdir = re.search(r"^image\.sysdir\.1\s*=\s*(.+?)\s*$", config.read_text(encoding="utf-8", errors="replace"), re.MULTILINE)

    if not sysdir:
        return []

    properties = Path(found["sdk"]) / sysdir.group(1).replace("\\", "/") / "build.prop"

    if not properties.is_file():
        return []

    # Newer images name the property ro.system.product.cpu.abilist, API 29 images ro.product.cpu.abilist.
    listed = re.search(
        r"^ro\.(?:system\.)?product\.cpu\.abilist=(.*)$", properties.read_text(encoding="utf-8", errors="replace"), re.MULTILINE
    )

    return [name.strip() for name in listed.group(1).split(",") if name.strip()] if listed else []


def choose_avd(found, avd, abi):
    """The named AVD, or the one that runs `abi` with the fewest other ABIs (an image without translation first). Exits when
    no image runs `abi`."""

    candidates = [avd] if avd else found["avds"]
    able = sorted((len(image_abis(found, name)), name) for name in candidates if abi in image_abis(found, name))

    if not able:
        shown = ", ".join(f"{name} ({', '.join(image_abis(found, name)) or 'unknown'})" for name in candidates)
        raise SystemExit(f"Android.py: no emulator image here runs {abi}: {shown}")

    return able[0][1]


SOFTWARE_GPU_MODE = "swiftshader_indirect"
HOST_GPU_MODE = "host"
LAST_API_WITHOUT_SOFTWARE_GPU = 29  # the API 29 image freezes the emulator on the first Vulkan frame with the software GPU


def image_api_level(found, avd):
    """The Android API level of the system image of `avd` (its `image.sysdir.1` names `android-NN`); 0: unknown."""

    config = avd_config_file(found, avd)

    if not config.is_file():
        return 0

    sysdir = re.search(r"^image\.sysdir\.1\s*=\s*(.+?)\s*$", config.read_text(encoding="utf-8", errors="replace"), re.MULTILINE)
    level = re.search(r"android-(\d+)", sysdir.group(1)) if sysdir else None

    return int(level.group(1)) if level else 0


def choose_gpu_mode(requested, api_level):
    """(emulator -gpu mode, the line saying why or an empty string). An explicit `--gpu` is kept; without one the software GPU is
    used, except on an image of API 29 or older (a known level), where it freezes the emulator on the first Vulkan frame and the
    host GPU is used."""

    if requested:
        return requested, ""

    if 0 < api_level <= LAST_API_WITHOUT_SOFTWARE_GPU:
        return HOST_GPU_MODE, (
            f"-gpu {HOST_GPU_MODE}: the API {api_level} image freezes the emulator on the first Vulkan frame with "
            f"{SOFTWARE_GPU_MODE} (pass --gpu {SOFTWARE_GPU_MODE} to force it)"
        )

    return SOFTWARE_GPU_MODE, ""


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

    for key in ("sdk", "ndk", "jdk", "adb", "emulator", "sdk_cmake", "avd_home"):
        print(f"{key:<12}{found[key] if found[key] else 'MISSING'}")

    print(f"{'gradle_home':<12}{found['gradle_home'] or f'{default_gradle_home()} (Gradle creates it)'}")
    print(f"{'avds':<12}{', '.join(found['avds']) or 'MISSING'}")
    print(f"{'baseline':<12}minSdk {MIN_SDK}, target {TARGET_SDK}, SDL pin {sdl_pin_commit()}")

    return 1 if missing(found, ("sdk", "ndk", "jdk")) else 0


def sdl_pin_commit():
    if not (SDL_DIR / ".git").exists():  # without this check git would answer with this repository's own commit
        return "not checked out (run python -I Tools/Deps.py init)"

    result = subprocess.run(["git", "rev-parse", "--short=8", "HEAD"], cwd=SDL_DIR, capture_output=True, text=True)

    return result.stdout.strip() or "?"


RENDER_VARIANT = "-render"  # host folder suffix of the render-only APK (Tools/Android.py render)


def host_dir(abi, variant=""):
    return HOST_PARENT / (abi + variant) / PACKAGE


def replace_once(text, old, new):
    if old not in text:
        raise SystemExit(f"Android.py: the SDL Android template changed; text not found: {old}")

    return text.replace(old, new)


# The editor runs landscape only, turning between the two landscape sides with the device (Platform/Android/EditorActivity.java
# asks for the same at start, and the native side sets SDL_HINT_ORIENTATIONS to both landscape sides).
EDITOR_SCREEN_ORIENTATION = "sensorLandscape"


def lock_editor_orientation(manifest):
    """The AndroidManifest.xml text with android:screenOrientation="sensorLandscape" on the EditorActivity element (replacing
    any orientation it had). Exits when the manifest has no such activity."""

    pattern = re.compile(r'<activity\b[^>]*android:name="[^"]*' + re.escape(ACTIVITY.lstrip(".")) + r'"[^>]*>', re.S)
    match = pattern.search(manifest)

    if match is None:
        raise SystemExit("Android.py: the SDL Android template changed; no EditorActivity element in AndroidManifest.xml")

    element = re.sub(r'\s*android:screenOrientation="[^"]*"', "", match.group(0))
    element = element.replace("<activity", f'<activity android:screenOrientation="{EDITOR_SCREEN_ORIENTATION}"', 1)

    return manifest[: match.start()] + element + manifest[match.end() :]


# SDL opens content:// files in Java and catches only FileNotFoundException. A file the app may not open any more (deleted, or its
# access was withdrawn) throws a SecurityException, which then stays pending in the native code and ends the app at a later Java
# call; SDL also takes the 0 the failed call left behind for the file's descriptor. Caught here, the call returns -1 as for a
# missing file, and the editor reports it.
SDL_ACTIVITY_FILE = Path("app/src/main/java/org/libsdl/app/SDLActivity.java")  # in the generated project
SDL_CONTENT_FILE_CATCH = "catch (FileNotFoundException e)"


def catch_refused_files(source):
    """The text of SDLActivity.java whose openFileDescriptor also returns -1 for a file Android refuses to open. Exits when the
    template has not exactly one such catch."""

    if source.count(SDL_CONTENT_FILE_CATCH) != 1:
        raise SystemExit("Android.py: the SDL Android template changed; expected one 'FileNotFoundException' catch in SDLActivity.java")

    return source.replace(SDL_CONTENT_FILE_CATCH, "catch (FileNotFoundException | RuntimeException e)")


# Phone packaging: declare Vulkan as optional and handle configuration changes.
# The native renderer wants Vulkan 1.3 (0x403000); phones below it run the SDL GPU path, so the feature is declared but not required
# (a required feature would hide the app from those phones in a store).
VULKAN_FEATURE = '    <uses-feature android:name="android.hardware.vulkan.version" android:version="0x403000" android:required="false" />\n'
# The SDL template lists no mcc, mnc or touchscreen change; without them a SIM or a touchscreen change restarts the activity, and
# SDL quits on destroy. `density` is left out on purpose: SDL3 on Android sends no display-scale event after start-up (nativeSetScreenResolution
# runs from surfaceChanged only), so handling it would keep a stale UI scale; today a density change restarts the app at the new scale.
# Add it together with an EditorActivity.onConfigurationChanged hook that calls SDL_SetDisplayContentScale.
EXTRA_CONFIG_CHANGES = ("mcc", "mnc", "touchscreen")


def declare_phone_packaging(manifest):
    """The AndroidManifest.xml text with the Vulkan uses-feature declared (not required) and the EditorActivity handling the
    mcc, mnc and touchscreen configuration changes itself. Applying it again changes nothing. Exits when the manifest
    has no EditorActivity element."""

    if "android.hardware.vulkan.version" not in manifest:
        anchor = re.search(r'[ \t]*<uses-feature android:glEsVersion="[^"]*"\s*/>[ \t]*\n', manifest)

        if anchor is None:
            raise SystemExit("Android.py: the SDL Android template changed; no glEsVersion uses-feature in AndroidManifest.xml")

        manifest = manifest[: anchor.end()] + VULKAN_FEATURE + manifest[anchor.end() :]

    pattern = re.compile(r'<activity\b[^>]*android:name="[^"]*' + re.escape(ACTIVITY.lstrip(".")) + r'"[^>]*>', re.S)
    match = pattern.search(manifest)

    if match is None:
        raise SystemExit("Android.py: the SDL Android template changed; no EditorActivity element in AndroidManifest.xml")

    element = match.group(0)
    changes = re.search(r'android:configChanges="([^"]*)"', element)

    if changes is None:
        element = element.replace("<activity", f'<activity android:configChanges="{"|".join(EXTRA_CONFIG_CHANGES)}"', 1)
    else:
        present = [name for name in changes.group(1).split("|") if name]
        merged = "|".join(present + [name for name in EXTRA_CONFIG_CHANGES if name not in present])
        element = element.replace(changes.group(0), f'android:configChanges="{merged}"')

    return manifest[: match.start()] + element + manifest[match.end() :]


def host_metagen():
    """metagen built for this machine (Tools/Toolchains.py host-metagen): the APK's CMake run generates its reflection code
    with it, because a metagen built for Android could not run here."""

    path, log = tool_common.load_tool("Toolchains").host_metagen()

    if path is None:
        raise SystemExit("Android.py: could not build Tools/Metagen for this machine:\n" + "\n".join(log.strip().splitlines()[-25:]))

    return path


def copy_bundled_content(assets):
    """Packs the guided tours (Help > Tours, --tour) into assets/Tours, the MaterialX examples into assets/Examples and the
    showcase models and environments into assets/Models (about 24 MB, listed by its Bundled.txt for the Model Viewer); the editor
    reads them with SDL_LoadFile (Editor/BundledFile.h)."""

    for source, folder, pattern in (
        (ROOT / "Source" / "Editor" / "Tours", "Tours", "*.tour.json"),
        (ROOT / "Examples", "Examples", "*.mtlx"),
        (ROOT / "Assets", "Models", "*.glb"),
        (ROOT / "Assets", "Models", "*.exr"),
        (ROOT / "Assets", "Models", "Bundled.txt"),
    ):
        (assets / folder).mkdir(parents=True, exist_ok=True)

        for file in sorted(source.glob(pattern)):
            shutil.copyfile(file, assets / folder / file.name)


def set_app_version(gradle_text, version):
    """SDL's template gives every app version 1.0 with the code 1; the app info of the phone shows them."""

    text = replace_once(gradle_text, "versionCode 1\n", f"versionCode {tool_common.version_code(version)}\n")

    return replace_once(text, 'versionName "1.0"', f'versionName "{version}"')


def generate_host(abi, found, render_app=False):
    need = missing(found, ("sdk", "ndk", "jdk"))

    if need:
        raise SystemExit("Android.py: missing " + ", ".join(need) + " (run `doctor`)")

    generator = SDL_DIR / "build-scripts" / "create-android-project.py"

    if not generator.exists():
        raise SystemExit("Android.py: SDL source missing; run python -I Tools/Deps.py init")

    metagen = host_metagen()
    host = host_dir(abi, RENDER_VARIANT if render_app else "")

    if host.exists():
        # delete only the generated folder, after checking it sits where this script puts it
        if host.resolve().parent.parent != HOST_PARENT.resolve():
            raise SystemExit(f"Android.py: refusing to delete {host}")

        shutil.rmtree(host)

    host.parent.mkdir(parents=True, exist_ok=True)

    result = subprocess.run(
        [sys.executable, str(generator), "--output", str(host.parent), PACKAGE, str(MAIN_SOURCE)],
        env=environment(found),
        capture_output=True,
        text=True,
    )

    if result.returncode != 0:
        raise SystemExit("Android.py: SDL project generator failed:\n" + result.stdout + result.stderr)

    gradle = host / "app" / "build.gradle"
    text = gradle.read_text(encoding="utf-8")
    text = re.sub(r"compileSdkVersion \d+", f"compileSdkVersion {COMPILE_SDK}", text)
    text = replace_once(text, 'ndkVersion = "28.2.13676358"', gradle_ndk_lines(found["sdk"], found["ndk"]))
    text = replace_once(text, "minSdkVersion 21", f"minSdkVersion {MIN_SDK}")
    text = set_app_version(text, tool_common.project_version())
    text = re.sub(r"targetSdkVersion \d+", f"targetSdkVersion {TARGET_SDK}", text)

    text = replace_once(
        text,
        'arguments "-DANDROID_PLATFORM=android-21", "-DANDROID_STL=c++_static"',
        f'arguments "-DANDROID_PLATFORM=android-{MIN_SDK}", "-DANDROID_STL=c++_shared", "-DPRISMLAB_BUILD_TESTS=OFF", '
        + f'"-DMETAGEN_EXECUTABLE={metagen.as_posix()}"'
        + (', "-DPRISMLAB_ANDROID_RENDER_APP=ON"' if render_app else ""),
    )

    text = replace_once(text, "abiFilters 'arm64-v8a'", f"abiFilters '{abi}'")
    cmake_lists = (ROOT / "CMakeLists.txt").as_posix().replace("'", "\\'")  # a Groovy string in single quotes
    text = replace_once(text, "path 'jni/CMakeLists.txt'", f"path file('{cmake_lists}')")
    gradle.write_text(text, encoding="utf-8", newline="")
    # the project-local SDK path keeps the global configuration untouched
    (host / "local.properties").write_text("sdk.dir=" + found["sdk"].as_posix(), encoding="utf-8", newline="")
    # Activity with the command line (--es args "--scene showcase") and the touch self test (--ez touchtest true).
    sources = host / "app" / "src" / "main" / "java" / PACKAGE.replace(".", "/")

    for name in ("EditorActivity.java", "CommandLine.java"):
        shutil.copyfile(ROOT / "Platform" / "Android" / name, sources / name)

    # The name under the icon and in the list of recent apps: the template calls every app "Game".
    strings = host / "app" / "src" / "main" / "res" / "values" / "strings.xml"
    named = replace_once(strings.read_text(encoding="utf-8"), '"app_name">Game<', f'"app_name">{APP_NAME}<')
    strings.write_text(named, encoding="utf-8", newline="")
    sdl_activity = host / SDL_ACTIVITY_FILE
    sdl_activity.write_text(catch_refused_files(sdl_activity.read_text(encoding="utf-8")), encoding="utf-8", newline="")
    manifest = host / "app" / "src" / "main" / "AndroidManifest.xml"
    manifest.write_text(
        declare_phone_packaging(lock_editor_orientation(manifest.read_text(encoding="utf-8"))), encoding="utf-8", newline=""
    )
    # Bundled fonts: SDL_LoadFile("Fonts/...") reads them from the APK assets on Android.
    shutil.copytree(ROOT / "ThirdParty" / "fonts", host / "app" / "src" / "main" / "assets" / "Fonts", dirs_exist_ok=True)
    copy_bundled_content(host / "app" / "src" / "main" / "assets")
    print(f"generated {abi} host: {host}")

    return host


def run_logged(command, cwd, env, log_name):
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(command, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
    (LOG_DIR / log_name).write_text(result.stdout + result.stderr, encoding="utf-8")

    return result.returncode, result.stdout + result.stderr


def compile_fixed_shaders(host, out_dir, found, log_name, spirv_only=True, require_shaders=False):
    """Compiles Source/Render/Shaders into out_dir with the GpuStructs.generated.hlsli of the native build under `host`
    (Gradle builds only the native libraries). Returns True when SPIR-V blobs are there. Without DXC: exits when
    require_shaders, else warns and returns False. A compile error always exits."""

    # metagen writes it during the native build (the HLSL of the structs tagged .Hlsl = true); several build folders: the newest.
    generated = sorted(host.rglob("GpuStructs.generated.hlsli"), key=lambda path: path.stat().st_mtime, reverse=True)

    if not generated:
        raise SystemExit(f"Android.py: GpuStructs.generated.hlsli not found under {host} (metagen writes it during the native build)")

    command = [
        sys.executable,
        "-I",
        str(ROOT / "Tools" / "CompileShaders.py"),
        str(ROOT / "Source" / "Render" / "Shaders"),
        str(out_dir),
        "--include-dir",
        str(generated[0].parent),
    ]

    if not require_shaders:  # else a run without DXC would leave the blobs of an earlier one in out_dir, which look compiled
        command.append("--allow-missing")

    if spirv_only:
        command.append("--spirv-only")

    code, out = run_logged(command, ROOT, environment(found), log_name)
    compiled = any(out_dir.glob("*.spv"))

    if code != 0 or (require_shaders and not compiled):
        raise SystemExit("Android.py: shader compilation failed or DXC is missing: " + out[-800:])

    if not compiled:
        print("warning: DXC not found; fixed GPU shaders were not bundled")

    return compiled


# The blobs the editor's turned UI pipeline loads (Source/Editor/VulkanPreRotation.cpp). Without them
# CreateVulkanPreRotation fails and every landscape frame is dropped: a black screen.
PRE_ROTATION_BLOBS = ("PreRotation.VSImGuiTurned.spv", "PreRotation.PSImGuiTurned.spv")


def require_pre_rotation_blobs(shaders_dir):
    """Exits when a PreRotation blob is not in shaders_dir: an APK without it shows a black screen in landscape, so it must
    not be packed."""

    missing = [name for name in PRE_ROTATION_BLOBS if not (Path(shaders_dir) / name).is_file()]

    if missing:
        raise SystemExit(
            "Android.py: the APK would show a black screen in landscape; missing in "
            + f"{shaders_dir}: {', '.join(missing)} (is DXC installed? run `doctor`)"
        )


def remove_shader_bookkeeping(shaders_dir):
    """Deletes what CompileShaders.py keeps for its own next run from a shader folder that is about to be packed."""

    for pattern in compile_shaders.BOOKKEEPING_PATTERNS:
        for path in Path(shaders_dir).glob(pattern):
            path.unlink()


ANDROID_PLUGIN = "com.android.tools.build"  # the Gradle plugin the generated project asks for, `<group>:gradle:<version>`


def default_gradle_home():
    """Where Gradle keeps its cache when GRADLE_USER_HOME is not set."""

    return Path.home() / ".gradle"


def is_gradle_cache_filled(host, gradle_home):
    """Whether the Gradle home holds the Android plugin in the version that the generated project asks for, and the resource packer
    of that version: Gradle fetches the packer only when it packs the APK, so an earlier stop leaves the plugin alone."""

    build_file = host / "build.gradle"
    version = re.search(re.escape(ANDROID_PLUGIN) + r":gradle:([\w.-]+)", build_file.read_text("utf-8")) if build_file.is_file() else None

    if not version:
        return False

    modules = Path(gradle_home) / "caches" / "modules-2" / "files-2.1" / ANDROID_PLUGIN

    return (modules / "gradle" / version[1]).is_dir() and any(modules.glob(f"aapt2/{version[1]}-*"))


def is_gradle_offline(host, found):
    if found.get("is_offline") is not None:
        return found["is_offline"]

    return is_gradle_cache_filled(host, found.get("gradle_home") or default_gradle_home())


def run_gradle(host, found, task, log_name):
    """Runs one Gradle task of the generated host. Returns (exit code, output)."""

    gradlew = host / ("gradlew.bat" if WINDOWS else "gradlew")
    network = ["--offline"] if is_gradle_offline(host, found) else []

    return run_logged(
        [str(gradlew), "-PBUILD_WITH_CMAKE", task, *network, "--no-daemon", "--console=plain"], host, environment(found), log_name
    )


def gradle_failed(out, log_name):
    print("\n".join(out.strip().splitlines()[-40:]))

    if "offline mode" in out:
        print("Android.py: the Gradle cache lacks something this build needs: run the command once with --online")

    raise SystemExit(f"Android.py: APK build failed (full log Build/AndroidLogs/{log_name})")


def build_apk(abi, found, render_app=False, shaders=None, preview_cache_tool=None):
    host = generate_host(abi, found, render_app)  # always: it takes seconds and keeps the host equal to the template and fonts
    # decided once: the first Gradle run fills a part of the cache, and the second one still needs the network for the rest
    gradle_found = {**found, "is_offline": is_gradle_offline(host, found)}
    assets = host / "app" / "src" / "main" / "assets"

    if shaders and not render_app:
        bookkeeping = shutil.ignore_patterns(*compile_shaders.BOOKKEEPING_PATTERNS)
        shutil.copytree(shaders, assets / "Shaders", dirs_exist_ok=True, ignore=bookkeeping)
        tool_common.generate_preview_cache(shaders, assets / "preview_cache", preview_cache_tool)
        require_pre_rotation_blobs(assets / "Shaders")
    elif not render_app:
        # The shaders need a header the native build generates, and must be in assets before assembleDebug packages them.
        native_log = f"gradle-native-{abi}.log"
        code, out = run_gradle(host, gradle_found, "externalNativeBuildDebug", native_log)

        if code != 0:
            gradle_failed(out, native_log)

        compile_fixed_shaders(host, assets / "Shaders", found, f"shaders-{abi}.log", spirv_only=True, require_shaders=False)
        remove_shader_bookkeeping(assets / "Shaders")
        require_pre_rotation_blobs(assets / "Shaders")

    code, out = run_gradle(host, gradle_found, "assembleDebug", f"gradle-{abi}.log")
    apk = host / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk"

    if code != 0 or not apk.exists():
        gradle_failed(out, f"gradle-{abi}.log")

    print(f"APK built: {apk} ({apk.stat().st_size // 1024} KiB)")

    # Android 15 devices with 16 KB pages refuse a library whose segments are aligned to 4 KB: say so now, not on a device.
    try:
        alignment_problems, _ = tool_common.load_tool("CheckBinaries").check_apk(apk)
    except (zipfile.BadZipFile, OSError) as error:
        alignment_problems = []
        print(f"warning: {apk.name} could not be read, so its 16 KB page alignment was not checked ({error})")

    for problem in alignment_problems:
        print(
            f"warning: not aligned for 16 KB pages: {problem} "
            "(a library segment: link with -Wl,-z,max-page-size=16384 or use NDK r28 or newer; a zip offset: Android Gradle plugin 8.5.1 "
            "or newer, or zipalign -P 16)"
        )

    return apk


def device_shell_quoted(text):
    """`text` as one word for the shell `adb shell` runs on the device: in single quotes, a quote inside it closed, escaped and reopened,
    so an argument holding ' or a space reaches the app as written and is never run as shell text."""

    return "'" + text.replace("'", "'\\''") + "'"


def adb(found, serial, *args, timeout=60):
    command = [str(found["adb"])] + (["-s", serial] if serial else []) + list(args)
    result = subprocess.run(
        command, env=environment(found), capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout
    )

    return result.returncode, result.stdout + result.stderr


def kill_emulator(found, serial):
    """Asks the emulator to quit. False when adb did not answer in time (a hung emulator keeps running)."""

    try:
        code, _ = adb(found, serial, "emu", "kill")
    except subprocess.TimeoutExpired:
        return False

    return code == 0


def end_process_tree(process):
    """Ends an emulator that does not answer: `emulator` starts the virtual machine as a process of its own."""

    tool_common.load_tool("Toolchains").kill_tree(process)


def emulator_serial(found):
    _, out = adb(found, None, "devices")

    for line in out.splitlines():
        match = re.match(r"^(emulator-\d+)\s+\S+$", line)

        if match:
            return match.group(1)

    return None


def is_listed(found, serial, state=r"\S+"):
    """True when adb lists this serial in the given state (any state by default)."""

    _, out = adb(found, None, "devices")

    return any(re.match(rf"^{serial}\s+{state}$", line) for line in out.splitlines())


def wait_for_emulator(found, serial, process, deadline):
    """Waits until this run's own emulator is connected; another emulator on the host does not count."""

    while not is_listed(found, serial, "device") and process.poll() is None and time.time() < deadline:
        time.sleep(2)

    if process.poll() is not None:
        raise SystemExit("Android.py: the emulator ended before it connected to adb")

    if not is_listed(found, serial, "device"):
        raise SystemExit("Android.py: the emulator did not connect to adb")


def next_emulator_port(found):
    _, out = adb(found, None, "devices")
    occupied = {int(match.group(1)) for line in out.splitlines() if (match := re.match(r"^emulator-(\d+)\s+\S+$", line))}

    return next(port for port in range(5554, 5684, 2) if port not in occupied)


def screencap(found, serial, path):
    """Screenshot of the emulator display (what is really on screen) through adb exec-out screencap."""

    command = [str(found["adb"]), "-s", serial, "exec-out", "screencap", "-p"]
    data = subprocess.run(command, env=environment(found), capture_output=True, timeout=60).stdout
    header = tool_common.read_png_header(data)

    if header is None:
        return f"screencap FAILED ({len(data)} bytes)"

    path.write_bytes(data)
    width, height = header[:2]

    return f"screenshot {path.relative_to(ROOT).as_posix()} ({width}x{height}, {len(data) // 1024} KiB)"


def canvas_view_changes(text):
    return [tuple(float(v) for v in m.groups()) for m in re.finditer(r"canvas view: zoom ([\d.]+) pan ([-\d.]+) ([-\d.]+)", text)]


def touch_test(found, serial, shot_path, wait_seconds=60):
    """Reads the log of the in-app touch self test (Platform/Android/EditorActivity.java, intent extra touchtest):
    a two-finger pinch out, then a two-finger drag, injected into the window; the app logs every canvas view change."""

    deadline = time.time() + wait_seconds
    log = ""

    while time.time() < deadline:
        time.sleep(3)
        _, log = adb(found, serial, "logcat", "-d", "-v", "brief")

        if "touch test done" in log:
            break

    evidence = []

    if "touch test done" not in log:
        return False, ["touch FAILED: the touch self test did not finish"]

    start = log.find("touch test start")
    pinch_end = log.find("pinch end", start) if start >= 0 else -1
    drag_end = log.find("drag end", pinch_end) if pinch_end >= 0 else -1

    if min(start, pinch_end, drag_end) < 0:
        return False, ["touch FAILED: the log is missing a start, pinch end, or drag end marker"]

    before = canvas_view_changes(log[:start])
    during_pinch = canvas_view_changes(log[start:pinch_end])
    during_drag = canvas_view_changes(log[pinch_end:drag_end])
    zoom_before = before[-1][0] if before else 1.0
    zoom_after = during_pinch[-1][0] if during_pinch else zoom_before
    pan_pinch = during_pinch[-1][1:] if during_pinch else (before[-1][1:] if before else (0.0, 0.0))
    pan_drag = during_drag[-1][1:] if during_drag else pan_pinch
    zoomed = zoom_after > zoom_before * 1.2
    panned = abs(pan_drag[0] - pan_pinch[0]) > 5.0 or abs(pan_drag[1] - pan_pinch[1]) > 5.0
    evidence.append(screencap(found, serial, shot_path))
    evidence.append(
        f"touch (injected two-finger events): pinch out zoom {zoom_before:.3f} -> {zoom_after:.3f} ({'OK' if zoomed else 'FAILED'})"
    )
    evidence.append(
        f"two-finger drag: pan {pan_pinch[0]:.1f},{pan_pinch[1]:.1f} -> {pan_drag[0]:.1f},{pan_drag[1]:.1f} ({'OK' if panned else 'FAILED'})"
    )

    return zoomed and panned, evidence


def run_on_emulator(
    abi,
    avd,
    found,
    app_args="",
    touch=False,
    boot_timeout=240,
    start_timeout=90,
    size=DISPLAY_SIZE,
    shaders=None,
    preview_cache_tool=None,
    gpu=None,
):
    need = missing(found, ("adb", "emulator", "avd_home"))

    if need or not found["avds"]:
        raise SystemExit("Android.py: missing " + ", ".join(need or ["avd"]))

    avd = choose_avd(found, avd, abi)
    gpu, gpu_reason = choose_gpu_mode(gpu, image_api_level(found, avd))

    if gpu_reason:
        print(gpu_reason, flush=True)

    apk = build_apk(abi, found, shaders=shaders, preview_cache_tool=preview_cache_tool)

    if emulator_serial(found):
        raise SystemExit("Android.py: an emulator is already running; stop it first (this run starts and stops its own)")

    LOG_DIR.mkdir(parents=True, exist_ok=True)
    port = next_emulator_port(found)
    emulator_log = open(LOG_DIR / "emulator.log", "w", encoding="utf-8")

    process = subprocess.Popen(
        [
            str(found["emulator"]),
            "-avd",
            avd,
            "-port",
            str(port),
            "-no-window",
            "-no-audio",
            "-no-boot-anim",
            "-gpu",
            gpu,
            "-no-snapshot-save",
        ],
        env=environment(found),
        stdout=emulator_log,
        stderr=subprocess.STDOUT,
    )

    serial, evidence, ok = f"emulator-{port}", [], False

    try:
        deadline = time.time() + boot_timeout
        wait_for_emulator(found, serial, process, deadline)

        while time.time() < deadline:
            _, out = adb(found, serial, "shell", "getprop", "sys.boot_completed")

            if out.strip() == "1":
                break

            time.sleep(2)
        else:
            raise SystemExit("Android.py: the emulator did not finish booting")

        evidence.append(f"emulator {avd} booted as {serial}")
        # the Android version and the memory page size of the image, so the printed evidence shows what the APK ran on
        _, api = adb(found, serial, "shell", "getprop", "ro.build.version.sdk")
        _, page_size = adb(found, serial, "shell", "getconf", "PAGE_SIZE")
        evidence.append(f"android api {api.strip()}, page size {page_size.strip()} bytes")

        adb(found, serial, "logcat", "-c")
        code, out = adb(found, serial, "install", "-r", str(apk), timeout=180)

        if code != 0 or "Success" not in out:
            raise SystemExit("Android.py: install failed: " + out.strip())

        evidence.append("apk installed")
        adb(found, serial, "shell", "wm", "size", size if size else "reset")  # the AVD default is a 320x640 phone; the editor wants room
        launch = ["shell", "am", "start", "-n", f"{PACKAGE}/{ACTIVITY}"]

        if app_args:
            launch += ["--es", "args", device_shell_quoted(app_args)]  # the device shell splits at spaces, so quote for it

        if touch:
            launch += ["--ez", "touchtest", "true"]

        code, out = adb(found, serial, *launch)

        if code != 0 or "Error" in out:
            raise SystemExit("Android.py: launch failed: " + out.strip())

        log = ""
        deadline = time.time() + start_timeout

        while time.time() < deadline:
            time.sleep(3)
            _, log = adb(found, serial, "logcat", "-d", "-v", "brief")

            if FRAMES_LOG in log:
                break

        time.sleep(3)  # a few more frames before the screenshot
        scene = (re.search(r"--scene\s+(\w+)", app_args) or [None, "default"])[1]
        evidence.append(screencap(found, serial, LOG_DIR / f"screen-{abi}-{scene}.png"))
        touch_ok = True

        if touch:
            touch_ok, touch_evidence = touch_test(found, serial, LOG_DIR / f"screen-{abi}-{scene}-touch.png")
            evidence += touch_evidence
            time.sleep(1)
            _, log = adb(found, serial, "logcat", "-d", "-v", "brief")

        (LOG_DIR / f"logcat-{abi}.txt").write_text(log, encoding="utf-8")
        _, pid = adb(found, serial, "shell", "pidof", PACKAGE)
        sdl_lines = [line for line in log.splitlines() if "SDL" in line]
        engine_lines = [line for line in log.splitlines() if re.search(r"\bengine\b", line) and "rendered" in line]
        evidence.append(f"process pid {pid.strip() or 'NONE'}")
        evidence.append(f"{len(sdl_lines)} SDL log lines")
        evidence += engine_lines[:2]
        ok = bool(pid.strip()) and FRAMES_LOG in log and bool(sdl_lines) and touch_ok

        if not ok:
            evidence.append("FAILED: need a live process, SDL log lines and the line '" + FRAMES_LOG + "'")
    finally:
        if process.poll() is None:  # an emulator that ended by itself leaves its port to whoever has it now
            if not kill_emulator(found, serial):
                evidence.append("adb emu kill failed: stopping the emulator process")
                end_process_tree(process)

        try:
            process.wait(timeout=60)
        except subprocess.TimeoutExpired:
            end_process_tree(process)

        emulator_log.close()

        try:
            evidence.append("emulator stopped" + ("" if not is_listed(found, serial) else " (STILL LISTED)"))
        except subprocess.TimeoutExpired:
            evidence.append("adb device listing timed out")

    print("\n".join(evidence))

    return 0 if ok else 1


INTERNAL_DIR = f"/data/data/{PACKAGE}/files"  # the app writes its output here (the shared storage path is not writable for it); adb reads it with run-as

RENDER_GOLDENS = (  # (golden file, tool option that renders and compares it)
    ("PreviewSphere.png", "--golden-check"),
    ("ViewerMaterialGrid.png", "--viewer-golden"),
    ("ViewerLitGrid.png", "--viewer-lights-golden"),
)

RENDER_LOG_DIR = ROOT / "Build" / "AndroidRender"
DEVICE_TRANSFER_DIR = "/data/local/tmp/prismlab-transfer"  # adb can write here and run-as can read it
EXIT_SKIPPED = 77  # a render run that has no suitable GPU; `render` ends with it when every run did
APP_START_GRACE_SECONDS = 15  # the app has its process well before this; afterwards a missing process means it crashed
RENDER_TIMEOUT_SECONDS = 120
SWIFTSHADER_RENDER_TIMEOUT_SECONDS = 300


def clear_render_outputs():
    """Remove artifacts from previous render sessions, keeping the compiled shader directory."""

    RENDER_LOG_DIR.mkdir(parents=True, exist_ok=True)

    for pattern in ("run-*.txt", "android-*.png", "emulator.log", "vkjson.txt", "logcat.txt", "report.txt"):
        for path in RENDER_LOG_DIR.glob(pattern):
            path.unlink()


def render_timeout_seconds(gpu):
    return SWIFTSHADER_RENDER_TIMEOUT_SECONDS if "swiftshader" in gpu.lower() else RENDER_TIMEOUT_SECONDS


def push_to_app(found, serial, local_dir, remote_name):
    """Copies the files of local_dir into the app's private folder INTERNAL_DIR/remote_name: `adb push` to DEVICE_TRANSFER_DIR, then
    `run-as cp` (the app's folder is not writable for adb). Not through `adb shell ... cat >`: adb on Windows reads its stdin as text
    and stops at the first byte 0x1A, which truncates binary files such as SPIR-V. Every size is checked afterwards."""

    transfer = f"{DEVICE_TRANSFER_DIR}/{remote_name}"
    adb(found, serial, "shell", "rm", "-rf", transfer)
    adb(found, serial, "shell", "mkdir", "-p", transfer)
    files = sorted(path for path in Path(local_dir).iterdir() if path.is_file())

    for path in files:
        code, out = adb(found, serial, "push", str(path), f"{transfer}/{path.name}", timeout=120)

        if code != 0:
            raise SystemExit(f"Android.py: adb push of {path.name} failed: {out.strip()}")

    target = f"{INTERNAL_DIR}/{remote_name}"

    code, out = adb(
        found,
        serial,
        "shell",
        "run-as",
        PACKAGE,
        "sh",
        "-c",
        f"'rm -rf {target} && mkdir -p {target} && cp {transfer}/* {target}/'",
        timeout=120,
    )

    if code != 0:
        raise SystemExit(f"Android.py: copy into the app failed: {out.strip()}")

    adb(found, serial, "shell", "rm", "-rf", transfer)
    _, listing = adb(found, serial, "shell", "run-as", PACKAGE, "sh", "-c", f"'cd {target} && wc -c *'", timeout=60)
    sizes = {match.group(2): int(match.group(1)) for match in re.finditer(r"^\s*(\d+)\s+(\S+)\s*$", listing, re.MULTILINE)}
    wrong = [path.name for path in files if sizes.get(path.name) != path.stat().st_size]

    if wrong:
        raise SystemExit(f"Android.py: wrong size in the app after the copy: {', '.join(wrong[:8])}")


def render_app_run(found, serial, name, arguments, timeout=RENDER_TIMEOUT_SECONDS):
    """Starts the render app with the tool's command line, waits for its output file to end with EXIT=<code>, pulls the file.
    Returns (exit code or None, text)."""

    adb(found, serial, "shell", "am", "force-stop", PACKAGE)
    code, out = adb(found, serial, "shell", "run-as", PACKAGE, "rm", "-f", f"{INTERNAL_DIR}/{name}.txt")

    if code != 0:
        return None, "output cleanup failed: " + out.strip()

    command = f"{arguments} --stdout-file {INTERNAL_DIR}/{name}.txt"
    code, out = adb(found, serial, "shell", "am", "start", "-n", f"{PACKAGE}/{ACTIVITY}", "--es", "args", device_shell_quoted(command))

    if code != 0 or "Error" in out:
        return None, "launch failed: " + out.strip()

    deadline = time.time() + timeout
    started = time.time()
    text = ""

    while time.time() < deadline:
        time.sleep(3)
        _, text = adb(found, serial, "shell", "run-as", PACKAGE, "cat", f"{INTERNAL_DIR}/{name}.txt")
        match = re.search(r"EXIT=(-?\d+)", text)

        if match:
            (RENDER_LOG_DIR / f"run-{name}.txt").write_text(text, encoding="utf-8")

            return int(match.group(1)), text

        if time.time() - started > APP_START_GRACE_SECONDS:
            code, pid = adb(found, serial, "shell", "pidof", PACKAGE)

            if not pid.strip() or code != 0:  # crashed, or the emulator itself is gone: waiting longer shows nothing new
                return None, "process gone before an EXIT= line (%s); output so far:\n%s" % (pid.strip() or "no pid", text)

    return None, "no EXIT= line after %d s; output so far:\n%s" % (timeout, text)


def render_exit_code(exit_codes):
    """The exit code of `render` from those of its runs: 0 when all passed, EXIT_SKIPPED when none had a suitable GPU, else 1."""

    if exit_codes and all(code == EXIT_SKIPPED for code in exit_codes):
        return EXIT_SKIPPED

    return 0 if exit_codes and all(code == 0 for code in exit_codes) else 1


def render_on_emulator(abi, avd, found, gpu, backend, skip_build=False):
    """Runs the SDL GPU renderer (PrismLabRender, built as the main library of a render-only APK) on the Android emulator with
    the Vulkan backend, offscreen: installs the APK, pushes the shaders and the golden images, runs --caps and the golden
    checks, pulls the rendered PNGs to Build/AndroidRender, records the device's Vulkan properties (`cmd gpu vkjson`)."""

    need = missing(found, ("adb", "emulator", "avd_home"))

    if need or not found["avds"]:
        raise SystemExit("Android.py: missing " + ", ".join(need or ["avd"]))

    avd = choose_avd(found, avd, abi)
    gpu, gpu_reason = choose_gpu_mode(gpu, image_api_level(found, avd))

    if gpu_reason:
        print(gpu_reason, flush=True)

    if skip_build:
        apk = host_dir(abi, RENDER_VARIANT) / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk"

        if not apk.exists():
            raise SystemExit(f"Android.py: --skip-build but no APK at {apk}")
    else:
        apk = build_apk(abi, found, render_app=True)

    if emulator_serial(found):
        raise SystemExit("Android.py: an emulator is already running; stop it first (this run starts and stops its own)")

    clear_render_outputs()
    # Gradle builds only the native libraries, so the shaders (HLSL -> SPIR-V with DXC) are compiled here, as for the desktop build.
    shaders = RENDER_LOG_DIR / "Shaders"
    shaders.mkdir(parents=True, exist_ok=True)
    compile_fixed_shaders(host_dir(abi, RENDER_VARIANT), shaders, found, "render-shaders.log", spirv_only=True, require_shaders=True)
    RENDER_LOG_DIR.mkdir(parents=True, exist_ok=True)
    port = next_emulator_port(found)
    emulator_log = open(RENDER_LOG_DIR / "emulator.log", "w", encoding="utf-8")

    process = subprocess.Popen(
        [
            str(found["emulator"]),
            "-avd",
            avd,
            "-port",
            str(port),
            "-no-window",
            "-no-audio",
            "-no-boot-anim",
            "-gpu",
            gpu,
            "-no-snapshot-save",
        ],
        env=environment(found),
        stdout=emulator_log,
        stderr=subprocess.STDOUT,
    )

    serial, report, exit_code = f"emulator-{port}", [], 1

    try:
        deadline = time.time() + 300
        wait_for_emulator(found, serial, process, deadline)

        while time.time() < deadline:
            _, out = adb(found, serial, "shell", "getprop", "sys.boot_completed")

            if out.strip() == "1":
                break

            time.sleep(2)
        else:
            raise SystemExit("Android.py: the emulator did not finish booting")

        report.append(f"emulator {avd} booted as {serial}, -gpu {gpu}, renderer backend {backend}")

        for prop in ("ro.product.cpu.abi", "ro.build.version.sdk", "ro.hardware.vulkan", "ro.hardware.egl"):
            _, out = adb(found, serial, "shell", "getprop", prop)
            report.append(f"getprop {prop} = {out.strip() or '(empty)'}")

        _, vkjson = adb(found, serial, "shell", "cmd", "gpu", "vkjson", timeout=120)
        (RENDER_LOG_DIR / "vkjson.txt").write_text(vkjson, encoding="utf-8")
        report.append(f"cmd gpu vkjson: {len(vkjson)} bytes saved to Build/AndroidRender/vkjson.txt")

        adb(found, serial, "logcat", "-c")
        code, out = adb(found, serial, "install", "-r", str(apk), timeout=180)

        if code != 0 or "Success" not in out:
            raise SystemExit("Android.py: install failed: " + out.strip())

        code, out = adb(
            found, serial, "shell", "run-as", PACKAGE, "sh", "-c", f"'rm -rf {INTERNAL_DIR}/out && mkdir -p {INTERNAL_DIR}/out'"
        )

        if code != 0:
            raise SystemExit("Android.py: render output cleanup failed: " + out.strip())

        push_to_app(found, serial, shaders, "Shaders")
        push_to_app(found, serial, ROOT / "Source" / "Render" / "Tests" / "Golden", "Golden")
        base = f"--backend {backend} --shaders {INTERNAL_DIR}/Shaders"
        runs = [("caps", f"--caps {base}")]

        for golden, option in RENDER_GOLDENS:
            runs.append((golden, f"{option} {INTERNAL_DIR}/Golden/{golden} {base} --actual-dir {INTERNAL_DIR}/out"))

        run_codes = []
        render_timeout = render_timeout_seconds(gpu)

        for name, arguments in runs:
            run_code, text = render_app_run(found, serial, name, arguments, timeout=render_timeout)
            report.append(f"{name}: exit {run_code}")
            report += ["    " + line for line in text.strip().splitlines() if "EXIT=" not in line][:12]
            run_codes.append(run_code)

        exit_code = render_exit_code(run_codes)
        _, listing = adb(found, serial, "shell", "run-as", PACKAGE, "ls", f"{INTERNAL_DIR}/out")

        for png in [name for name in listing.split() if name.endswith(".png")]:
            data = subprocess.run(
                [str(found["adb"]), "-s", serial, "exec-out", "run-as", PACKAGE, "cat", f"{INTERNAL_DIR}/out/{png}"],
                env=environment(found),
                capture_output=True,
                timeout=60,
            ).stdout

            good = tool_common.read_png_header(data) is not None

            if good:
                (RENDER_LOG_DIR / ("android-" + png)).write_bytes(data)

            report.append(f"pulled {png}: " + (f"{len(data) // 1024} KiB" if good else "NOT A PNG"))

        try:
            _, log = adb(found, serial, "logcat", "-d", "-v", "brief")
        except subprocess.TimeoutExpired:
            log = ""
            report.append("logcat timed out: the emulator is gone (crashed?), see emulator.log")

        keep = [line for line in log.splitlines() if re.search(r"SDL|vulkan|Vulkan|DEBUG|AndroidRuntime|prismlab|engine", line)]
        (RENDER_LOG_DIR / "logcat.txt").write_text("\n".join(keep), encoding="utf-8")

        if exit_code == EXIT_SKIPPED:
            report.append("SKIPPED: the emulator has no GPU the renderer can use")
        elif exit_code != 0:
            report.append("FAILED: see Build/AndroidRender/run-*.txt and logcat.txt")
    finally:
        if process.poll() is None:  # an emulator that ended by itself leaves its port to whoever has it now
            if not kill_emulator(found, serial):
                report.append("adb emu kill failed: stopping the emulator process")
                end_process_tree(process)

        try:
            process.wait(timeout=60)
        except subprocess.TimeoutExpired:
            report.append("the emulator did not exit within 60 s: stopping its process")
            end_process_tree(process)

        emulator_log.close()
        report.append("emulator stopped" + ("" if not is_listed(found, serial) else " (STILL LISTED)"))
        (RENDER_LOG_DIR / "report.txt").write_text("\n".join(report) + "\n", encoding="utf-8")
        print("\n".join(report))

    return exit_code


def show_on_emulator(
    abi, avd, found, app_args="", gpu="host", boot_timeout=300, size=SHOW_SIZE, rebuild=False, shaders=None, preview_cache_tool=None
):
    """Starts the emulator WITH a window, installs and starts the editor, and leaves both running for hand testing.

    `Android.py stop` ends the emulator again.
    The emulator process is detached, so it keeps running after this tool exits.
    """

    need = missing(found, ("adb", "emulator", "avd_home"))

    if need or not found["avds"]:
        raise SystemExit("Android.py: missing " + ", ".join(need or ["avd"]))

    avd = choose_avd(found, avd, abi)
    built = sorted(ROOT.glob(f"Build/AndroidHost/{abi}/*/app/build/outputs/apk/debug/app-debug.apk"))
    # A built APK is reused: regenerating the host folder fails while a Gradle daemon still holds its lock files (WinError 32).
    apk = built[0] if built and not rebuild else build_apk(abi, found, shaders=shaders, preview_cache_tool=preview_cache_tool)

    if emulator_serial(found):
        raise SystemExit("Android.py: an emulator is already running; use `Android.py stop` first")

    LOG_DIR.mkdir(parents=True, exist_ok=True)
    port = next_emulator_port(found)
    emulator_log = open(LOG_DIR / "emulator-window.log", "w", encoding="utf-8")
    # the emulator must survive this tool and the terminal
    detached = (
        {"creationflags": subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP} if WINDOWS else {"start_new_session": True}
    )
    command = [str(found["emulator"]), "-avd", avd, "-port", str(port), "-no-audio", "-gpu", gpu, "-no-snapshot-save"]

    if size:
        command += ["-skin", size]

    process = subprocess.Popen(command, env=environment(found), stdout=emulator_log, stderr=subprocess.STDOUT, **detached)
    serial = f"emulator-{port}"
    wait_for_emulator(found, serial, process, time.time() + boot_timeout)
    deadline = time.time() + boot_timeout

    while time.time() < deadline:
        _, out = adb(found, serial, "shell", "getprop", "sys.boot_completed")

        if out.strip() == "1":
            break

        time.sleep(2)
    else:
        raise SystemExit("Android.py: the emulator did not finish booting; it is left open, close its window by hand")

    code, out = adb(found, serial, "install", "-r", str(apk), timeout=180)

    if code != 0 or "Success" not in out:
        raise SystemExit("Android.py: install failed: " + out.strip())

    adb(found, serial, "shell", "wm", "size", size if size else "reset")
    launch = ["shell", "am", "start", "-n", f"{PACKAGE}/{ACTIVITY}"]

    if app_args:
        launch += ["--es", "args", device_shell_quoted(app_args)]

    code, out = adb(found, serial, *launch)

    if code != 0 or "Error" in out:
        raise SystemExit("Android.py: launch failed: " + out.strip())

    print(f"emulator {avd} is open as {serial} (-gpu {gpu}) with the editor started; end it with: python Tools/Android.py stop")

    return 0


def stop_emulators(found):
    """Ends the first running emulator adb lists (the one `show` left open)."""

    if missing(found, ("adb",)):
        raise SystemExit("Android.py: missing adb (run `doctor`)")

    serial = emulator_serial(found)

    if not serial:
        print("no emulator is running")

        return 0

    if not kill_emulator(found, serial):
        print(f"adb emu kill timed out: {serial} is not answering")

        return 1

    print(f"stopped {serial}")

    return 0


def main():
    parser = argparse.ArgumentParser(description="PrismLab Android tool")
    parser.add_argument("command", choices=["doctor", "host", "build", "run", "render", "show", "stop"])
    parser.add_argument("--shaders", help="desktop compiled shader folder to package with the editor")
    parser.add_argument("--preview-cache-tool", help="desktop PrismLabPreviewCache executable")
    parser.add_argument("--abi", default="x86_64", choices=ABIS)
    parser.add_argument("--avd", default=None)
    parser.add_argument("--args", default="", help='command line for the editor, e.g. "--scene showcase" (run and show)')

    parser.add_argument(
        "--gpu",
        default=None,
        help="run, render: emulator -gpu mode (swiftshader_indirect, host); default swiftshader_indirect, host on an API 29 image",
    )

    parser.add_argument(
        "--backend", default="vulkan", choices=["vulkan", "sdlgpu-vulkan"], help="render: native Vulkan or SDL GPU on Vulkan"
    )
    parser.add_argument("--skip-build", action="store_true", help="render: reuse the APK of the previous render build")
    size_group = parser.add_mutually_exclusive_group()
    size_group.add_argument("--size", type=tool_common.parse_size, default=SHOW_SIZE, help="run/show: display size WIDTHxHEIGHT")
    size_group.add_argument("--fullscreen", action="store_true", help="run/show: restore the native display size")
    parser.add_argument("--rebuild", action="store_true", help="show: rebuild the APK instead of reusing the built one")
    parser.add_argument("--touch", action="store_true", help="run: pinch and two-finger drag on the canvas, checked from the app log")
    network_group = parser.add_mutually_exclusive_group()
    network_group.add_argument("--offline", action="store_true", default=None, help="Gradle uses its cache only, whatever it holds")
    network_group.add_argument("--online", action="store_false", dest="offline", help="Gradle fetches what its cache lacks")
    options = parser.parse_args()

    if options.command == "doctor":
        return doctor()

    found = discover()
    found["is_offline"] = options.offline

    if options.command == "host":
        generate_host(options.abi, found)

        return 0

    if options.command == "build":
        build_apk(options.abi, found, shaders=options.shaders, preview_cache_tool=options.preview_cache_tool)

        return 0

    if options.command == "show":
        return show_on_emulator(
            options.abi,
            options.avd,
            found,
            options.args,
            options.gpu if options.gpu not in (None, SOFTWARE_GPU_MODE) else HOST_GPU_MODE,
            size=None if options.fullscreen else options.size,
            rebuild=options.rebuild,
            shaders=options.shaders,
            preview_cache_tool=options.preview_cache_tool,
        )

    if options.command == "stop":
        return stop_emulators(found)

    if options.command == "render":
        return render_on_emulator(options.abi, options.avd, found, options.gpu, options.backend, options.skip_build)

    return run_on_emulator(
        options.abi,
        options.avd,
        found,
        options.args,
        options.touch,
        size=None if options.fullscreen else options.size,
        shaders=options.shaders,
        preview_cache_tool=options.preview_cache_tool,
        gpu=options.gpu,
    )


if __name__ == "__main__":
    sys.exit(main())
