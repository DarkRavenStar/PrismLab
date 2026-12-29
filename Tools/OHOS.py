#!/usr/bin/env python3
# Tools/OHOS.py
# Runs PrismLabRender's capability report and golden checks on an OpenHarmony/HarmonyOS emulator and pulls the images it rendered.
#
#   python -I Tools/OHOS.py run --build <build folder> --shaders <folder> [--out <folder>] [--abi ABI] [--keep-running]
#
# The build folder is one made with the ohos-arm64 or ohos-x86_64 preset and -DPRISMLAB_BUILD_APPS=ON;
# this tool does not build. A cross build compiles no shaders: --shaders names the shaders folder of a desktop build.
#   python -I Tools/OHOS.py app --build <build folder> --shaders <folder> [--panel NAME] [--instance N] [--out <folder>] [--abi ABI] [--keep-running]
#
# ABI is arm64-v8a or x86_64. Without --abi it is the build folder's OHOS_ARCH, or x86_64 when the folder records none.
# --abi must agree with OHOS_ARCH. The emulator this tool starts is qemu-system-x86_64: it does not choose one by ABI.
#
# `app` packs the editor built with -DPRISMLAB_OHOS_APP=ON into an app (SDL's OpenHarmony/HarmonyOS project template).
# It then signs it, installs and starts it, and saves the guest's screen.
#   - --panel NAME opens that panel at the start.
#   - With --instance N it uses its own emulator (port 55555+N) and leaves any other one alone.
#
# `app` also needs:
#   PRISMLAB_DEVECO            DevEco Studio's folder (hvigor, node, Java); its first run fetches pnpm from the npm registry
#   PRISMLAB_OHOS_SIGNER       a Python script run as: <script> sign --hap <unsigned> --bundle <name> --out <signed>
#
# A running emulator on the connect address is used and left running. Otherwise one is started without a window and shut
# down at the end. Nothing is typed or clicked in the guest. Every command has a time limit.
#
# Settings (environment variables, or the "prismlab-local" preset of CMakeUserPresets.json):
#   PRISMLAB_OHOS_EMULATOR     the emulator's launcher script (Oniro's run.sh); edit a copy so it listens on loopback only
#   PRISMLAB_OHOS_SWIFTSHADER  libvk_swiftshader.so built with the OpenHarmony/HarmonyOS NDK: `run` needs it, `app` packs it when set
#   PRISMLAB_QEMU_DIR          folder of qemu-system-x86_64, when it is not on PATH
#   PRISMLAB_BASH              the bash that runs the launcher, when it is not the one found
#   OHOS_SDK_NATIVE            the OpenHarmony/HarmonyOS SDK's native folder, when Toolchains.py does not find it
import argparse
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# The tools share Tools/ToolCommon.py (it also applies the per-user settings to os.environ). Isolated mode (python -I) keeps this folder
# off sys.path, so it is loaded by path, as Android.py does; tool_common.load_tool loads the others.
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

toolchains = tool_common.load_tool("Toolchains")
compile_shaders = tool_common.load_tool("CompileShaders")

CONNECT_ADDRESS = "127.0.0.1:55555"
GUEST_ROOT = "/data/local/tmp/prismlab"
FIRST_PORT = 55555
BUNDLE = "org.prismlab.editor"
APP_MEMORY = "4096M"
APP_RESOLUTION = "1280x720"
PACK_LIMIT_SECONDS = 900
START_ATTEMPTS = 6
START_WAIT_SECONDS = 45  # right after boot the lock screen refuses to start apps
DRAW_WAIT_SECONDS = 90  # software emulation: the first frames take a while
EMULATOR_ARGUMENTS = ["-a", "tcg", "-m", "6144M", "--headless"]
EMULATOR_LIMIT_SECONDS = 3000  # the emulator ends by itself after this, even if this tool is killed
BOOT_LIMIT_SECONDS = 900
SHUTDOWN_LIMIT_SECONDS = 120
CHECK_LIMIT_SECONDS = 300
COMMAND_LIMIT_SECONDS = 180
POLL_SECONDS = 10

# (golden image without extension, the PrismLabRender option that checks it)
GOLDEN_CHECKS = [
    ("PreviewSphere", "--golden-check"),
    ("ViewerMaterialGrid", "--viewer-golden"),
    ("ViewerLitGrid", "--viewer-lights-golden"),
]

EXIT_MARKER = "EXITCODE="

# OHOS_ARCH value -> the SDK's target triple
OHOS_ABI_TRIPLES = {
    "arm64-v8a": "aarch64-linux-ohos",
    "x86_64": "x86_64-linux-ohos",
}


def fail(message):
    print(f"error: {message}", file=sys.stderr)
    sys.exit(2)


def required_path(variable):
    value = os.environ.get(variable)

    if not value or not Path(value).exists():
        fail(f"set {variable} to an existing path (see the header of Tools/OHOS.py)")

    return Path(value)


def detect_abi(build, explicit_abi=None):
    """The ABI of a build folder (OHOS_ARCH in its CMake cache), checked against an explicitly requested one."""

    cache = build / "CMakeCache.txt"
    text = cache.read_text(encoding="utf-8", errors="replace") if cache.is_file() else ""
    found = re.search(r"^OHOS_ARCH:\w+=(.*)$", text, re.M)
    cached = found[1].strip() if found else None

    if explicit_abi is not None and explicit_abi not in OHOS_ABI_TRIPLES:
        fail(f"unsupported ABI {explicit_abi} (supported: {', '.join(OHOS_ABI_TRIPLES)})")

    if explicit_abi and cached and explicit_abi != cached:
        fail(f"--abi {explicit_abi} does not match OHOS_ARCH={cached} in {cache}")

    abi = explicit_abi or cached or "x86_64"

    if abi not in OHOS_ABI_TRIPLES:
        fail(f"unsupported OHOS_ARCH={abi} in {cache} (supported: {', '.join(OHOS_ABI_TRIPLES)})")

    return abi


def sdk_api_version(text):
    """The apiVersion of the SDK's oh-uni-package.json text; stops with a message when the key is missing."""

    found = re.search(r'"apiVersion"\s*:\s*"(\d+)"', text)

    if not found:
        fail('oh-uni-package.json of the OpenHarmony/HarmonyOS SDK has no "apiVersion"')

    return found[1]


def module_without_extension_abilities(text):
    """The template's module.json5 cut before "extensionAbilities" (the backup ability is not packed)."""

    start = text.find('"extensionAbilities"')

    if start < 0:
        fail('SDL module template has no "extensionAbilities"')

    return text[:start].rstrip().rstrip(",") + "\n  }\n}\n"


def cxx_shared_path(sdk, abi):
    return sdk / "llvm" / "lib" / OHOS_ABI_TRIPLES[abi] / "libc++_shared.so"


def check_elf_abi(path, abi):
    """Reject libraries whose ELF machine does not match the package ABI."""

    machines = {"x86_64": 62, "arm64-v8a": 183}

    with path.open("rb") as library:
        header = library.read(20)

    if len(header) < 20 or header[:4] != b"\x7fELF" or header[4] != 2 or header[5] != 1:
        fail(f"{path} is not a little-endian 64-bit ELF library")

    if int.from_bytes(header[18:20], "little") != machines[abi]:
        fail(f"{path} does not match ABI {abi}")


def app_libs_dir(project, abi):
    return project / "entry" / "libs" / abi


class Device:
    def __init__(self, hdc, address=CONNECT_ADDRESS):
        self.hdc = str(hdc)
        self.address = address

    def call(self, *arguments, limit=COMMAND_LIMIT_SECONDS, folder=None):
        """Output of one hdc command, or "" when it did not answer in time."""

        try:
            result = subprocess.run(
                [self.hdc, *arguments],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                stdin=subprocess.DEVNULL,
                timeout=limit,
                cwd=folder,
            )
        except subprocess.TimeoutExpired:
            return ""

        return result.stdout + result.stderr

    def shell(self, command, limit=COMMAND_LIMIT_SECONDS):
        return self.call("-t", self.address, "shell", command, limit=limit)

    def booted(self):
        self.call("tconn", self.address, limit=30)

        return self.shell("param get bootevent.boot.completed", limit=30).strip() == "true"

    def send(self, local, guest):
        output = self.call("-t", self.address, "file", "send", str(local), guest)

        if "FileTransfer finish" not in output:
            fail(f"could not send {local}: {output.strip()}")


def start_emulator(device, log_path, arguments=EMULATOR_ARGUMENTS):
    launcher = required_path("PRISMLAB_OHOS_EMULATOR")
    bash = os.environ.get("PRISMLAB_BASH")

    if not bash and os.name == "nt" and shutil.which("git"):
        # Git's bash, not the WSL launcher of the same name in System32.
        git = Path(shutil.which("git")).resolve()
        bash = next((str(f / "bin" / "bash.exe") for f in git.parents if (f / "bin" / "bash.exe").is_file()), None)

    bash = bash or shutil.which("bash")
    environment = dict(os.environ)

    if environment.get("PRISMLAB_QEMU_DIR"):
        environment["PATH"] = environment["PRISMLAB_QEMU_DIR"] + os.pathsep + environment["PATH"]

    command = [bash, "-c", f'timeout {EMULATOR_LIMIT_SECONDS} bash "$0" "$@"', launcher.as_posix(), *arguments]

    with open(log_path, "wb") as log:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=environment)

    print(f"starting the emulator (log: {log_path}); software emulation boots in several minutes", flush=True)
    deadline = time.monotonic() + BOOT_LIMIT_SECONDS

    while time.monotonic() < deadline:
        if process.poll() is not None:
            fail(f"the emulator exited with {process.returncode}; see {log_path}")

        if device.booted():
            return process

        time.sleep(POLL_SECONDS)

    stop_emulator(device, process)
    fail(f"the emulator did not boot within {BOOT_LIMIT_SECONDS} s; see {log_path}")


def stop_emulator(device, process):
    device.shell("reboot shutdown", limit=30)

    try:
        process.wait(timeout=SHUTDOWN_LIMIT_SECONDS)
        print("emulator shut down")
    except subprocess.TimeoutExpired:
        print(f"warning: the emulator is still running; it ends after {EMULATOR_LIMIT_SECONDS} s at the latest")


def run_render(device, arguments):
    """Runs PrismLabRender in the guest and returns (exit code or None, output)."""

    environment = (
        f"LD_LIBRARY_PATH={GUEST_ROOT}:/system/lib64/ndk:/system/lib64/platformsdk "
        f"SDL_VULKAN_LIBRARY={GUEST_ROOT}/libvk_swiftshader.so "
        "SDL_VIDEO_DRIVER=offscreen SDL_VIDEODRIVER=offscreen SDL_ASSERT=abort"
    )

    output = device.shell(
        f"{environment} timeout {CHECK_LIMIT_SECONDS} {GUEST_ROOT}/PrismLabRender {arguments} "
        f"--backend vulkan < /dev/null 2>&1; echo {EXIT_MARKER}$?",
        limit=CHECK_LIMIT_SECONDS + 30,
    )

    text, marker, code = output.rpartition(EXIT_MARKER)

    if not marker:
        return None, output

    try:
        return int(code.strip()), text
    except ValueError:
        fail("invalid exit code in device output")


def run(options):
    sdk = toolchains.find_ohos()

    if not sdk:
        fail("OpenHarmony/HarmonyOS SDK not found (set OHOS_SDK_NATIVE)")

    hdc = sdk.parent / "toolchains" / ("hdc.exe" if os.name == "nt" else "hdc")
    swiftshader = required_path("PRISMLAB_OHOS_SWIFTSHADER")
    build = Path(options.build).resolve()
    cxx_library = cxx_shared_path(sdk, detect_abi(build, options.abi))
    program = next((p for p in build.rglob("PrismLabRender") if p.is_file()), None)
    shaders = Path(options.shaders).resolve()
    golden = tool_common.ROOT / "Source" / "Render" / "Tests" / "Golden"

    if not program:
        fail(f"no PrismLabRender under {build}")

    if not any(shaders.glob("*.spv")):
        fail(f"no compiled shaders in {shaders}")

    for path in (hdc, cxx_library):
        if not path.is_file():
            fail(f"missing {path}")

    out = Path(options.out).resolve() if options.out else build / "ohos-images"
    out.mkdir(parents=True, exist_ok=True)

    device = Device(hdc)
    process = None

    if not device.booted():
        process = start_emulator(device, out / "emulator.log")

    failures = 0

    try:
        device.shell(f"rm -rf {GUEST_ROOT}; mkdir -p {GUEST_ROOT}/Golden {GUEST_ROOT}/out")
        device.send(program, f"{GUEST_ROOT}/PrismLabRender")
        device.send(cxx_library, f"{GUEST_ROOT}/libc++_shared.so")
        device.send(swiftshader, f"{GUEST_ROOT}/libvk_swiftshader.so")
        device.send(shaders, f"{GUEST_ROOT}/Shaders")  # a whole folder: single files can arrive as folders

        for name, _ in GOLDEN_CHECKS:
            device.send(golden / f"{name}.png", f"{GUEST_ROOT}/Golden/{name}.png")

        device.shell(f"chmod +x {GUEST_ROOT}/PrismLabRender")

        code, output = run_render(device, "--caps")
        print(output.strip())
        print(f"caps: exit {code}")
        failures += code != 0

        for name, option in GOLDEN_CHECKS:
            # Absolute paths: SDL on OpenHarmony/HarmonyOS opens a relative path as an application resource and asserts.
            code, output = run_render(
                device, f"{option} {GUEST_ROOT}/Golden/{name}.png --shaders {GUEST_ROOT}/Shaders --actual-dir {GUEST_ROOT}/out"
            )
            print(output.strip())
            image = out / f"{name}.vulkan.png"
            image.unlink(missing_ok=True)  # never report an image left by an earlier run

            with tempfile.TemporaryDirectory(dir=out) as received:
                # hdc takes a plain file name relative to its working folder.
                device.call("-t", device.address, "file", "recv", f"{GUEST_ROOT}/out/{image.name}", image.name, folder=received)

                if (Path(received) / image.name).is_file():
                    (Path(received) / image.name).replace(image)

            print(f"{name}: exit {code}, rendered image: {image if image.is_file() else 'NOT RECEIVED'}", flush=True)
            failures += code != 0 or not image.is_file()
    finally:
        if process and not options.keep_running:
            stop_emulator(device, process)

    print("all checks passed" if not failures else f"{failures} check(s) failed")

    return 1 if failures else 0


def find_one(folder, name):
    path = next((p for p in folder.rglob(name) if p.is_file()), None)

    if not path:
        fail(f"no {name} under {folder}")

    return path


def make_sdk_link(link, target):
    """Makes `link` point at `target`; True when this call made it. A link that was there before (a dangling one too) is
    somebody's: it stays, and False comes back."""

    if os.path.lexists(link):
        return False

    if os.name == "nt":
        import _winapi

        _winapi.CreateJunction(str(target), str(link))
    else:
        link.symlink_to(target, target_is_directory=True)

    return True


def remove_sdk_link(link):
    """Removes a link made by make_sdk_link, never what it points at."""

    os.rmdir(link) if os.name == "nt" else link.unlink()


def pack(build, shaders, sdk, work, panel=None, preview_cache_tool=None, abi=None):
    """Makes the unsigned app package from SDL's project template and the built editor; returns its path."""

    deveco = required_path("PRISMLAB_DEVECO")
    resolved_abi = detect_abi(build, abi)
    # The SDL sources the build used, from its CMake cache.
    cache = build / "CMakeCache.txt"
    found = re.search(r"^SDL3_SOURCE_DIR:\w+=(.+)$", cache.read_text(encoding="utf-8", errors="replace"), re.M) if cache.is_file() else None
    template = Path(found[1].strip() if found else tool_common.ROOT / "ThirdParty" / "sdl") / "openharmony-project"

    if not template.is_dir():
        fail(f"{template} is missing (is {build} a build folder? python -I Tools/Deps.py init)")

    project = work / "project"
    shutil.rmtree(project, ignore_errors=True)

    shutil.copytree(
        template,
        project,
        ignore=shutil.ignore_patterns("CMakeLists.txt", "ohosTest", "test", "mock", "oh-package-lock.json5", "entrybackupability"),
    )

    def write(name, text):
        (project / name).write_text(text, encoding="utf-8")

    def rewrite(name, pattern, replacement):
        path = project / name
        path.write_text(re.sub(pattern, replacement, path.read_text(encoding="utf-8")), encoding="utf-8")

    api = sdk_api_version((sdk.parent / "toolchains" / "oh-uni-package.json").read_text(encoding="utf-8"))
    write("oh-package.json5", '{ "modelVersion": "5.0.0", "dependencies": {} }\n')
    write("hvigor/hvigor-config.json5", '{ "modelVersion": "5.0.0", "dependencies": {} }\n')

    write(
        "build-profile.json5",
        f"""{{ "app": {{ "products": [ {{ "name": "default", "compileSdkVersion": {api},
  "compatibleSdkVersion": {api}, "targetSdkVersion": {api}, "runtimeOS": "OpenHarmony" }} ], "buildModeSet": [ {{ "name": "debug" }} ] }},
  "modules": [ {{ "name": "entry", "srcPath": "./entry", "targets": [ {{ "name": "default", "applyToProducts": ["default"] }} ] }} ] }}
""",
    )

    write("entry/build-profile.json5", '{ "apiType": "stageMode", "buildOption": {}, "targets": [ { "name": "default" } ] }\n')
    version = tool_common.project_version()

    write(
        "AppScope/app.json5",
        f"""{{ "app": {{ "bundleName": "{BUNDLE}", "vendor": "prismlab", "versionCode": {tool_common.version_code(version)},
  "versionName": "{version}", "icon": "$media:layered_image", "label": "$string:app_name" }} }}
""",
    )

    module = "entry/src/main/module.json5"
    text = (project / module).read_text(encoding="utf-8")
    write(module, module_without_extension_abilities(text))
    rewrite(module, r'"deviceTypes": \[[^\]]*\]', '"deviceTypes": ["default"]')
    # The emulator's panel is wide by nature, but the system reads it as a phone: asking for "landscape" turns the picture a
    # quarter and gives a tall window. No request keeps the panel's own shape, which --size and --fullscreen choose.
    rewrite(module, r'"orientation": "[a-z_]*"', '"orientation": "unspecified"')

    for strings in project.rglob("string.json"):
        strings.write_text(strings.read_text(encoding="utf-8").replace("SDL App", "PrismLab"), encoding="utf-8")

    types = project / "entry/src/main/cpp/types/libSDL3"
    # The template's type declaration lags its own ArkTS (3 arguments declared, 5 passed).
    rewrite(
        "entry/src/main/cpp/types/libSDL3/Index.d.ts", r"provideArkTSObjects[^;]*;", "provideArkTSObjects: (...values: Object[]) => void;"
    )
    shutil.copytree(types, project / "entry/oh_modules/libSDL3.so")

    write(
        "entry/oh-package.json5",
        '{ "name": "entry", "version": "1.0.0", "dependencies": { "libSDL3.so": "file:./src/main/cpp/types/libSDL3" } }\n',
    )

    libraries = app_libs_dir(project, resolved_abi)
    libraries.mkdir(parents=True)
    main_library = find_one(build, "libmain.so")
    strip = sdk / "llvm" / "bin" / ("llvm-strip.exe" if os.name == "nt" else "llvm-strip")

    for source in (main_library, find_one(build, "libSDL3.so"), cxx_shared_path(sdk, resolved_abi)):
        check_elf_abi(source, resolved_abi)
        subprocess.run([str(strip), "-o", str(libraries / source.name), str(source)], check=True, timeout=COMMAND_LIMIT_SECONDS)

    swiftshader = os.environ.get("PRISMLAB_OHOS_SWIFTSHADER")

    if swiftshader and Path(swiftshader).is_file():
        check_elf_abi(Path(swiftshader), resolved_abi)
        subprocess.run([str(strip), "-o", str(libraries / "libvk_swiftshader.so"), swiftshader], check=True, timeout=COMMAND_LIMIT_SECONDS)

    for folder in ("Fonts", "Tours"):
        if not (main_library.parent / folder).is_dir():
            fail(f"missing {main_library.parent / folder}")

        shutil.copytree(main_library.parent / folder, project / "entry/src/main/resources/rawfile" / folder)

    # the same content and folder names as the APK (Tools/Android.py copy_bundled_content): Editor/BundledFile.h reads them
    for source, folder, pattern in (
        (tool_common.ROOT / "Examples", "Examples", "*.mtlx"),
        (tool_common.ROOT / "Assets", "Models", "*.glb"),
        (tool_common.ROOT / "Assets", "Models", "*.exr"),
        (tool_common.ROOT / "Assets", "Models", "Bundled.txt"),
    ):
        destination = project / "entry/src/main/resources/rawfile" / folder
        destination.mkdir(parents=True, exist_ok=True)

        for file in sorted(source.glob(pattern)):
            shutil.copyfile(file, destination / file.name)

    bookkeeping = shutil.ignore_patterns(*compile_shaders.BOOKKEEPING_PATTERNS)
    shutil.copytree(shaders, project / "entry/src/main/resources/rawfile/Shaders", ignore=bookkeeping)
    tool_common.generate_preview_cache(shaders, project / "entry/src/main/resources/rawfile/preview_cache", preview_cache_tool)

    if panel:
        write("entry/src/main/resources/rawfile/arguments.txt", f"--app.open-panel\n{panel}\n")

    # hvigor wants the SDK as <base>/<api level>/; a link gives that layout and is removed again right after.
    base = work / "sdk"
    base.mkdir(exist_ok=True)
    link = base / api
    environment = dict(os.environ, OHOS_BASE_SDK_HOME=str(base), NODE_HOME=str(deveco / "Tools/node"), JAVA_HOME=str(deveco / "jbr"))
    environment.pop("DEVECO_SDK_HOME", None)
    environment["PATH"] = os.pathsep.join([str(deveco / "Tools/node"), str(deveco / "jbr/bin"), environment["PATH"]])

    command = [
        str(deveco / "Tools/node" / ("node.exe" if os.name == "nt" else "node")),
        str(deveco / "Tools/hvigor/bin/hvigorw.js"),
        "assembleHap",
        "--mode",
        "module",
        "-p",
        "product=default",
        "--no-daemon",
    ]

    is_link_made_here = False

    try:
        is_link_made_here = make_sdk_link(link, sdk.parent)

        result = subprocess.run(
            command,
            cwd=project,
            env=environment,
            capture_output=True,
            text=True,
            errors="replace",
            stdin=subprocess.DEVNULL,
            timeout=PACK_LIMIT_SECONDS,
        )
    finally:
        if is_link_made_here:
            remove_sdk_link(link)

    hap = next(project.rglob("*-unsigned.hap"), None)

    if result.returncode or not hap:
        print("\n".join((result.stdout + result.stderr).splitlines()[-40:]))
        fail("packing the app failed")

    return hap


def app(options):
    sdk = toolchains.find_ohos()

    if not sdk:
        fail("OpenHarmony/HarmonyOS SDK not found (set OHOS_SDK_NATIVE)")

    signer = required_path("PRISMLAB_OHOS_SIGNER")
    build = Path(options.build).resolve()
    out = Path(options.out).resolve() if options.out else build / "OHOSApp"
    out.mkdir(parents=True, exist_ok=True)
    shaders = Path(options.shaders).resolve()

    if not any(shaders.glob("*.spv")):
        fail(f"no compiled shaders in {shaders}")

    unsigned = pack(build, shaders, sdk, out, options.panel, options.preview_cache_tool, options.abi)
    signed = out / "prismlab-signed.hap"
    signed.unlink(missing_ok=True)

    subprocess.run(
        [sys.executable, "-I", str(signer), "sign", "--hap", str(unsigned), "--bundle", BUNDLE, "--out", str(signed)],
        check=True,
        stdin=subprocess.DEVNULL,
        timeout=PACK_LIMIT_SECONDS,
    )

    port = FIRST_PORT + options.instance
    device = Device(sdk.parent / "toolchains" / ("hdc.exe" if os.name == "nt" else "hdc"), f"127.0.0.1:{port}")
    process = None

    if not device.booted():
        arguments = ["-a", "tcg", "-m", APP_MEMORY, "--headless"]

        if not options.fullscreen:
            arguments += ["-r", options.size]

        if options.instance:
            arguments += ["--instance", str(options.instance)]

        process = start_emulator(device, out / "emulator.log", arguments)

    try:
        output = device.call("-t", device.address, "install", "-r", signed.name, folder=signed.parent)
        print(output.strip())

        if "successfully" not in output:
            return 1

        device.shell("power-shell wakeup; power-shell setmode 602")
        device.shell(f"aa force-stop {BUNDLE}")

        for _ in range(START_ATTEMPTS):
            output = device.shell(f"aa start -a EntryAbility -b {BUNDLE}")
            print(output.strip())

            if "successfully" in output:
                break

            time.sleep(START_WAIT_SECONDS)

        time.sleep(DRAW_WAIT_SECONDS)
        running = device.shell(f"pidof {BUNDLE}").strip()
        screen = out / "screen.jpeg"
        screen.unlink(missing_ok=True)
        device.shell("rm -f /data/local/tmp/screen.jpeg; snapshot_display -f /data/local/tmp/screen.jpeg")
        device.call("-t", device.address, "file", "recv", "/data/local/tmp/screen.jpeg", screen.name, folder=out)
        print(f"app process: {running or 'NOT RUNNING'}; screen: {screen if screen.is_file() else 'NOT RECEIVED'}")

        return 0 if running and screen.is_file() else 1
    finally:
        if process and not options.keep_running:
            stop_emulator(device, process)


def main():
    parser = argparse.ArgumentParser(description="PrismLabRender and the editor app on OpenHarmony/HarmonyOS (arm64-v8a, x86_64)")
    commands = parser.add_subparsers(dest="command", required=True)
    run_parser = commands.add_parser("run", help="push, check capabilities and golden images, pull the rendered images")
    run_parser.add_argument("--build", required=True, help="ohos-arm64 or ohos-x86_64 build folder with apps")
    run_parser.add_argument("--shaders", required=True, help="shaders folder of a desktop build of the same commit")
    run_parser.add_argument("--out", help="where the rendered images go (default: <build>/ohos-images)")
    run_parser.add_argument(
        "--abi", choices=tuple(OHOS_ABI_TRIPLES), default=None, help="target ABI (default: the build's OHOS_ARCH, else x86_64)"
    )
    run_parser.add_argument("--keep-running", action="store_true", help="leave an emulator this run started running")
    app_parser = commands.add_parser("app", help="pack, sign, install and start the editor app")
    app_parser.add_argument("--build", required=True, help="ohos-arm64 or ohos-x86_64 build folder made with PRISMLAB_OHOS_APP")
    app_parser.add_argument("--shaders", required=True, help="shaders folder of a desktop build of the same commit")
    app_parser.add_argument("--preview-cache-tool", help="desktop PrismLabPreviewCache executable")
    app_parser.add_argument("--out", help="package and screen folder (default: <build>/ohos-app)")
    size_group = app_parser.add_mutually_exclusive_group()
    size_group.add_argument("--size", type=tool_common.parse_size, default=APP_RESOLUTION, help="emulator display size WIDTHxHEIGHT")
    size_group.add_argument("--fullscreen", action="store_true", help="use the emulator native display size")
    app_parser.add_argument("--panel", metavar="NAME", help="open a panel at start, for example model-viewer")
    app_parser.add_argument("--instance", type=int, default=0, help="own emulator instance, port 55555+N")
    app_parser.add_argument(
        "--abi", choices=tuple(OHOS_ABI_TRIPLES), default=None, help="target ABI (default: the build's OHOS_ARCH, else x86_64)"
    )
    app_parser.add_argument("--keep-running", action="store_true", help="leave an emulator this run started running")
    options = parser.parse_args()
    sys.exit(app(options) if options.command == "app" else run(options))


if __name__ == "__main__":
    main()
