#!/usr/bin/env python3
# Tools/CheckElfAlignment.py
"""CheckElfAlignment.py - checks that the 64-bit native libraries of an Android build are aligned for 16 KB memory pages.

WHY
    Android 15 devices can run with 16 KB pages, and an app that targets Android 15 or later is refused or crashes on one when a
    library's PT_LOAD segments are aligned to 4 KB. The native build must link with a segment alignment of at least 16384 bytes
    (NDK r28 does it by default; older NDKs need -Wl,-z,max-page-size=16384). Only the 64-bit ABIs (arm64-v8a, x86_64) matter:
    32-bit libraries are exempt.

WHAT IT CHECKS
    Every PT_LOAD program header of every 64-bit little-endian ELF shared library has p_align >= 16384.
    In an APK, a library stored without compression also starts at a multiple of 16384 bytes in the file: the system maps it
    straight from the APK, so a 4 KB-aligned zip entry cannot be mapped on a 16 KB device even when the ELF segments are aligned.

USAGE (exit code 0 = all aligned, 1 = at least one library is not, 2 = bad arguments or nothing to check)
    python -I Tools/CheckElfAlignment.py app-debug.apk          # the lib/arm64-v8a and lib/x86_64 entries of an APK
    python -I Tools/CheckElfAlignment.py build/android-host     # every .so below a folder, ABI taken from the path when it names one
    python -I Tools/CheckElfAlignment.py libmain.so libSDL3.so  # single files
    python -I Tools/CheckElfAlignment.py --selftest             # builds small ELF files in memory; starts nothing

Tools/Android.py runs it on the APK it has built and prints a warning, not an error, when it finds a problem.
"""

import argparse
import struct
import sys
import tempfile
import zipfile
from pathlib import Path

REQUIRED_ALIGNMENT = 16384  # bytes: the page size the library must be aligned for
ELF_MAGIC = b"\x7fELF"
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
ZIP_LOCAL_HEADER_SIZE = 30  # bytes before the entry's name in a zip local file header
ZIP_LOCAL_NAME_LENGTH_FIELD = 26  # file name length, 2 bytes, in the local header
ZIP_LOCAL_EXTRA_LENGTH_FIELD = 28  # extra field length, 2 bytes, in the local header
ZIP_LOCAL_SIGNATURE = b"PK\x03\x04"
EXIT_OK = 0
EXIT_UNALIGNED = 1
EXIT_USAGE = 2


def load_segment_alignments(data):
    """The p_align of every PT_LOAD segment of a 64-bit little-endian ELF image, or None when `data` is not one."""
    if len(data) < ELF64_HEADER_SIZE or data[:4] != ELF_MAGIC:
        return None
    if data[4] != ELF_CLASS_64 or data[5] != ELF_DATA_LITTLE_ENDIAN:
        return None
    table_offset = struct.unpack_from("<Q", data, PROGRAM_HEADER_OFFSET_FIELD)[0]
    entry_size = struct.unpack_from("<H", data, PROGRAM_HEADER_SIZE_FIELD)[0]
    entry_count = struct.unpack_from("<H", data, PROGRAM_HEADER_COUNT_FIELD)[0]
    if entry_size < ELF64_PROGRAM_HEADER_SIZE:
        return None
    alignments = []
    for index in range(entry_count):
        start = table_offset + index * entry_size
        if start + ELF64_PROGRAM_HEADER_SIZE > len(data):
            return None
        if struct.unpack_from("<I", data, start + SEGMENT_TYPE_FIELD)[0] == PT_LOAD:
            alignments.append(struct.unpack_from("<Q", data, start + SEGMENT_ALIGN_FIELD)[0])
    return alignments


def problem_of(name, data):
    """A one-line problem for the library `name` holding `data`, "" when it is fine or not a 64-bit ELF."""
    alignments = load_segment_alignments(data)
    if alignments is None:
        return ""
    too_small = sorted(set(a for a in alignments if a < REQUIRED_ALIGNMENT))
    if not too_small:
        return ""
    return f"{name}: PT_LOAD alignment {', '.join(str(a) for a in too_small)} is below {REQUIRED_ALIGNMENT}"


def is_checked_abi(path_text):
    """True for a library whose path names a 64-bit ABI, or names none (a loose file is always checked)."""
    parts = path_text.replace("\\", "/").split("/")
    named = [part for part in parts if part in CHECKED_ABIS or part in ("armeabi-v7a", "x86")]
    return not named or any(part in CHECKED_ABIS for part in named)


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


def check_paths(paths):
    """(problems, number of libraries read) for APKs, folders and loose files."""
    problems = []
    count = 0
    loose = []
    for path in paths:
        if path.suffix.lower() == ".apk":
            found, read = check_apk(path)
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


def selftest():
    failures = []

    def expect(label, found, wanted):
        if found != wanted:
            failures.append(f"{label}: {found!r}, expected {wanted!r}")

    expect("aligned", problem_of("a.so", make_elf([16384, 65536])), "")
    expect("4 KB", problem_of("b.so", make_elf([4096, 16384])), "b.so: PT_LOAD alignment 4096 is below 16384")
    expect("not ELF", problem_of("c.so", b"hello world" * 10), "")
    expect("32-bit ELF is exempt", problem_of("d.so", make_elf([4096], is_64_bit=False)), "")
    expect("truncated table", load_segment_alignments(make_elf([4096, 4096])[:-10]), None)
    expect("is_checked_abi arm64", is_checked_abi("lib/arm64-v8a/libmain.so"), True)
    expect("is_checked_abi armeabi", is_checked_abi("lib/armeabi-v7a/libmain.so"), False)
    expect("is_checked_abi loose", is_checked_abi("libmain.so"), True)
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
        (root / "x86_64").mkdir()
        (root / "x86_64" / "libok.so").write_bytes(make_elf([65536]))
        problems, count = check_paths([root / "x86_64"])
        expect("folder", (problems, count), ([], 1))
    for failure in failures:
        print(f"selftest failed: {failure}")
    print("CheckElfAlignment selftest: " + ("FAIL" if failures else "OK"))
    return EXIT_UNALIGNED if failures else EXIT_OK


def main():
    parser = argparse.ArgumentParser(description="Check 16 KB page alignment of 64-bit Android native libraries.")
    parser.add_argument("paths", nargs="*", type=Path, help="APK files, folders or .so files")
    parser.add_argument("--selftest", action="store_true", help="check this script's own judgements")
    arguments = parser.parse_args()
    if arguments.selftest:
        return selftest()
    if not arguments.paths:
        parser.error("name an APK, a folder or a .so file, or use --selftest")
    missing = [path for path in arguments.paths if not path.exists()]
    if missing:
        print("not found: " + ", ".join(str(path) for path in missing), file=sys.stderr)
        return EXIT_USAGE
    problems, count = check_paths(arguments.paths)
    if count == 0:
        print("no 64-bit native library found to check", file=sys.stderr)
        return EXIT_USAGE
    for problem in problems:
        print(problem)
    print(f"checked {count} libraries: {'all aligned to 16 KB' if not problems else f'{len(problems)} not aligned'}")
    return EXIT_UNALIGNED if problems else EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
