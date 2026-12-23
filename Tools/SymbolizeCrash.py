# Tools/SymbolizeCrash.py
# Resolves the addresses in a crash report written by Source/Platform (Linux, Android, HarmonyOS) to function names.
"""Usage:
  python -I Tools/SymbolizeCrash.py <report.txt> --symbols <folder> [--symbolizer <program>]
  python -I Tools/SymbolizeCrash.py --selftest

The report holds only raw addresses and each loaded module's build id, so a shipped program can stay stripped.
Keep the unstripped files of each build. In the symbols folder a module is found as <folder>/<build id>,
<folder>/<build id>.debug or <folder>/<file name>, else as the file of any name with the report's build id (Android maps a
library straight from the package, so the report names the .apk), all searched recursively; a file whose build id differs from
the report's is ignored, because its addresses would be wrong.

The resolver is llvm-symbolizer, else addr2line, from PATH (or --symbolizer). Windows minidumps need neither: open them
in Visual Studio or WinDbg with the build's .pdb files.
"""

import argparse
import glob
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

REPORT_MAGIC = "PRISMLAB_CRASH_REPORT 1"
MODULE_LINE = re.compile(r"^module (\d+) base (0x[0-9a-f]+) end (0x[0-9a-f]+) bias (0x[0-9a-f]+) build_id (\S+) path (.*)$")
ADDRESS_LINE = re.compile(r"^(frame|stack_candidate) (\d+) (0x[0-9a-f]+)(?: module (\d+) offset (0x[0-9a-f]+))?$")
ELF_MAGIC = b"\x7fELF"
ELF64_CLASS = 2
PT_NOTE = 4
NT_GNU_BUILD_ID = 3
GNU_NOTE_NAME = b"GNU\0"
ELF64_PROGRAM_HEADER_BYTES = 56
ELF32_PROGRAM_HEADER_BYTES = 32
MAX_BUILD_ID_BYTES = 4096


def parse_report(text):
    """Returns (fields, modules by index, addresses). Raises ValueError on a report of another format."""
    lines = text.splitlines()
    if not lines or lines[0] != REPORT_MAGIC:
        raise ValueError("not a crash report of this format")
    fields, modules, addresses = {}, {}, []
    for line in lines[1:]:
        module = MODULE_LINE.match(line)
        address = ADDRESS_LINE.match(line)
        if module:
            modules[int(module.group(1))] = dict(
                base=int(module.group(2), 16), end=int(module.group(3), 16), build_id=module.group(5), path=module.group(6)
            )
        elif address:
            addresses.append(
                dict(
                    kind=address.group(1),
                    index=int(address.group(2)),
                    address=int(address.group(3), 16),
                    module=int(address.group(4)) if address.group(4) else None,
                    offset=int(address.group(5), 16) if address.group(5) else None,
                )
            )
        elif " " in line:
            key, value = line.split(" ", 1)
            fields[key] = value
    return fields, modules, addresses


def read_build_id(path):
    """The GNU build id of an ELF32 or ELF64 file as hex, or None."""
    try:
        with open(path, "rb") as stream:
            size = stream.seek(0, 2)
            stream.seek(0)
            header = stream.read(64)
            if len(header) < 52 or header[:4] != ELF_MAGIC or header[4] not in (1, 2) or header[5] not in (1, 2):
                return None
            endian = "<" if header[5] == 1 else ">"
            is_64 = header[4] == ELF64_CLASS
            program_offset = struct.unpack_from(endian + ("Q" if is_64 else "I"), header, 32 if is_64 else 28)[0]
            entry_size, count = struct.unpack_from(endian + "HH", header, 54 if is_64 else 42)
            minimum = ELF64_PROGRAM_HEADER_BYTES if is_64 else ELF32_PROGRAM_HEADER_BYTES
            if entry_size < minimum or program_offset + entry_size * count > size:
                return None
            for index in range(count):
                stream.seek(program_offset + index * entry_size)
                program = stream.read(minimum)
                if struct.unpack_from(endian + "I", program)[0] != PT_NOTE:
                    continue
                note = struct.unpack_from(endian + ("Q" if is_64 else "I"), program, 8 if is_64 else 4)[0]
                length = struct.unpack_from(endian + ("Q" if is_64 else "I"), program, 32 if is_64 else 16)[0]
                end = min(size, note + length)
                while note + 12 <= end:
                    stream.seek(note)
                    name_size, description_size, note_type = struct.unpack(endian + "III", stream.read(12))
                    name_start = note + 12
                    description_start = name_start + ((name_size + 3) & ~3)
                    if description_start + description_size > end:
                        break
                    if note_type == NT_GNU_BUILD_ID and name_size == len(GNU_NOTE_NAME) and description_size <= MAX_BUILD_ID_BYTES:
                        if stream.read(name_size) == GNU_NOTE_NAME:
                            stream.seek(description_start)
                            return stream.read(description_size).hex()
                    note = description_start + ((description_size + 3) & ~3)
    except (OSError, ValueError, OverflowError, struct.error):
        return None
    return None


def index_build_ids(folder):
    """The file of every build id below `folder`; of several with the same id the largest, which is the one with the symbols."""
    files = {}
    for candidate in sorted(Path(folder).rglob("*")):
        build_id = read_build_id(candidate) if candidate.is_file() else None
        if build_id and (build_id not in files or candidate.stat().st_size > files[build_id].stat().st_size):
            files[build_id] = candidate
    return files


def find_symbol_file(folder, module, files_by_build_id):
    build_id = module["build_id"]
    names = [build_id, build_id + ".debug", Path(module["path"]).name]
    for name in names:
        if not name:
            continue  # rglob("") raises ValueError
        for candidate in Path(folder).rglob(glob.escape(name)):  # a name with [ or * is a file name, not a pattern
            if candidate.is_file() and read_build_id(candidate) == build_id:
                return candidate
    return files_by_build_id.get(build_id)


def resolve(program, symbol_file, offset):
    if Path(program).stem.startswith("llvm-symbolizer"):
        command = [program, f"--obj={symbol_file}", "--demangle", hex(offset)]
    else:
        command = [program, "-f", "-C", "-e", str(symbol_file), hex(offset)]
    result = subprocess.run(command, capture_output=True, text=True, errors="replace")
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    return " ".join(lines[:2]) if lines else "?"


def symbolize(report_path, folder, program):
    fields, modules, addresses = parse_report(Path(report_path).read_text(encoding="utf-8", errors="replace"))
    print(
        f"signal {fields.get('signal', '?')} {fields.get('signal_name', '?')}  fault_address {fields.get('fault_address', '?')}  thread {fields.get('tid', '?')}"
    )
    files = {}
    files_by_build_id = index_build_ids(folder)
    for index, module in modules.items():
        files[index] = find_symbol_file(folder, module, files_by_build_id) if module["build_id"] != "-" else None
    for row in addresses:
        label = f"{row['kind']:<15} {row['index']:>3}  {row['address']:#018x}"
        if row["module"] is None:
            print(f"{label}  (no module)")
            continue
        module = modules.get(row["module"])
        file = files.get(row["module"])
        if file is None:
            name = Path(module["path"]).name if module else "?"
            print(f"{label}  {name}+{row['offset']:#x}  (no symbols, build id {module['build_id'] if module else '?'})")
        else:
            print(f"{label}  {resolve(program, file, row['offset'])}")
    return 0


SELFTEST_REPORT = """PRISMLAB_CRASH_REPORT 1
time_unix 1700000000
pid 10
tid 11
signal 11
signal_name SIGSEGV
code 1
fault_address 0x0000000000000000
pc 0x0000555500001234
module 0 base 0x0000555500000000 end 0x0000555500010000 bias 0x0000555500000000 build_id abcd path /tmp/my prog
module 1 base 0x00007f0000000000 end 0x00007f0000020000 bias 0x00007f0000000000 build_id - path /lib/libc.so.6
frame 0 0x0000555500001234 module 0 offset 0x0000000000001234
frame 1 0x0000000000000042
stack_candidate 0 0x00007f0000000100 module 1 offset 0x0000000000000100
end
"""


def make_selftest_elf(build_id):
    """A minimal ELF64 file with one PT_NOTE holding a GNU build id."""
    note = struct.pack("<III", 4, len(build_id), NT_GNU_BUILD_ID) + GNU_NOTE_NAME + build_id
    header_bytes = 64
    header = bytearray(header_bytes)
    header[:4] = ELF_MAGIC
    header[4] = ELF64_CLASS
    header[5] = 1
    struct.pack_into("<Q", header, 32, header_bytes)
    struct.pack_into("<H", header, 56, 1)
    struct.pack_into("<H", header, 54, ELF64_PROGRAM_HEADER_BYTES)
    program = bytearray(ELF64_PROGRAM_HEADER_BYTES)
    struct.pack_into("<I", program, 0, PT_NOTE)
    note_offset = header_bytes + ELF64_PROGRAM_HEADER_BYTES
    struct.pack_into("<Q", program, 8, note_offset)
    struct.pack_into("<Q", program, 32, len(note))
    return bytes(header) + bytes(program) + note


def make_selftest_elf32(build_id, endian):
    note = struct.pack(endian + "III", 4, len(build_id), NT_GNU_BUILD_ID) + GNU_NOTE_NAME + build_id
    header = bytearray(52)
    header[:4] = ELF_MAGIC
    header[4:6] = bytes((1, 1 if endian == "<" else 2))
    struct.pack_into(endian + "I", header, 28, len(header))
    struct.pack_into(endian + "HH", header, 42, ELF32_PROGRAM_HEADER_BYTES, 1)
    program = bytearray(ELF32_PROGRAM_HEADER_BYTES)
    struct.pack_into(endian + "II", program, 0, PT_NOTE, len(header) + len(program))
    struct.pack_into(endian + "I", program, 16, len(note))
    return bytes(header) + bytes(program) + note


def selftest():
    import tempfile

    fields, modules, addresses = parse_report(SELFTEST_REPORT)
    assert fields["signal_name"] == "SIGSEGV"
    assert modules[0]["path"] == "/tmp/my prog" and modules[0]["build_id"] == "abcd"
    assert modules[1]["build_id"] == "-"
    assert len(addresses) == 3 and addresses[0]["offset"] == 0x1234
    assert addresses[1]["module"] is None and addresses[2]["kind"] == "stack_candidate"
    try:
        parse_report("something else")
        raise AssertionError("a foreign file must be rejected")
    except ValueError:
        pass
    with tempfile.TemporaryDirectory() as folder:
        good = Path(folder) / "my prog"
        good.write_bytes(make_selftest_elf(bytes.fromhex("abcd")))
        truncated = Path(folder) / "truncated"
        truncated.write_bytes(ELF_MAGIC + bytes([ELF64_CLASS]))
        assert read_build_id(truncated) is None
        wrong = Path(folder) / "sub" / "my prog"
        wrong.parent.mkdir()
        wrong.write_bytes(make_selftest_elf(bytes.fromhex("ffff")))
        assert read_build_id(good) == "abcd"
        for endian in ("<", ">"):
            elf32 = Path(folder) / ("little32" if endian == "<" else "big32")
            elf32.write_bytes(make_selftest_elf32(bytes.fromhex("1234"), endian))
            assert read_build_id(elf32) == "1234"
            elf32.write_bytes(elf32.read_bytes()[:-1])
            assert read_build_id(elf32) is None
        assert find_symbol_file(folder, modules[0], {}) == good
        assert find_symbol_file(folder, dict(build_id="1234", path="/x/my prog"), {}) is None
        bracketed = Path(folder) / "lib[1].so"
        bracketed.write_bytes(make_selftest_elf(bytes.fromhex("beef")))
        assert find_symbol_file(folder, dict(build_id="beef", path="/x/lib[1].so"), {}) == bracketed  # [ is part of the name
        assert find_symbol_file(folder, dict(build_id="beef", path=""), {}) is None  # an empty name is skipped, not an error
        unstripped = Path(folder) / "unstripped" / "libmain.so"
        unstripped.parent.mkdir()
        unstripped.write_bytes(make_selftest_elf(bytes.fromhex("cafe")) + bytes(64))
        stripped = Path(folder) / "libmain.so"
        stripped.write_bytes(make_selftest_elf(bytes.fromhex("cafe")))
        files = index_build_ids(folder)
        assert find_symbol_file(folder, dict(build_id="cafe", path="/data/app/x/base.apk"), files) == unstripped
        assert find_symbol_file(folder, dict(build_id="0123", path="/data/app/x/base.apk"), files) is None
    print("symbolize_crash selftest: OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Resolve a PrismLab crash report to function names")
    parser.add_argument("report", nargs="?")
    parser.add_argument("--symbols", help="folder of unstripped files")
    parser.add_argument("--symbolizer", help="llvm-symbolizer or addr2line program")
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    if not args.report or not args.symbols:
        parser.error("a report and --symbols are required")
    program = args.symbolizer or shutil.which("llvm-symbolizer") or shutil.which("addr2line")
    if not program:
        print("neither llvm-symbolizer nor addr2line found on PATH", file=sys.stderr)
        return 2
    return symbolize(args.report, args.symbols, program)


if __name__ == "__main__":
    sys.exit(main())
