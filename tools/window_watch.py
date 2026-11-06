# tools/window_watch.py
# Read-only watcher: logs every top-level window that becomes visible, with its process and command line.
"""Usage:
  python -I tools/window_watch.py [--log FILE] [--interval 0.05] -- <command...>   watch while the command runs
  python -I tools/window_watch.py [--log FILE]                                      watch until Ctrl-C

Never sends input and never moves, focuses or closes a window: it only calls EnumWindows, GetWindowThreadProcessId,
GetForegroundWindow and the process snapshot API.
A window counts as a "culprit" when its process is a descendant of the watching process (a build or test launched a
visible window), or when it belongs to the WSLg bridge (msrdc.exe: a Linux GUI window shown on the Windows desktop).
Windows that were already open at the start are ignored. check.py uses WindowWatcher for its "windows" step.
Exit code of the command line form = the command's exit code, or 99 when a culprit window appeared and the command passed.
Windows only; on other systems the watcher reports nothing.
"""
import argparse
import os
import subprocess
import sys
import threading
import time

IS_WINDOWS = os.name == "nt"
POLL_SECONDS = 0.05
WSLG_PROCESS_NAMES = ("msrdc.exe", "wslg.exe")  # WSLg shows Linux windows through these on the Windows desktop
EXIT_CULPRIT = 99
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
TH32CS_SNAPPROCESS = 0x2
INVALID_HANDLE = -1
MAX_PATH_CHARS = 1024

if IS_WINDOWS:
    import ctypes
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    ENUM_PROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    class ProcessEntry(ctypes.Structure):
        _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("th32ProcessID", wintypes.DWORD),
                    ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wintypes.DWORD),
                    ("cntThreads", wintypes.DWORD), ("th32ParentProcessID", wintypes.DWORD),
                    ("pcPriClassBase", wintypes.LONG), ("dwFlags", wintypes.DWORD), ("szExeFile", wintypes.WCHAR * 260)]


def process_table():
    """{pid: (parent pid, exe name)} of every running process."""
    table = {}
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snapshot in (None, INVALID_HANDLE):
        return table
    entry = ProcessEntry()
    entry.dwSize = ctypes.sizeof(ProcessEntry)
    more = kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
    while more:
        table[entry.th32ProcessID] = (entry.th32ParentProcessID, entry.szExeFile)
        more = kernel32.Process32NextW(snapshot, ctypes.byref(entry))
    kernel32.CloseHandle(snapshot)
    return table


def command_line(pid):
    """Command line of a process through PowerShell/CIM (only called once per new culprit window; read only)."""
    script = f"(Get-CimInstance Win32_Process -Filter 'ProcessId={int(pid)}').CommandLine"
    try:
        result = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True,
                                text=True, encoding="utf-8", errors="replace", timeout=20,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        return result.stdout.strip() or "(unknown)"
    except (OSError, subprocess.SubprocessError):
        return "(unknown)"


def visible_windows():
    """{hwnd: (pid, title, class name, width, height)} of every visible top-level window with an area."""
    found = {}

    def visit(hwnd, _):
        if not user32.IsWindowVisible(hwnd):
            return True
        rect = wintypes.RECT()
        user32.GetWindowRect(hwnd, ctypes.byref(rect))
        width, height = rect.right - rect.left, rect.bottom - rect.top
        if width <= 0 or height <= 0:
            return True
        pid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        title = ctypes.create_unicode_buffer(256)
        user32.GetWindowTextW(hwnd, title, 256)
        klass = ctypes.create_unicode_buffer(256)
        user32.GetClassNameW(hwnd, klass, 256)
        found[hwnd] = (pid.value, title.value, klass.value, width, height)
        return True

    user32.EnumWindows(ENUM_PROC(visit), 0)
    return found


def foreground_pid():
    pid = wintypes.DWORD()
    user32.GetWindowThreadProcessId(user32.GetForegroundWindow(), ctypes.byref(pid))
    return pid.value


class WindowWatcher:
    """Polls the desktop on a thread; `events` collects dicts, `culprits` the ones caused by this process tree or WSLg."""

    def __init__(self, root_pid=None, interval=POLL_SECONDS):
        self.root_pid = root_pid or os.getpid()
        self.interval = interval
        self.events = []
        self.culprits = []
        self._stop = threading.Event()
        self._thread = None
        self._known = set()
        # pid -> parent pid of every process seen below root_pid; survives the child exiting (its own children may live on),
        # but an entry is dropped when a live process with that pid has another parent (the pid was reused).
        self._children = {self.root_pid: None}

    def start(self):
        if not IS_WINDOWS:
            return self
        self._known = set(visible_windows())
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()
        return self

    def stop(self):
        if self._thread:
            self._stop.set()
            self._thread.join()
            self._poll()  # one last look
        return self.culprits

    def _run(self):
        while not self._stop.is_set():
            self._poll()
            self._stop.wait(self.interval)

    def _poll(self):
        table = process_table()
        for pid in [p for p, parent in self._children.items()
                    if p != self.root_pid and p in table and table[p][0] != parent]:
            del self._children[pid]
        # Grow the descendant set to a fixpoint (a parent may be listed after its child).
        changed = True
        while changed:
            changed = False
            for pid, (parent, _) in table.items():
                if parent in self._children and pid not in self._children:
                    self._children[pid] = parent
                    changed = True
        for hwnd, (pid, title, klass, width, height) in visible_windows().items():
            if hwnd in self._known:
                continue
            self._known.add(hwnd)
            name = table.get(pid, (0, "(exited)"))[1]
            is_descendant = pid in self._children
            is_wsl = name.lower() in WSLG_PROCESS_NAMES
            event = {"time": time.strftime("%H:%M:%S"), "pid": pid, "process": name, "title": title, "class": klass,
                     "size": f"{width}x{height}", "foreground": foreground_pid() == pid,
                     "descendant": is_descendant, "wslg": is_wsl,
                     "command": command_line(pid) if (is_descendant or is_wsl) else ""}
            self.events.append(event)
            if is_descendant or is_wsl:
                self.culprits.append(event)


def format_event(event):
    kind = "CULPRIT" if event["descendant"] or event["wslg"] else "other"
    return (f"{event['time']} {kind:<7} pid={event['pid']} {event['process']} class={event['class']!r} "
            f"title={event['title']!r} size={event['size']} foreground={event['foreground']} cmd={event['command']}")


def main():
    arguments = sys.argv[1:]
    command = []
    if "--" in arguments:
        index = arguments.index("--")
        arguments, command = arguments[:index], arguments[index + 1:]
    parser = argparse.ArgumentParser(description="PrismLab window watcher")
    parser.add_argument("--log", default="")
    parser.add_argument("--interval", type=float, default=POLL_SECONDS)
    options = parser.parse_args(arguments)
    watcher = WindowWatcher(interval=options.interval).start()
    code = 0
    try:
        if command:
            code = subprocess.run(command).returncode
        else:
            while True:
                time.sleep(1)
    except KeyboardInterrupt:
        pass
    watcher.stop()
    lines = [format_event(e) for e in watcher.events]
    print("\n".join(lines) or "no new visible windows")
    if options.log:
        with open(options.log, "w", encoding="utf-8") as handle:
            handle.write("\n".join(lines) + "\n")
    return code if code != 0 or not watcher.culprits else EXIT_CULPRIT


if __name__ == "__main__":
    sys.exit(main())
