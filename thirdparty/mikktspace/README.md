# MikkTSpace

| Item | Value |
|---|---|
| What | The tangent space algorithm of Morten S. Mikkelsen that glTF names for normal maps without tangents |
| Source | https://github.com/mmikk/MikkTSpace (the reference implementation, 2011) |
| Copied from | `external/mikktspace` of NVIDIA Falcor on this PC; byte-identical to the copies in WickedEngine and EquilibriumEngine, unchanged |
| Licence | zlib licence, in the header of both files (the notice must stay) |
| Size | `mikktspace.c` 59,338 bytes, `mikktspace.h` 8,354 bytes |
| SHA-256 `mikktspace.c` | `31effb49d61f6e338c8afe3e7a325cef46fa9e8f357f54ee9229ed0fa955c621` |
| SHA-256 `mikktspace.h` | `228340b4a2954be8830f11c4ba7a2d1288290eb8bf33e0a7d1da996c4bb0ad37` |

Built as the static C library `prismlab_mikktspace` (source/render/CMakeLists.txt, no warning flags: third-party code) and linked privately into `prismlab_render_core`.
Used through [source/render/Tangents.h](../../source/render/Tangents.h) only.
The library keeps no global state, so primitives can be processed in parallel; it uses `malloc` / `free` for scratch arrays inside one call and has no allocator hook (nothing it allocates outlives the call).
