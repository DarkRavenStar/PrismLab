# MikkTSpace

| Item | Value |
|---|---|
| What | The tangent space algorithm of Morten S. Mikkelsen that glTF names for normal maps without tangents |
| Source | https://github.com/mmikk/MikkTSpace (the reference implementation, 2011), commit `3e895b49d05ea07e4c2133156cfa94369e19e409` of 2020-03-25 |
| Copied from | the reference files `mikktspace.c` and `mikktspace.h`; `mikktspace.h` is unchanged, `mikktspace.c` has one local change (below); SHA-256 below is of our copy |
| Licence | zlib licence, in the header of both files (the notice must stay) |
| Size | `mikktspace.c` 59,348 bytes, `mikktspace.h` 8,354 bytes |
| SHA-256 `mikktspace.c` | `324d9a95cf0cbd954c71200b52f24d7f3d0f62a94a018b179c9f7215504e00d3` |
| SHA-256 `mikktspace.h` | `228340b4a2954be8830f11c4ba7a2d1288290eb8bf33e0a7d1da996c4bb0ad37` |

Local change: in the two sorts of `mikktspace.c` (`QuickSort` and `QuickSortEdges`) the rotate of the random seed reads
`uSeed>>((32-t)&31)`, where upstream has `uSeed>>(32-t)`. For `t` = 0 upstream shifts a 32-bit value by 32, which is undefined; every
other `t` is unchanged, and for `t` = 0 the result is the seed in both forms (`uSeed<<0` is the seed, `uSeed>>0` is the seed), so the
tangents do not change. The upstream SHA-256 of `mikktspace.c` is `31effb49d61f6e338c8afe3e7a325cef46fa9e8f357f54ee9229ed0fa955c621`.

Built as the static C library `prismlab_mikktspace` (Source/Render/ThirdParty.cmake, no warning flags: third-party code) and linked privately into `prismlab_render_import`.
Used through [Source/Render/Tangents.h](../../Source/Render/Tangents.h) only.
The library keeps no global state, so primitives can be processed in parallel; it uses `malloc` / `free` for scratch arrays inside one call and has no allocator hook (nothing it allocates outlives the call).
