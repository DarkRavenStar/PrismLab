# Tools/CheckBinaries.py
"""The checks of built programs. Each is one rule of the table RULES at the end of this file.

Usage: python -I Tools/CheckBinaries.py --list                                   the rules, one line each
       python -I Tools/CheckBinaries.py --rule paths <program>... [--root DIR]   Release programs name no folder of this PC
       python -I Tools/CheckBinaries.py --rule alignment <apk|folder|so>...      Android libraries are aligned for 16 KB pages
       python -I Tools/CheckBinaries.py --rule dlls <folder>...                  Windows programs find every DLL they need
       python -I Tools/CheckBinaries.py --rule <name> --selftest                 the rule's own judgements; reads no program
What each rule checks, and its exit codes, are written above its code.
"""

import argparse
import importlib.util
import os
import re
import struct
import sys
import tempfile
import zipfile
from pathlib import Path

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ROOT = tool_common.ROOT


# ---- rule paths -----------------------------------------------------------------------------------------------
# A released program must not name the folder it was built from.
# Searches each program (an executable or a library) for the path of the repository it was built from (--root, default: this
# checkout), with either slash and in any letter case, as 8-bit and as UTF-16 text. A Debug build keeps full paths and fails here:
# give it Release programs.
# Exit code 0 = no such path, 1 = found (each different one is listed), 2 = no program named, or one is missing.

SEPARATOR = r"[\\/]+"


def paths_in(data, root):
    """Every different path in `data` that starts with the folder `root`, sorted. A folder whose name only starts like the
    root's last one (prismlab-copy beside prismlab) does not count."""

    parts = re.split(SEPARATOR, str(root).rstrip("\\/"))
    start = SEPARATOR.join(re.escape(part) for part in parts)
    pattern = re.compile(start + r"(?![\w.-])[ !#-~]*", re.IGNORECASE)
    # The second UTF-16 reading is for text that starts at an odd offset.
    texts = (data.decode("utf-8", "replace"), data.decode("utf-16-le", "replace"), data[1:].decode("utf-16-le", "replace"))

    return sorted({found for text in texts for found in pattern.findall(text)})


def selftest_paths():
    windows = "C:\\work\\prismlab"
    wide = "\0C:\\work\\prismlab\\Source\\A.cpp\0".encode("utf-16-le")

    cases = (
        ("back slashes", windows, b"\0C:\\work\\prismlab\\Source\\A.cpp\0", 1),
        ("forward slashes, other letter case", windows, b"\0c:/Work/PrismLab/Source/A.cpp\0", 1),
        ("a POSIX folder", "/home/me/prismlab", b"\0/home/me/prismlab/Source/A.cpp\0", 1),
        ("the folder alone", windows, b"\0C:\\work\\prismlab\0", 1),
        ("UTF-16", windows, wide, 1),
        ("UTF-16 at an odd offset", windows, b"x" + wide, 1),
        ("a repository-relative path", windows, b"\0Source\\A.cpp\0.\\Source\\B.cpp\0", 0),
        ("a folder whose name only starts the same", windows, b"\0C:\\work\\prismlab-copy\\A.cpp\0", 0),
    )

    failures = 0

    for name, root, data, expected in cases:
        found = paths_in(data, root)

        if len(found) != expected:
            print(f"selftest failed: {name}: {found}, expected {expected} path(s)")
            failures += 1

    print("paths selftest: " + ("FAIL" if failures else "OK"))

    return 1 if failures else 0


def run_paths(arguments):
    parser = argparse.ArgumentParser(
        prog="CheckBinaries.py --rule paths", description="Fails when a built program names the folder it was built from."
    )
    parser.add_argument("programs", nargs="*", type=Path, help="Release executables or libraries")
    parser.add_argument("--root", type=Path, default=ROOT, help="the checkout they were built from (default: this one)")
    parser.add_argument("--selftest", action="store_true", help="check this rule's own judgements")
    options = parser.parse_args(arguments)

    if options.selftest:
        return selftest_paths()

    missing = [str(program) for program in options.programs if not program.is_file()]

    if missing or not options.programs:
        reason = f"no such program: {', '.join(missing)}" if missing else "name a program, or use --selftest"
        print(f"paths: {reason}")

        return 2

    root = options.root.absolute()
    failures = 0

    for program in options.programs:
        found = paths_in(program.read_bytes(), root)
        print(f"{program.name}: {len(found)} path(s) below {root}")

        for path in found:
            print(f"  {path}")

        failures += bool(found)

    return 1 if failures else 0


# ---- rule alignment -------------------------------------------------------------------------------------------
# The 64-bit native libraries of an Android build are aligned for 16 KB memory pages.
#
# Why:
#   - Android 15 devices can run with 16 KB pages.
#   - There an app that targets Android 15 or later is refused or crashes when a library's PT_LOAD segments are aligned to 4 KB.
#   - The native build must link with a segment alignment of at least 16384 bytes.
#     NDK r28 does it by default. Older NDKs need -Wl,-z,max-page-size=16384.
#   - Only the 64-bit ABIs (arm64-v8a, x86_64) matter: 32-bit libraries are exempt.
#
# What it checks:
#   - Every PT_LOAD program header of every 64-bit little-endian ELF shared library has p_align >= 16384.
#   - In an APK, a library stored without compression also starts at a multiple of 16384 bytes in the file.
#     The system maps it straight from the APK.
#     So a 4 KB-aligned zip entry cannot be mapped on a 16 KB device even when the ELF segments are aligned.
#
# Who calls it:
#   - Tools/Android.py runs it on the APK it has built.
#   - Android.py prints a warning, not an error, when a problem is found.
#
# Exit codes:
#   - 0 = all aligned.
#   - 1 = at least one library is not.
#   - 2 = bad arguments or nothing to check.
#
# Usage:
#     python -I Tools/CheckBinaries.py --rule alignment app-debug.apk          # the lib/arm64-v8a and lib/x86_64 entries of an APK
#     python -I Tools/CheckBinaries.py --rule alignment Build/AndroidHost     # every .so below a folder, ABI from the path if named
#     python -I Tools/CheckBinaries.py --rule alignment libmain.so libSDL3.so  # single files
#     python -I Tools/CheckBinaries.py --rule alignment --selftest             # builds small ELF files in memory; starts nothing

REQUIRED_ALIGNMENT = 16384  # bytes: the page size the library must be aligned for
ELF_MAGIC = b"\x7fELF"
ELF_IDENT_SIZE = 6  # the magic, then the class byte and the data-encoding byte
ELF_CLASS_64 = 2
ELF_DATA_LITTLE_ENDIAN = 1
PT_LOAD = 1
ELF64_HEADER_SIZE = 64
ELF64_PROGRAM_HEADER_SIZE = 56
PROGRAM_HEADER_OFFSET_FIELD = 32  # e_phoff, 8 bytes
PROGRAM_HEADER_SIZE_FIELD = 54  # e_phentsize, 2 bytes
PROGRAM_HEADER_COUNT_FIELD = 56  # e_phnum, 2 bytes
SEGMENT_TYPE_FIELD = 0  # p_type, 4 bytes, in a program header
SEGMENT_ALIGN_FIELD = 48  # p_align, 8 bytes, in a program header
CHECKED_ABIS = ("arm64-v8a", "x86_64")
EXEMPT_ABIS = ("armeabi-v7a", "x86")  # the 32-bit ABIs
ABI_PARENT_FOLDER = "lib"  # in an APK and in a Gradle output the ABI folder sits directly under it
ZIP_LOCAL_HEADER_SIZE = 30  # bytes before the entry's name in a zip local file header
ZIP_LOCAL_NAME_LENGTH_FIELD = 26  # file name length, 2 bytes, in the local header
ZIP_LOCAL_EXTRA_LENGTH_FIELD = 28  # extra field length, 2 bytes, in the local header
ZIP_LOCAL_SIGNATURE = b"PK\x03\x04"
EXIT_OK = 0
EXIT_UNALIGNED = 1
EXIT_USAGE = 2


class TruncatedElf(ValueError):
    """A 64-bit little-endian ELF image whose header or program header table is cut short or malformed."""


def load_segment_alignments(data):
    """The p_align of every PT_LOAD segment of a 64-bit little-endian ELF image, or None when `data` is not one.
    Raises TruncatedElf for one whose header or program header table does not fit in `data`."""

    if data[:4] != ELF_MAGIC or len(data) < ELF_IDENT_SIZE:
        return None

    if data[4] != ELF_CLASS_64 or data[5] != ELF_DATA_LITTLE_ENDIAN:
        return None

    if len(data) < ELF64_HEADER_SIZE:
        raise TruncatedElf(f"truncated ELF: {len(data)} bytes hold less than the {ELF64_HEADER_SIZE} byte header")

    table_offset = struct.unpack_from("<Q", data, PROGRAM_HEADER_OFFSET_FIELD)[0]
    entry_size = struct.unpack_from("<H", data, PROGRAM_HEADER_SIZE_FIELD)[0]
    entry_count = struct.unpack_from("<H", data, PROGRAM_HEADER_COUNT_FIELD)[0]

    if entry_count and entry_size < ELF64_PROGRAM_HEADER_SIZE:
        raise TruncatedElf(f"malformed ELF: program header size {entry_size} is below {ELF64_PROGRAM_HEADER_SIZE}")

    alignments = []

    for index in range(entry_count):
        start = table_offset + index * entry_size

        if start + ELF64_PROGRAM_HEADER_SIZE > len(data):
            raise TruncatedElf(f"truncated ELF: program header {index} of {entry_count} lies beyond the {len(data)} bytes")

        if struct.unpack_from("<I", data, start + SEGMENT_TYPE_FIELD)[0] == PT_LOAD:
            alignments.append(struct.unpack_from("<Q", data, start + SEGMENT_ALIGN_FIELD)[0])

    return alignments


def problem_of(name, data):
    """A one-line problem for the library `name` holding `data`, "" when it is fine or not a 64-bit ELF."""

    try:
        alignments = load_segment_alignments(data)
    except TruncatedElf as error:
        return f"{name}: {error}"

    if alignments is None:
        return ""

    too_small = sorted(set(a for a in alignments if a < REQUIRED_ALIGNMENT))

    if not too_small:
        return ""

    return f"{name}: PT_LOAD alignment {', '.join(str(a) for a in too_small)} is below {REQUIRED_ALIGNMENT}"


def is_checked_abi(path_text):
    """True for a library whose path names a 64-bit ABI, or names none (a loose file is always checked)."""

    parts = path_text.replace("\\", "/").split("/")
    abis = CHECKED_ABIS + EXEMPT_ABIS

    # The ABI is the folder directly under the nearest `lib` folder; a loose build folder has none, and then the last ABI-named
    # folder decides. A folder far above the file that happens to be named like an ABI says nothing about it.
    for index in range(len(parts) - 2, -1, -1):
        if parts[index] == ABI_PARENT_FOLDER and parts[index + 1] in abis:
            return parts[index + 1] in CHECKED_ABIS

    named = [part for part in parts[:-1] if part in abis]

    return not named or named[-1] in CHECKED_ABIS


def stored_data_offset(apk_file, info):
    """The file offset where the bytes of the zip entry `info` start (read from its local header), or None when unreadable."""

    apk_file.seek(info.header_offset)
    header = apk_file.read(ZIP_LOCAL_HEADER_SIZE)

    if len(header) < ZIP_LOCAL_HEADER_SIZE or header[:4] != ZIP_LOCAL_SIGNATURE:
        return None

    name_length = struct.unpack_from("<H", header, ZIP_LOCAL_NAME_LENGTH_FIELD)[0]
    extra_length = struct.unpack_from("<H", header, ZIP_LOCAL_EXTRA_LENGTH_FIELD)[0]

    return info.header_offset + ZIP_LOCAL_HEADER_SIZE + name_length + extra_length


def zip_alignment_problem(apk_file, info):
    """A one-line problem when the stored (uncompressed) entry `info` does not start on a 16 KB boundary, else ""."""

    if info.compress_type != zipfile.ZIP_STORED:
        return ""  # a compressed library is unpacked to a file at install time, so its place in the APK does not matter

    offset = stored_data_offset(apk_file, info)

    if offset is None or offset % REQUIRED_ALIGNMENT == 0:
        return ""

    return f"{info.filename}: stored uncompressed at APK offset {offset}, which is not a multiple of {REQUIRED_ALIGNMENT}"


def check_apk(path):
    """(problems, number of libraries read) for the lib/<abi>/*.so entries of the APK at `path`."""

    problems = []
    count = 0

    with zipfile.ZipFile(path) as apk, open(path, "rb") as apk_file:
        for info in apk.infolist():
            entry = info.filename

            if entry.startswith("lib/") and entry.endswith(".so") and is_checked_abi(entry):
                count += 1
                found = problem_of(entry, apk.read(entry))

                if found:
                    problems.append(found)

                found = zip_alignment_problem(apk_file, info)

                if found:
                    problems.append(found)

    return problems, count


def check_files(paths):
    """(problems, number of libraries read) for the .so files in `paths`, folders searched recursively."""

    problems = []
    count = 0

    for path in paths:
        candidates = sorted(path.rglob("*.so")) if path.is_dir() else [path]

        for candidate in candidates:
            if not is_checked_abi(candidate.as_posix()):
                continue

            count += 1
            found = problem_of(candidate.as_posix(), candidate.read_bytes())

            if found:
                problems.append(found)

    return problems, count


def check_paths(paths, unreadable=None):
    """(problems, number of libraries read) for APKs, folders and loose files. An APK that cannot be read is added to the list
    `unreadable` as "<path>: not a readable APK (<error>)"; without such a list its error is raised."""

    problems = []
    count = 0
    loose = []

    for path in paths:
        if path.suffix.lower() == ".apk":
            try:
                found, read = check_apk(path)
            except (zipfile.BadZipFile, OSError) as error:
                if unreadable is None:
                    raise

                unreadable.append(f"{path}: not a readable APK ({error})")
                continue

            problems += found
            count += read
        else:
            loose.append(path)

    found, read = check_files(loose)

    return problems + found, count + read


def make_elf(alignments, machine=183, is_64_bit=True):
    """A minimal ELF header with one PT_LOAD program header per entry of `alignments` (for the selftest)."""

    header = bytearray(ELF64_HEADER_SIZE)
    header[0:4] = ELF_MAGIC
    header[4] = ELF_CLASS_64 if is_64_bit else 1
    header[5] = ELF_DATA_LITTLE_ENDIAN
    struct.pack_into("<Q", header, PROGRAM_HEADER_OFFSET_FIELD, ELF64_HEADER_SIZE)
    struct.pack_into("<H", header, 18, machine)
    struct.pack_into("<H", header, PROGRAM_HEADER_SIZE_FIELD, ELF64_PROGRAM_HEADER_SIZE)
    struct.pack_into("<H", header, PROGRAM_HEADER_COUNT_FIELD, len(alignments) + 1)
    table = bytearray()
    other = bytearray(ELF64_PROGRAM_HEADER_SIZE)  # a PT_NULL entry first: only PT_LOAD is judged
    table += other

    for alignment in alignments:
        entry = bytearray(ELF64_PROGRAM_HEADER_SIZE)
        struct.pack_into("<I", entry, SEGMENT_TYPE_FIELD, PT_LOAD)
        struct.pack_into("<Q", entry, SEGMENT_ALIGN_FIELD, alignment)
        table += entry

    return bytes(header + table)


def add_aligned(apk, name, data):
    """Stores `data` under `name` so that it starts on a 16 KB boundary of the archive (for the selftest)."""

    info = zipfile.ZipInfo(name)
    info.compress_type = zipfile.ZIP_STORED
    padding_id = 0xD935  # the extra-field id the Android zip tools use for alignment padding
    extra_header_size = 4  # id and size, 2 bytes each
    start = apk.fp.tell() + ZIP_LOCAL_HEADER_SIZE + len(name.encode("utf-8"))
    padding = (-start) % REQUIRED_ALIGNMENT

    if 0 < padding < extra_header_size:
        padding += REQUIRED_ALIGNMENT

    if padding:
        info.extra = struct.pack("<HH", padding_id, padding - extra_header_size) + bytes(padding - extra_header_size)

    apk.writestr(info, data)


def selftest_alignment():
    failures = []

    def expect(label, found, wanted):
        if found != wanted:
            failures.append(f"{label}: {found!r}, expected {wanted!r}")

    expect("aligned", problem_of("a.so", make_elf([16384, 65536])), "")
    expect("4 KB", problem_of("b.so", make_elf([4096, 16384])), "b.so: PT_LOAD alignment 4096 is below 16384")
    expect("not ELF", problem_of("c.so", b"hello world" * 10), "")
    expect("32-bit ELF is exempt", problem_of("d.so", make_elf([4096], is_64_bit=False)), "")
    truncated = make_elf([4096, 4096])[:-10]
    expect("truncated table is a problem", problem_of("t.so", truncated).startswith("t.so: truncated ELF"), True)
    expect("truncated header is a problem", problem_of("h.so", make_elf([16384])[:40]).startswith("h.so: truncated ELF"), True)
    header_only = problem_of("o.so", make_elf([16384])[:ELF64_HEADER_SIZE])
    expect("a table beyond the file is a problem", header_only.startswith("o.so: truncated"), True)
    expect("truncated 32-bit ELF is ignored", problem_of("w.so", make_elf([4096], is_64_bit=False)[:40]), "")
    expect("ELF magic alone is ignored", problem_of("m.so", ELF_MAGIC), "")
    expect("empty file", problem_of("e.so", b""), "")
    expect("is_checked_abi arm64", is_checked_abi("lib/arm64-v8a/libmain.so"), True)
    expect("is_checked_abi armeabi", is_checked_abi("lib/armeabi-v7a/libmain.so"), False)
    expect("is_checked_abi loose", is_checked_abi("libmain.so"), True)
    expect("is_checked_abi far ABI folder", is_checked_abi("C:/work/x86_64/build/armeabi-v7a/libx.so"), False)
    expect("is_checked_abi 32-bit above lib", is_checked_abi("C:/work/armeabi-v7a/app/lib/arm64-v8a/libx.so"), True)
    expect("is_checked_abi 64-bit above lib", is_checked_abi("C:/work/arm64-v8a/app/lib/armeabi-v7a/libx.so"), False)
    expect("is_checked_abi last ABI folder", is_checked_abi("C:/work/arm64-v8a/x86/libx.so"), False)
    expect("is_checked_abi ABI above a loose file", is_checked_abi("x86/build/libx.so"), False)
    expect("is_checked_abi backslashes", is_checked_abi("C:\\work\\x86\\lib\\x86_64\\libx.so"), True)

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        apk_path = root / "app.apk"

        with zipfile.ZipFile(apk_path, "w") as apk:
            apk.writestr("classes.dex", b"dex")
            add_aligned(apk, "lib/arm64-v8a/libgood.so", make_elf([16384]))
            add_aligned(apk, "lib/arm64-v8a/libbad.so", make_elf([4096]))
            apk.writestr("lib/armeabi-v7a/libold.so", make_elf([4096]))

        problems, count = check_apk(apk_path)
        expect("apk problems", problems, ["lib/arm64-v8a/libbad.so: PT_LOAD alignment 4096 is below 16384"])
        expect("apk count", count, 2)
        crooked_path = root / "crooked.apk"

        with zipfile.ZipFile(crooked_path, "w") as apk:
            apk.writestr("classes.dex", b"dex")
            apk.writestr("lib/arm64-v8a/libcrooked.so", make_elf([16384]))  # ELF fine, entry at a 4 KB-ish offset

        problems, count = check_apk(crooked_path)
        expect("zip offset", (len(problems), count), (1, 1))
        expect("zip offset text", "not a multiple of 16384" in (problems[0] if problems else ""), True)
        deflated_path = root / "deflated.apk"

        with zipfile.ZipFile(deflated_path, "w", compression=zipfile.ZIP_DEFLATED) as apk:
            apk.writestr("classes.dex", b"dex")
            apk.writestr("lib/arm64-v8a/libpacked.so", make_elf([16384]))

        expect("compressed entry is exempt from the zip offset", check_apk(deflated_path), ([], 1))
        broken_path = root / "broken.apk"
        broken_path.write_bytes(b"this is not a zip file")
        unreadable = []
        expect("corrupt apk", (check_paths([broken_path], unreadable)[1], len(unreadable)), (0, 1))
        expect("corrupt apk text", unreadable[0].startswith(f"{broken_path}: not a readable APK ("), True)

        try:
            check_apk(broken_path)
            failures.append("check_apk accepted a corrupt apk")
        except zipfile.BadZipFile:
            pass

        (root / "x86_64").mkdir()
        (root / "x86_64" / "libok.so").write_bytes(make_elf([65536]))
        problems, count = check_paths([root / "x86_64"])
        expect("folder", (problems, count), ([], 1))

    for failure in failures:
        print(f"selftest failed: {failure}")

    print("alignment selftest: " + ("FAIL" if failures else "OK"))

    return EXIT_UNALIGNED if failures else EXIT_OK


def run_alignment(arguments):
    parser = argparse.ArgumentParser(
        prog="CheckBinaries.py --rule alignment", description="Check 16 KB page alignment of 64-bit Android native libraries."
    )
    parser.add_argument("paths", nargs="*", type=Path, help="APK files, folders or .so files")
    parser.add_argument("--selftest", action="store_true", help="check this rule's own judgements")
    options = parser.parse_args(arguments)

    if options.selftest:
        return selftest_alignment()

    if not options.paths:
        parser.error("name an APK, a folder or a .so file, or use --selftest")

    missing = [path for path in options.paths if not path.exists()]

    if missing:
        print("not found: " + ", ".join(str(path) for path in missing), file=sys.stderr)

        return EXIT_USAGE

    unreadable = []
    problems, count = check_paths(options.paths, unreadable)

    if unreadable:
        print("\n".join(unreadable), file=sys.stderr)

        return EXIT_USAGE

    if count == 0:
        print("no 64-bit native library found to check", file=sys.stderr)

        return EXIT_USAGE

    for problem in problems:
        print(problem)

    print(f"checked {count} libraries: {'all aligned to 16 KB' if not problems else f'{len(problems)} not aligned'}")

    return EXIT_UNALIGNED if problems else EXIT_OK


# ---- rule dlls ------------------------------------------------------------------------------------------------
# A folder of Windows programs must start on a PC where nothing else is installed.
#
# How it works:
#   - Reads the import tables of every .exe and .dll directly in the folder, the normal and the delayed one.
#   - A DLL counts as found when it is beside the program, or when it belongs to Windows.
#   - A file that is not a whole 64-bit program (cut short, 32-bit) is a problem too.
#
# Must be beside the program:
#   - The Visual C++ runtime and the Vulkan loader do not belong to Windows.
#   - Many PCs have them in System32 because another program or a driver brought them. A new PC does not.
#
# Exit code:
#   - 0: every DLL is found.
#   - 1: a problem, each is listed.
#   - 2: no folder named, or it is missing or holds no program.

PROGRAM_SUFFIXES = (".exe", ".dll")
# The C++ runtime of Visual Studio (msvcp140.dll, msvcp140_atomic_wait.dll, vcruntime140_1.dll, ...).
CPP_RUNTIME = re.compile(r"^(?:msvcp|vcruntime|concrt|vccorlib)\d+\w*\.dll$", re.IGNORECASE)
# Other libraries that installers put into System32: OpenMP, MFC, the Debug C runtime, the Vulkan loader.
BROUGHT_BY_OTHERS = re.compile(r"^(?:vcomp\w*|vcamp\w*|mfc\w*|ucrtbased|vulkan-1)\.dll$", re.IGNORECASE)
WINDOWS_API_SET = re.compile(r"^(?:api|ext)-ms-", re.IGNORECASE)  # names that Windows resolves itself, no files
DOS_MAGIC = b"MZ"
PE_OFFSET_FIELD = 0x3C  # e_lfanew, 4 bytes: where the PE header starts
PE_MAGIC = b"PE\0\0"
PE_SECTION_COUNT_FIELD = 6  # 2 bytes, from the PE header
PE_OPTIONAL_SIZE_FIELD = 20  # 2 bytes, from the PE header
PE_OPTIONAL_HEADER = 24  # where the optional header starts, from the PE header
PE_64_BIT_MAGIC = 0x20B
PE_64_BIT_DIRECTORIES = 112  # where the data directories start in a 64-bit optional header
PE_DIRECTORY_SIZE = 8  # address and size, 4 bytes each
PE_SECTION_SIZE = 40
PE_SECTION_FIELDS = 8  # virtual size, virtual address, raw size, raw offset, 4 bytes each
# (index of the data directory, size of one descriptor, offset of the name's address in it)
PE_IMPORT_TABLES = ((1, 20, 12), (13, 32, 4))


def imported_dlls(data):
    """The names of the DLLs that the 64-bit Windows program `data` imports, in lower case, sorted. Raises ValueError for another file."""

    try:
        return read_import_tables(data)
    except (struct.error, UnicodeDecodeError) as error:
        raise ValueError(f"a damaged program: {error}") from error


def read_import_tables(data):
    if data[: len(DOS_MAGIC)] != DOS_MAGIC:
        raise ValueError("not a Windows program")

    pe = struct.unpack_from("<I", data, PE_OFFSET_FIELD)[0]
    optional = pe + PE_OPTIONAL_HEADER

    if data[pe : pe + len(PE_MAGIC)] != PE_MAGIC or struct.unpack_from("<H", data, optional)[0] != PE_64_BIT_MAGIC:
        raise ValueError("not a 64-bit Windows program")

    first_section = optional + struct.unpack_from("<H", data, pe + PE_OPTIONAL_SIZE_FIELD)[0]

    sections = [
        struct.unpack_from("<4I", data, first_section + index * PE_SECTION_SIZE + PE_SECTION_FIELDS)
        for index in range(struct.unpack_from("<H", data, pe + PE_SECTION_COUNT_FIELD)[0])
    ]

    def file_offset(address):
        for virtual_size, virtual_address, raw_size, raw_offset in sections:
            if virtual_address <= address < virtual_address + max(virtual_size, raw_size):
                return address - virtual_address + raw_offset

        raise ValueError(f"address {address:#x} is in no section")

    names = set()

    for directory, descriptor_size, name_field in PE_IMPORT_TABLES:
        table = struct.unpack_from("<I", data, optional + PE_64_BIT_DIRECTORIES + directory * PE_DIRECTORY_SIZE)[0]

        if table == 0:
            continue

        descriptor = file_offset(table)

        while name_address := struct.unpack_from("<I", data, descriptor + name_field)[0]:
            name = file_offset(name_address)
            names.add(data[name : data.index(b"\0", name)].decode("ascii").lower())
            descriptor += descriptor_size

    return sorted(names)


def missing_dlls(folder, windows_folder):
    """One line `<program> needs <DLL>` for every DLL that a program directly in `folder` imports and that a new PC would not find, and
    one for every file that is not a 64-bit program."""

    beside = {path.name.lower(): path for path in folder.iterdir() if path.suffix.lower() in PROGRAM_SUFFIXES}
    problems = []

    for program, path in sorted(beside.items()):
        try:
            names = imported_dlls(path.read_bytes())
        except ValueError as error:
            problems.append(f"{program}: {error}")
            continue

        for name in names:
            is_brought = CPP_RUNTIME.match(name) or BROUGHT_BY_OTHERS.match(name)
            is_windows_file = WINDOWS_API_SET.match(name) or (windows_folder / name).is_file()

            if name not in beside and (is_brought or not is_windows_file):
                problems.append(f"{program} needs {name}")

    return problems


def make_program(imports, delayed=()):
    """A small 64-bit Windows program with one section that holds the import tables of the DLLs `imports` and `delayed`."""

    pe, section_address, section_offset = 0x40, 0x1000, 0x400
    body, directories = bytearray(), {}

    for (directory, descriptor_size, name_field), names in zip(PE_IMPORT_TABLES, (imports, delayed), strict=True):
        if not names:
            continue

        table = len(body)
        directories[directory] = section_address + table
        body += bytes(descriptor_size * (len(names) + 1))  # the empty descriptor at the end closes the table

        for index, name in enumerate(names):
            struct.pack_into("<I", body, table + index * descriptor_size + name_field, section_address + len(body))
            body += name.encode("ascii") + b"\0"

    data = bytearray(section_offset) + body
    optional_size = PE_64_BIT_DIRECTORIES + 16 * PE_DIRECTORY_SIZE
    optional = pe + PE_OPTIONAL_HEADER
    data[: len(DOS_MAGIC)] = DOS_MAGIC
    data[pe : pe + len(PE_MAGIC)] = PE_MAGIC
    struct.pack_into("<I", data, PE_OFFSET_FIELD, pe)
    struct.pack_into("<H", data, pe + PE_SECTION_COUNT_FIELD, 1)
    struct.pack_into("<H", data, pe + PE_OPTIONAL_SIZE_FIELD, optional_size)
    struct.pack_into("<H", data, optional, PE_64_BIT_MAGIC)

    for directory, address in directories.items():
        struct.pack_into("<I", data, optional + PE_64_BIT_DIRECTORIES + directory * PE_DIRECTORY_SIZE, address)

    section = optional + optional_size + PE_SECTION_FIELDS
    struct.pack_into("<4I", data, section, len(body), section_address, len(body), section_offset)

    return bytes(data)


def selftest_dlls():
    failures = 0

    with tempfile.TemporaryDirectory() as scratch:
        windows = Path(scratch) / "System32"
        windows.mkdir()

        for name in ("kernel32.dll", "vcruntime140.dll", "vcomp140.dll", "vulkan-1.dll"):  # a PC where another program brought the runtime
            (windows / name).write_bytes(make_program([]))

        runtime = {"VCRUNTIME140.dll": make_program(["KERNEL32.dll"])}
        whole = make_program(["KERNEL32.dll"])
        narrow = bytearray(whole)
        struct.pack_into("<H", narrow, 0x40 + PE_OPTIONAL_HEADER, 0x10B)  # the mark of a 32-bit program

        cases = (
            ("OpenMP in System32 does not count", {"a.exe": make_program(["VCOMP140.dll"])}, ["a.exe needs vcomp140.dll"]),
            ("the Vulkan loader does not count", {"a.exe": make_program(["vulkan-1.dll"])}, ["a.exe needs vulkan-1.dll"]),
            ("a 32-bit program", {"a.exe": bytes(narrow)}, ["a.exe: not a 64-bit Windows program"]),
            ("a program cut short", {"a.exe": whole[:100]}, ["a.exe: a damaged program"]),
            ("two bytes of a program", {"a.exe": whole[:2]}, ["a.exe: a damaged program"]),
            ("only DLLs of Windows", {"a.exe": make_program(["KERNEL32.dll", "api-ms-win-crt-heap-l1-1-0.dll"])}, []),
            ("the runtime in System32 does not count", {"a.exe": make_program(["VCRUNTIME140.dll"])}, ["a.exe needs vcruntime140.dll"]),
            ("the runtime beside the program", {"a.exe": make_program(["VCRUNTIME140.dll"]), **runtime}, []),
            ("a delayed import", {"a.exe": make_program(["KERNEL32.dll"], ["other.dll"])}, ["a.exe needs other.dll"]),
            ("a DLL that needs another", {"b.dll": make_program(["MSVCP140_ATOMIC_WAIT.dll"])}, ["b.dll needs msvcp140_atomic_wait.dll"]),
            ("a file that is no program", {"a.exe": b"text"}, ["a.exe: not a Windows program"]),
        )

        for index, (name, files, expected) in enumerate(cases):
            folder = Path(scratch) / str(index)
            folder.mkdir()

            for file_name, data in files.items():
                (folder / file_name).write_bytes(data)

            found = [re.sub("(damaged program):.*", r"\1", line) for line in missing_dlls(folder, windows)]

            if found != expected:
                print(f"selftest failed: {name}: {found}, expected {expected}")
                failures += 1

    print("dlls selftest: " + ("FAIL" if failures else "OK"))

    return 1 if failures else 0


def system_folder():
    return Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32"


def run_dlls(arguments):
    parser = argparse.ArgumentParser(
        prog="CheckBinaries.py --rule dlls", description="Check that the Windows programs of a folder find every DLL on a new PC."
    )
    parser.add_argument("folders", nargs="*", type=Path, help="folders that hold programs")
    parser.add_argument("--selftest", action="store_true", help="check this rule's own judgements")
    options = parser.parse_args(arguments)

    if options.selftest:
        return selftest_dlls()

    if not options.folders:
        parser.error("name a folder, or use --selftest")

    problems = []

    for folder in options.folders:
        if not folder.is_dir() or not any(path.suffix.lower() in PROGRAM_SUFFIXES for path in folder.iterdir()):
            print(f"no folder with programs: {folder}", file=sys.stderr)

            return 2

        problems += [f"{folder}: {problem}" for problem in missing_dlls(folder, system_folder())]

    for problem in problems:
        print(problem)

    print("dlls: " + (f"{len(problems)} problems" if problems else "every DLL is there"))

    return 1 if problems else 0


RULES = (
    tool_common.Rule("paths", run_paths, "a release program contains no path of the PC that built it"),
    tool_common.Rule("alignment", run_alignment, "Android libraries are aligned for 16 KB memory pages"),
    tool_common.Rule("dlls", run_dlls, "Windows programs find every DLL they need on a new PC"),
)


if __name__ == "__main__":
    sys.exit(tool_common.run_rule("Tools/CheckBinaries.py", RULES, sys.argv[1:]))
