"""tools/cache_info.py - the CPU caches of this machine, per core type, exactly as the operating system reports them.

Why: the entity store cache calculator (tools/entities_cache_calc.py) needs the real L1 / L2 / L3 sizes, line size, associativity and
which logical processors share each cache. On a hybrid CPU (Intel P-cores and E-cores) they differ per core type, and the
WMI totals (Win32_CacheMemory) do not say how a total is split.

Where the numbers come from:
- Windows: GetLogicalProcessorInformationEx(RelationAll) through ctypes. RelationCache records give level, associativity,
  line size, size, type and the processor mask per cache; RelationProcessorCore records give each core's EfficiencyClass
  (a higher class is a faster core: P-cores on Intel hybrid parts). The core type of a cache is the class of the processors
  in its mask. Documentation: learn.microsoft.com, GetLogicalProcessorInformationEx, CACHE_RELATIONSHIP, PROCESSOR_RELATIONSHIP.
- Linux: /sys/devices/system/cpu/cpu*/cache/index*/ (level, type, size, coherency_line_size, ways_of_associativity,
  shared_cpu_list); the core type from /sys/devices/cpu_core/cpus and /sys/devices/cpu_atom/cpus on Intel hybrid kernels.
- Anything else: an error message; nothing is guessed.

Usage (Windows PowerShell or Linux, from the repository root):
    python -I tools/cache_info.py                      # the table
    python -I tools/cache_info.py --json cache_machine.json   # also write the table for entities_cache_calc.py --machine
    python -I tools/cache_info.py --selftest           # parse a synthetic Windows buffer and a synthetic sysfs tree
    tools\\cache_info.bat                               # the same, one click (Windows)
Exit code: 0 ok, 1 the caches could not be read (or a selftest failed).
"""

import argparse
import ctypes
import json
import os
import pathlib
import platform
import struct
import sys
import tempfile

RELATION_PROCESSOR_CORE = 0
RELATION_CACHE = 2
RELATION_ALL = 0xFFFF
ERROR_INSUFFICIENT_BUFFER = 122
CACHE_TYPES = {0: "unified", 1: "instruction", 2: "data", 3: "trace"}
# SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX: Relationship (u32), Size (u32), then the relationship's record.
RECORD_HEADER = struct.Struct("<II")
# CACHE_RELATIONSHIP: Level u8, Associativity u8, LineSize u16, CacheSize u32, Type u32, Reserved[18], GroupCount u16.
CACHE_RECORD = struct.Struct("<BBHII18xH")
# PROCESSOR_RELATIONSHIP: Flags u8, EfficiencyClass u8, Reserved[20], GroupCount u16.
CORE_RECORD = struct.Struct("<BB20xH")
# GROUP_AFFINITY: Mask (KAFFINITY, 64 bits on 64-bit Windows), Group u16, Reserved[3] u16.
GROUP_AFFINITY = struct.Struct("<QH6x")
FULL_ASSOCIATIVE = 0xFF  # CACHE_FULLY_ASSOCIATIVE


def _processors(buffer, offset, count):
    """The logical processors (group * 64 + bit) of `count` GROUP_AFFINITY records at `offset`."""
    processors = []
    for index in range(max(count, 1)):  # older Windows wrote GroupCount 0 and one GroupMask
        mask, group = GROUP_AFFINITY.unpack_from(buffer, offset + index * GROUP_AFFINITY.size)
        processors += [group * 64 + bit for bit in range(64) if mask >> bit & 1]
    return processors


def parse_windows_buffer(buffer):
    """(caches, core class per logical processor) from a GetLogicalProcessorInformationEx(RelationAll) buffer."""
    caches = []
    core_class = {}
    offset = 0
    while offset + RECORD_HEADER.size <= len(buffer):
        relation, size = RECORD_HEADER.unpack_from(buffer, offset)
        if size == 0:
            break
        body = offset + RECORD_HEADER.size
        if relation == RELATION_CACHE:
            level, ways, line, total, kind, groups = CACHE_RECORD.unpack_from(buffer, body)
            caches.append({
                "level": level,
                "type": CACHE_TYPES.get(kind, str(kind)),
                "size": total,
                "line": line,
                "ways": "full" if ways == FULL_ASSOCIATIVE else ways,
                "processors": _processors(buffer, body + CACHE_RECORD.size, groups),
            })
        elif relation == RELATION_PROCESSOR_CORE:
            _, efficiency, groups = CORE_RECORD.unpack_from(buffer, body)
            for processor in _processors(buffer, body + CORE_RECORD.size, groups):
                core_class[processor] = efficiency
        offset += size
    return caches, core_class


def read_windows():
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    function = kernel32.GetLogicalProcessorInformationEx
    length = ctypes.c_uint32(0)
    function(RELATION_ALL, None, ctypes.byref(length))
    if ctypes.get_last_error() != ERROR_INSUFFICIENT_BUFFER:
        raise OSError("GetLogicalProcessorInformationEx did not report a buffer size")
    buffer = ctypes.create_string_buffer(length.value)
    if not function(RELATION_ALL, buffer, ctypes.byref(length)):
        raise OSError("GetLogicalProcessorInformationEx failed: error %d" % ctypes.get_last_error())
    return parse_windows_buffer(buffer.raw[:length.value])


def _cpu_list(text):
    """"0-3,8,10-11" -> [0, 1, 2, 3, 8, 10, 11]."""
    result = []
    for part in text.strip().split(","):
        if "-" in part:
            first, last = part.split("-")
            result += range(int(first), int(last) + 1)
        elif part:
            result.append(int(part))
    return result


def _size(text):
    """"48K" / "2048K" / "33M" -> bytes."""
    text = text.strip().upper()
    scale = {"K": 1024, "M": 1024 * 1024, "G": 1024 * 1024 * 1024}.get(text[-1:], 1)
    return int(text.rstrip("KMG")) * scale


def read_linux(root="/sys"):
    caches = {}
    base = pathlib.Path(root) / "devices" / "system" / "cpu"
    for cache_dir in sorted(base.glob("cpu[0-9]*/cache/index[0-9]*")):
        def field(name):
            path = cache_dir / name
            return path.read_text().strip() if path.exists() else ""
        level = field("level")
        cache_type = field("type")
        processors = tuple(_cpu_list(field("shared_cpu_list")))
        if not level or not cache_type:
            continue
        key = (level, cache_type, processors)
        if key in caches or not field("size"):
            continue
        ways = field("ways_of_associativity")
        caches[key] = {
            "level": int(field("level")),
            "type": field("type").lower(),
            "size": _size(field("size")),
            "line": int(field("coherency_line_size") or 0),
            "ways": int(ways) if ways.isdigit() else ways,
            "processors": list(processors),
        }
    core_class = {}
    for name, efficiency in (("cpu_core", 1), ("cpu_atom", 0)):  # Intel hybrid kernels: P-cores and E-cores
        path = pathlib.Path(root) / "devices" / name / "cpus"
        if path.exists():
            for processor in _cpu_list(path.read_text()):
                core_class[processor] = efficiency
    return list(caches.values()), core_class


def summarize(caches, core_class):
    """One row per distinct (core type, level, type, size, sharing): what each core type sees."""
    classes = sorted(set(core_class.values()))
    names = {}
    if len(classes) > 1:
        names = {classes[-1]: "P-core", classes[0]: "E-core"}
        names.update({c: "class %d" % c for c in classes[1:-1]})
    rows = {}
    for cache in caches:
        kinds = {names.get(core_class.get(p), "all") for p in cache["processors"]} or {"all"}
        core = kinds.pop() if len(kinds) == 1 else "shared by all"
        key = (core, cache["level"], cache["type"], cache["size"], len(cache["processors"]))
        row = rows.setdefault(key, {"core": core, "level": cache["level"], "type": cache["type"], "size": cache["size"],
                                    "line": cache["line"], "ways": cache["ways"],
                                    "shared_by": len(cache["processors"]), "instances": 0})
        row["instances"] += 1
    return sorted(rows.values(), key=lambda r: (r["level"], r["core"], r["type"]))


def human(size):
    """48 KiB, 2 MiB, 898.4 KiB: whole units when exact, one decimal otherwise."""
    for unit, scale in (("MiB", 1024 * 1024), ("KiB", 1024)):
        if size >= scale:
            return ("%d %s" % (size // scale, unit)) if size % scale == 0 else ("%.1f %s" % (size / scale, unit))
    return "%d B" % size


def read_machine():
    if sys.platform == "win32":
        caches, core_class = read_windows()
    elif sys.platform.startswith("linux"):
        caches, core_class = read_linux()
    else:
        raise OSError("no cache source for %s (Windows and Linux are supported)" % sys.platform)
    if not caches:
        raise OSError("the operating system reported no caches")
    return {"cpu": platform.processor() or platform.machine(), "logical_processors": os.cpu_count(),
            "caches": summarize(caches, core_class)}


def print_table(machine):
    print("CPU: %s, %s logical processors" % (machine["cpu"], machine["logical_processors"]))
    print("%-14s %-6s %-12s %10s %6s %6s %10s %10s" % ("core", "level", "type", "size", "line", "ways", "shared by", "instances"))
    for row in machine["caches"]:
        print("%-14s L%-5d %-12s %10s %6d %6s %10d %10d" % (row["core"], row["level"], row["type"], human(row["size"]),
                                                          row["line"], row["ways"], row["shared_by"], row["instances"]))


def selftest():
    failures = []

    def check(condition, text):
        if not condition:
            failures.append(text)

    # A synthetic RelationAll buffer: one P-core (class 1, processors 0 and 1), one E-core (class 0, processor 2), an L1
    # data cache per core and an L2 shared by the E-core cluster, in the documented record layouts.
    def core(efficiency, mask):
        body = CORE_RECORD.pack(0, efficiency, 1) + GROUP_AFFINITY.pack(mask, 0)
        return RECORD_HEADER.pack(RELATION_PROCESSOR_CORE, RECORD_HEADER.size + len(body)) + body

    def cache(level, ways, line, size, kind, mask):
        body = CACHE_RECORD.pack(level, ways, line, size, kind, 1) + GROUP_AFFINITY.pack(mask, 0)
        return RECORD_HEADER.pack(RELATION_CACHE, RECORD_HEADER.size + len(body)) + body

    buffer = (core(1, 0b011) + core(0, 0b100) + cache(1, 12, 64, 48 * 1024, 2, 0b011) + cache(1, 8, 64, 32 * 1024, 2, 0b100)
              + cache(2, 16, 64, 4 * 1024 * 1024, 0, 0b100) + cache(3, FULL_ASSOCIATIVE, 64, 33 * 1024 * 1024, 0, 0b111))
    caches, core_class = parse_windows_buffer(buffer)
    check(len(caches) == 4, "windows: 4 caches, got %d" % len(caches))
    check(core_class == {0: 1, 1: 1, 2: 0}, "windows: core classes %s" % core_class)
    rows = summarize(caches, core_class)
    p_l1 = [r for r in rows if r["level"] == 1 and r["core"] == "P-core"]
    check(len(p_l1) == 1 and p_l1[0]["size"] == 48 * 1024 and p_l1[0]["shared_by"] == 2, "windows: P-core L1 48 KiB shared by 2")
    check(any(r["level"] == 2 and r["core"] == "E-core" and r["size"] == 4 * 1024 * 1024 for r in rows), "windows: E-core L2")
    check(any(r["level"] == 3 and r["core"] == "shared by all" and r["ways"] == "full" for r in rows), "windows: shared L3")

    # A synthetic sysfs tree: two CPUs sharing one L2, private L1d each, P / E split.
    with tempfile.TemporaryDirectory() as root:
        def write(path, text):
            target = pathlib.Path(root) / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text)

        for cpu in (0, 1):
            write("devices/system/cpu/cpu%d/cache/index0/level" % cpu, "1")
            write("devices/system/cpu/cpu%d/cache/index0/type" % cpu, "Data")
            write("devices/system/cpu/cpu%d/cache/index0/size" % cpu, "48K")
            write("devices/system/cpu/cpu%d/cache/index0/coherency_line_size" % cpu, "64")
            write("devices/system/cpu/cpu%d/cache/index0/ways_of_associativity" % cpu, "12")
            write("devices/system/cpu/cpu%d/cache/index0/shared_cpu_list" % cpu, str(cpu))
            write("devices/system/cpu/cpu%d/cache/index2/level" % cpu, "2")
            write("devices/system/cpu/cpu%d/cache/index2/type" % cpu, "Unified")
            write("devices/system/cpu/cpu%d/cache/index2/size" % cpu, "2048K")
            write("devices/system/cpu/cpu%d/cache/index2/coherency_line_size" % cpu, "64")
            write("devices/system/cpu/cpu%d/cache/index2/ways_of_associativity" % cpu, "16")
            write("devices/system/cpu/cpu%d/cache/index2/shared_cpu_list" % cpu, "0-1")
        write("devices/cpu_core/cpus", "0")
        write("devices/cpu_atom/cpus", "1")
        write("devices/system/cpu/cpu0/cache/index3/type", "Unified")
        write("devices/system/cpu/cpu0/cache/index3/size", "1M")
        write("devices/system/cpu/cpu0/cache/index3/shared_cpu_list", "0")
        caches, core_class = read_linux(root)
        check(len(caches) == 3, "linux: 2 private L1 and 1 shared L2, got %d" % len(caches))
        check(core_class == {0: 1, 1: 0}, "linux: core classes %s" % core_class)
        rows = summarize(caches, core_class)
        check(any(r["core"] == "P-core" and r["level"] == 1 and r["size"] == 48 * 1024 for r in rows), "linux: P-core L1")
        check(any(r["core"] == "shared by all" and r["level"] == 2 and r["shared_by"] == 2 for r in rows), "linux: shared L2")
    check(_size("33M") == 33 * 1024 * 1024 and _cpu_list("0-2,5") == [0, 1, 2, 5], "parsers")

    for failure in failures:
        print("FAIL:", failure)
    print("cache_info selftest: %s" % ("ok" if not failures else "%d failures" % len(failures)))
    return 0 if not failures else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--json", help="also write the table to this file (input of entities_cache_calc.py --machine)")
    parser.add_argument("--selftest", action="store_true", help="parse synthetic inputs, read no machine")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    try:
        machine = read_machine()
    except OSError as error:
        print("cache_info: %s" % error, file=sys.stderr)
        return 1
    print_table(machine)
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(machine, indent=2) + "\n", encoding="utf-8")
        print("wrote %s" % args.json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
