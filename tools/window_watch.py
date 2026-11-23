# tools/window_watch.py
# Read-only watcher: logs every top-level window that becomes visible, with its process and command line.
"""Usage:
  python -I tools/window_watch.py [--log FILE] [--interval 0.05] -- <command...>   watch while the command runs
  python -I tools/window_watch.py [--log FILE]                                      watch until Ctrl-C

Never sends input and never moves, focuses or closes a window: it only calls EnumWindows, GetWindowThreadProcessId,
GetForegroundWindow and the process snapshot API.
A window counts as a "culprit" only when its process is a descendant of the watching process (a build or test launched a
visible window), or when it belongs to the WSLg bridge (msrdc.exe: a Linux GUI window shown on the Windows desktop) AND a
descendant wsl.exe was seen during the run (the bridge is not our child, so without that evidence it is unrelated).
The bridge's own "Input Capture Window" never counts, and toolchains.invoke unsets DISPLAY and WAYLAND_DISPLAY for WSL runs.
Ancestors of the watching process (the host application, the terminal, the shell) and unrelated processes never count:
their windows are listed as "other" (the host application's own window once was reported as a child's).
Windows that were already open at the start are ignored. check.py uses WindowWatcher for its "windows" step.
Exit code of the command line form = the command's exit code, or 99 when a culprit window appeared and the command passed.
Windows only; on other systems the watcher reports nothing.
"""
import argparse
import os
import struct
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
INVALID_HANDLE = (1 << (8 * struct.calcsize("P"))) - 1  # INVALID_HANDLE_VALUE as the unsigned pointer value ctypes returns
WSLG_BRIDGE_TITLES = ("Input Capture Window",)  # the bridge's own helper window, shown whenever a WSL session starts; not a Linux app
WSL_LAUNCHER_NAMES = ("wsl.exe", "wslhost.exe", "wslrelay.exe")  # our own children that start a Linux session
MAX_PATH_CHARS = 1024

if IS_WINDOWS:
    import ctypes
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    # Every handle is pointer sized: without argtypes/restype ctypes passes and returns a 32 bit int, which overflowed at
    # kernel32.Process32FirstW(snapshot, ...) on 64 bit Windows (2026-11-18).
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL
    ENUM_PROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.IsWindowVisible.argtypes = [wintypes.HWND]
    user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.GetWindowThreadProcessId.restype = wintypes.DWORD
    user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    user32.GetForegroundWindow.restype = wintypes.HWND
    user32.EnumWindows.argtypes = [ENUM_PROC, wintypes.LPARAM]

    class ProcessEntry(ctypes.Structure):
        _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("th32ProcessID", wintypes.DWORD),
                    ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wintypes.DWORD),
                    ("cntThreads", wintypes.DWORD), ("th32ParentProcessID", wintypes.DWORD),
                    ("pcPriClassBase", wintypes.LONG), ("dwFlags", wintypes.DWORD), ("szExeFile", wintypes.WCHAR * 260)]

    kernel32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(ProcessEntry)]
    kernel32.Process32FirstW.restype = wintypes.BOOL
    kernel32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(ProcessEntry)]
    kernel32.Process32NextW.restype = wintypes.BOOL


def process_table():
    """{pid: (parent pid, exe name)} of every running process."""
    table = {}
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snapshot in (None, 0, INVALID_HANDLE):
        return table
    entry = ProcessEntry()
    entry.dwSize = ctypes.sizeof(ProcessEntry)
    more = kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
    while more:
        table[entry.th32ProcessID] = (entry.th32ParentProcessID, entry.szExeFile)
        more = kernel32.Process32NextW(snapshot, ctypes.byref(entry))
    kernel32.CloseHandle(snapshot)
    return table


def ancestors_of(table, pid):
    """Pids above `pid` (parent, grandparent, ...) in a {pid: (parent pid, exe name)} table; stops at a missing or repeated pid."""
    found = set()
    current = table.get(pid, (0, ""))[0]
    while current and current in table and current not in found:
        found.add(current)
        current = table[current][0]
    return found


def descendants_of(table, root_pid, known=None):
    """Pids below `root_pid`, plus `known` ones whose process may have exited (their children can live on).
    Ancestors of root_pid are never added: a process that is both listed as a child and an ancestor is a reused pid."""
    below = dict(known or {root_pid: None})
    below[root_pid] = None
    barred = ancestors_of(table, root_pid)
    changed = True
    while changed:
        changed = False
        for pid, (parent, _) in table.items():
            if parent in below and pid not in below and pid not in barred:
                below[pid] = parent
                changed = True
    return below


def classify_window(pid, name, table, below, has_wsl_child, title=""):
    """'descendant' (a child of the run opened it), 'wslg' (a window of a Linux app shown by the WSLg bridge while a
    descendant wsl.exe was seen) or 'other'. The bridge's own helper window (WSLG_BRIDGE_TITLES) is 'other': WSL opens it
    for every session, and the Linux runs start without display variables so no Linux app can use it."""
    if pid in below and pid in table:
        return "descendant"
    if pid in below:  # exited already: it was a descendant when seen
        return "descendant"
    if name.lower() in WSLG_PROCESS_NAMES and has_wsl_child and title not in WSLG_BRIDGE_TITLES:
        return "wslg"
    return "other"


def selftest():
    """Synthetic process table: root 10 (check.py) under shell 5 under host 1; 11 child of 10; 12 child of 11; 2 unrelated."""
    table = {1: (0, "host.exe"), 5: (1, "pwsh.exe"), 10: (5, "python.exe"), 11: (10, "cmake.exe"), 12: (11, "test.exe"),
             2: (0, "explorer.exe"), 20: (0, "msrdc.exe"), 13: (10, "wsl.exe")}
    assert ancestors_of(table, 10) == {5, 1}, ancestors_of(table, 10)
    below = descendants_of(table, 10)
    assert set(below) == {10, 11, 12, 13}, below
    assert classify_window(12, "test.exe", table, below, False) == "descendant"
    assert classify_window(1, "host.exe", table, below, False) == "other", "an ancestor must never count"
    assert classify_window(5, "pwsh.exe", table, below, True) == "other"
    assert classify_window(2, "explorer.exe", table, below, False) == "other", "an unrelated process must never count"
    assert classify_window(20, "msrdc.exe", table, below, False) == "other", "WSLg without a wsl.exe child of ours is unrelated"
    assert classify_window(20, "msrdc.exe", table, below, True) == "wslg"
    assert classify_window(20, "msrdc.exe", table, below, True, "Input Capture Window") == "other", "the bridge helper window"
    assert classify_window(20, "msrdc.exe", table, below, True, "xeyes") == "wslg", "a Linux app window still counts"
    # A reused pid: the remembered child 11 now has another parent (5) and so is dropped by the caller; an ancestor listed
    # as a child of its own descendant must still never join.
    cyclic = dict(table)
    cyclic[1] = (12, "host.exe")
    assert 1 not in descendants_of(cyclic, 10), "an ancestor joined the descendants"
    print("window_watch selftest ok")
    return 0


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
        self._has_wsl_child = False  # a wsl.exe below root_pid was seen: only then does a WSLg window count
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
            del self._children[pid]  # the pid was reused by a process with another parent
        self._children = descendants_of(table, self.root_pid, self._children)
        if any(name.lower() in WSL_LAUNCHER_NAMES for pid, (_, name) in table.items() if pid in self._children):
            self._has_wsl_child = True
        for hwnd, (pid, title, klass, width, height) in visible_windows().items():
            if hwnd in self._known:
                continue
            self._known.add(hwnd)
            name = table.get(pid, (0, "(exited)"))[1]
            kind = classify_window(pid, name, table, self._children, self._has_wsl_child, title)
            event = {"time": time.strftime("%H:%M:%S"), "pid": pid, "process": name, "title": title, "class": klass,
                     "size": f"{width}x{height}", "foreground": foreground_pid() == pid,
                     "descendant": kind == "descendant", "wslg": kind == "wslg",
                     "command": command_line(pid) if kind != "other" else ""}
            self.events.append(event)
            if kind != "other":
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
    parser.add_argument("--selftest", action="store_true", help="check the process-tree classification on a synthetic table and exit")
    options = parser.parse_args(arguments)
    if options.selftest:
        return selftest()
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
