#!/usr/bin/env python3
# Runs prismlab_render's capability report and golden checks on an x86_64 OpenHarmony emulator and pulls the images it rendered.
#
#   python -I tools/ohos.py run --build <build folder> --shaders <folder> [--out <folder>] [--keep-running]
#
# The build folder is one made with the ohos-x86_64 preset and -DPRISMLAB_BUILD_APPS=ON;
# this tool does not build. A cross build compiles no shaders: --shaders names the shaders folder of a desktop build.
# A running emulator on the connect address is used and left running. Otherwise one is started without a window and shut
# down at the end. Nothing is typed or clicked in the guest. Every command has a time limit.
#
# Settings (environment variables, or the "prismlab-local" preset of CMakeUserPresets.json):
#   PRISMLAB_OHOS_EMULATOR     the emulator's launcher script (Oniro's run.sh); edit a copy so it listens on loopback only
#   PRISMLAB_OHOS_SWIFTSHADER  libvk_swiftshader.so built with the OpenHarmony NDK
#   PRISMLAB_QEMU_DIR          folder of qemu-system-x86_64, when it is not on PATH
#   PRISMLAB_BASH              the bash that runs the launcher, when it is not the one found
#   OHOS_SDK_NATIVE            the OpenHarmony SDK's native folder, when toolchains.py does not find it
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import tool_common  # noqa: E402  (also applies the per-user settings to os.environ)
import toolchains  # noqa: E402

CONNECT_ADDRESS = "127.0.0.1:55555"
GUEST_ROOT = "/data/local/tmp/prismlab"
EMULATOR_ARGUMENTS = ["-a", "tcg", "-m", "6144M", "--headless"]
EMULATOR_LIMIT_SECONDS = 3000  # the emulator ends by itself after this, even if this tool is killed
BOOT_LIMIT_SECONDS = 900
SHUTDOWN_LIMIT_SECONDS = 120
CHECK_LIMIT_SECONDS = 300
COMMAND_LIMIT_SECONDS = 180
POLL_SECONDS = 10
# (golden image without extension, the prismlab_render option that checks it)
GOLDEN_CHECKS = [
    ("preview_sphere", "--golden-check"),
    ("viewer_material_grid", "--viewer-golden"),
    ("viewer_lit_grid", "--viewer-lights-golden"),
]
EXIT_MARKER = "EXITCODE="


def fail(message):
    print(f"error: {message}", file=sys.stderr)
    sys.exit(2)


def required_path(variable):
    value = os.environ.get(variable)
    if not value or not Path(value).exists():
        fail(f"set {variable} to an existing path (see the header of tools/ohos.py)")
    return Path(value)


class Device:
    def __init__(self, hdc):
        self.hdc = str(hdc)

    def call(self, *arguments, limit=COMMAND_LIMIT_SECONDS, folder=None):
        """Output of one hdc command, or "" when it did not answer in time."""
        try:
            result = subprocess.run([self.hdc, *arguments], capture_output=True, text=True, errors="replace",
                                    stdin=subprocess.DEVNULL, timeout=limit, cwd=folder)
        except subprocess.TimeoutExpired:
            return ""
        return result.stdout + result.stderr

    def shell(self, command, limit=COMMAND_LIMIT_SECONDS):
        return self.call("-t", CONNECT_ADDRESS, "shell", command, limit=limit)

    def booted(self):
        self.call("tconn", CONNECT_ADDRESS, limit=30)
        return self.shell("param get bootevent.boot.completed", limit=30).strip() == "true"

    def send(self, local, guest):
        output = self.call("-t", CONNECT_ADDRESS, "file", "send", str(local), guest)
        if "FileTransfer finish" not in output:
            fail(f"could not send {local}: {output.strip()}")


def start_emulator(device, log_path):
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
    command = [bash, "-c", f'timeout {EMULATOR_LIMIT_SECONDS} bash "$0" "$@"', launcher.as_posix(), *EMULATOR_ARGUMENTS]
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
    """Runs prismlab_render in the guest and returns (exit code or None, output)."""
    environment = (f"LD_LIBRARY_PATH={GUEST_ROOT}:/system/lib64/ndk:/system/lib64/platformsdk "
                   f"SDL_VULKAN_LIBRARY={GUEST_ROOT}/libvk_swiftshader.so "
                   "SDL_VIDEO_DRIVER=offscreen SDL_VIDEODRIVER=offscreen SDL_ASSERT=abort")
    output = device.shell(f"{environment} timeout {CHECK_LIMIT_SECONDS} {GUEST_ROOT}/prismlab_render {arguments} "
                          f"--backend vulkan < /dev/null 2>&1; echo {EXIT_MARKER}$?", limit=CHECK_LIMIT_SECONDS + 30)
    text, marker, code = output.rpartition(EXIT_MARKER)
    if not marker:
        return None, output
    return int(code.strip()), text


def run(options):
    sdk = toolchains.find_ohos()
    if not sdk:
        fail("OpenHarmony SDK not found (set OHOS_SDK_NATIVE)")
    hdc = sdk.parent / "toolchains" / ("hdc.exe" if os.name == "nt" else "hdc")
    cxx_library = sdk / "llvm" / "lib" / "x86_64-linux-ohos" / "libc++_shared.so"
    swiftshader = required_path("PRISMLAB_OHOS_SWIFTSHADER")
    build = Path(options.build).resolve()
    program = next((p for p in build.rglob("prismlab_render") if p.is_file()), None)
    shaders = Path(options.shaders).resolve()
    golden = tool_common.ROOT / "Source" / "Render" / "Tests" / "Golden"
    if not program:
        fail(f"no prismlab_render under {build}")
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
        device.shell(f"rm -rf {GUEST_ROOT}; mkdir -p {GUEST_ROOT}/golden {GUEST_ROOT}/out")
        device.send(program, f"{GUEST_ROOT}/prismlab_render")
        device.send(cxx_library, f"{GUEST_ROOT}/libc++_shared.so")
        device.send(swiftshader, f"{GUEST_ROOT}/libvk_swiftshader.so")
        device.send(shaders, f"{GUEST_ROOT}/shaders")  # a whole folder: single files can arrive as folders
        for name, _ in GOLDEN_CHECKS:
            device.send(golden / f"{name}.png", f"{GUEST_ROOT}/golden/{name}.png")
        device.shell(f"chmod +x {GUEST_ROOT}/prismlab_render")

        code, output = run_render(device, "--caps")
        print(output.strip())
        print(f"caps: exit {code}")
        failures += code != 0
        for name, option in GOLDEN_CHECKS:
            # Absolute paths: SDL on OpenHarmony opens a relative path as an application resource and asserts.
            code, output = run_render(device, f"{option} {GUEST_ROOT}/golden/{name}.png "
                                              f"--shaders {GUEST_ROOT}/shaders --actual-dir {GUEST_ROOT}/out")
            print(output.strip())
            image = out / f"{name}.vulkan.png"
            image.unlink(missing_ok=True)  # never report an image left by an earlier run
            with tempfile.TemporaryDirectory(dir=out) as received:
                # hdc takes a plain file name relative to its working folder.
                device.call("-t", CONNECT_ADDRESS, "file", "recv", f"{GUEST_ROOT}/out/{image.name}", image.name,
                            folder=received)
                if (Path(received) / image.name).is_file():
                    (Path(received) / image.name).replace(image)
            print(f"{name}: exit {code}, rendered image: {image if image.is_file() else 'NOT RECEIVED'}", flush=True)
            failures += code != 0 or not image.is_file()
    finally:
        if process and not options.keep_running:
            stop_emulator(device, process)
    print("all checks passed" if not failures else f"{failures} check(s) failed")
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description="prismlab_render on an x86_64 OpenHarmony emulator")
    commands = parser.add_subparsers(dest="command", required=True)
    run_parser = commands.add_parser("run", help="push, check capabilities and golden images, pull the rendered images")
    run_parser.add_argument("--build", required=True, help="ohos-x86_64 build folder with apps")
    run_parser.add_argument("--shaders", required=True, help="shaders folder of a desktop build of the same commit")
    run_parser.add_argument("--out", help="where the rendered images go (default: <build>/ohos-images)")
    run_parser.add_argument("--keep-running", action="store_true", help="leave an emulator this run started running")
    sys.exit(run(parser.parse_args()))


if __name__ == "__main__":
    main()
