# zig stub libraries

`mincore.lib`, `libmincore.a` and `libmincore.dll.a` are empty `ar` archives made for this repository; they contain no code from any other project.
Each is 72 bytes: the archive signature `!<arch>\n` followed by one empty symbol-table member (name `/`, size 0).

## Why they exist

SDL3 (main) asks the linker for the Windows import library `mincore`.
Zig's bundled MinGW does not ship it, and every function SDL calls from it also resolves from `kernel32`, so an empty library of that name is enough to link.
[../zig.cmake](../zig.cmake) puts this folder on the library path (`-L`) for the zig toolchain only; no other toolchain reads it.

## Regenerate

From this folder, this produces the same bytes (the six header fields are the archive member header: name, date, user, group, mode, size):

```
python -I -c "
f = lambda s, n: s.ljust(n).encode()
d = b'!<arch>\n' + f('/', 16) + f('0', 12) + f('0', 6) + f('0', 6) + f('0', 8) + f('4', 10) + b'`\n' + bytes(4)
[open(n, 'wb').write(d) for n in ('mincore.lib', 'libmincore.a', 'libmincore.dll.a')]"
```

Check the result with `zig build-exe` on a program that links SDL3 for `x86_64-windows-gnu`.

Added in commit 1a0ce982 ("Fix feat/port-proof builds on zig and OpenHarmony: a stub for SDL main's mincore import library ...").
