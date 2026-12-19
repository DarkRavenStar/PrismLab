# zig stub libraries

This page is for anyone who wonders why three 72-byte files sit in `Cmake/Toolchain/ZigStubLibs`, or who has to regenerate them.
In short: they are empty import libraries named `mincore`, so SDL3 links with the zig toolchain; only [zig.cmake](../../Cmake/Toolchain/zig.cmake) uses them.

`mincore.lib`, `libmincore.a` and `libmincore.dll.a` (in [Cmake/Toolchain/ZigStubLibs](../../Cmake/Toolchain/ZigStubLibs)) are empty `ar` archives made for this repository; they contain no code from any other project.
Each is 72 bytes: the archive signature `!<arch>\n` followed by one empty symbol-table member (name `/`, size 4: a symbol count of 0).

## Why they exist

SDL3 (main) asks the linker for the Windows import library `mincore`.
Zig's bundled MinGW does not ship it, and every function SDL calls from it also resolves from `kernel32`, so an empty library of that name is enough to link.
[Cmake/Toolchain/zig.cmake](../../Cmake/Toolchain/zig.cmake) puts this folder on the library path (`-L`) for the zig toolchain only; no other toolchain reads it.

## Regenerate

From `Cmake/Toolchain/ZigStubLibs`, this produces the same bytes.
The six header fields are the archive member header: name, date, user, group, mode, size.

```
python -I -c "
f = lambda s, n: s.ljust(n).encode()
d = b'!<arch>\n' + f('/', 16) + f('0', 12) + f('0', 6) + f('0', 6) + f('0', 8) + f('4', 10) + b'\x60\n' + bytes(4)
[open(n, 'wb').write(d) for n in ('mincore.lib', 'libmincore.a', 'libmincore.dll.a')]"
```

Check the result with `zig build-exe` on a program that links SDL3 for `x86_64-windows-gnu`.
