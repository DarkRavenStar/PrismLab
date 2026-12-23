# Source/Editor/Tests/CheckConsoleWindow.py
"""Checks that the editor, started the way a double-click starts it, keeps no console window that ends it when it is closed.

Usage: python -I CheckConsoleWindow.py <prismlab_editor> <tour file> <output folder>
Exit code: 0 passed, 1 failed.
The editor gets a console of its own, as from Explorer, but hidden, and plays a tour in a hidden window. A console window that
still belongs to it after the start is a fault: closing that window ends the process without the question about unsaved changes.
"""

import ctypes
import pathlib
import subprocess
import sys
import time
from ctypes import wintypes

CONSOLE_CLASS = "ConsoleWindowClass"
CLASS_NAME_CAPACITY = 64
SETTLE_SECONDS = 1.0  # the console exists for a moment before main() runs
WAIT_SECONDS = 15.0
POLL_SECONDS = 0.1
END_TIMEOUT_SECONDS = 30


def has_console_window(process_id):
    user32 = ctypes.windll.user32
    found = []

    def visit(window, _):
        name = ctypes.create_unicode_buffer(CLASS_NAME_CAPACITY)
        user32.GetClassNameW(window, name, CLASS_NAME_CAPACITY)
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(window, ctypes.byref(owner))
        if name.value == CONSOLE_CLASS and owner.value == process_id:
            found.append(window)
        return True

    visitor = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows(visitor(visit), 0)
    return bool(found)


def main():
    editor, tour, folder = (pathlib.Path(argument).resolve() for argument in sys.argv[1:4])
    folder.mkdir(parents=True, exist_ok=True)
    startup = subprocess.STARTUPINFO()
    startup.dwFlags = subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    command = [str(editor), "--tour", str(tour), "--tour-frames", str(folder / "frame-"), "--size", "640x360"]
    process = subprocess.Popen(command, startupinfo=startup, creationflags=subprocess.CREATE_NEW_CONSOLE, cwd=folder)
    try:
        time.sleep(SETTLE_SECONDS)
        end = time.monotonic() + WAIT_SECONDS
        while process.poll() is None and has_console_window(process.pid):
            if time.monotonic() > end:
                print("FAIL: the editor still owns a console window; closing it would end the editor without a question")
                return 1
            time.sleep(POLL_SECONDS)
        if process.poll() is not None:
            print(f"FAIL: the editor ended (exit code {process.returncode}) while its console window was looked for")
            return 1
        print("the editor let go of its console window and still runs")
        return 0
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait(END_TIMEOUT_SECONDS)


if __name__ == "__main__":
    sys.exit(main())
