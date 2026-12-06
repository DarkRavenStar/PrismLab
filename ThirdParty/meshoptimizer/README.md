# meshoptimizer

| Item | Value |
|---|---|
| What | Mesh optimisation: vertex cache and fetch order, simplification (LOD), meshlets, quantisation, glTF mesh compression codecs |
| Source | https://github.com/zeux/meshoptimizer, version 1.2 (`MESHOPTIMIZER_VERSION 1020`), commit `9d9890c73011d75920af614485296d1e03e95448` |
| Copied from | the folder the Godot engine vendors (`thirdparty/meshoptimizer`: all files of upstream `src/`), unchanged |
| Licence | MIT, [LICENSE.md](LICENSE.md) |
| Size | 22 files, 591,367 bytes |
| SHA-256 `meshoptimizer.h` | `21a72040a75bacf6ddefb7e74f1cf566af1e68ea5e4dc0db598278f4681e0b87` |
| SHA-256 `LICENSE.md` | `f03037ca7bad1e3eb7f4a63fa6084a8baabd5ba30d3c239a9a7f35705d873e26` |

Built as the static library `prismlab_meshoptimizer` (Source/Render/thirdparty.cmake, no warning flags: third-party code) and linked privately into `prismlab_render_import`.
Used through [Source/Render/MeshOptimize.h](../../Source/Render/MeshOptimize.h), and by [Source/Render/Tangents.cpp](../../Source/Render/Tangents.cpp) to merge identical vertices (vertex remap).
The library has no per-call allocator and starts no threads, see that header for how the wrapper keeps to the engine rules.
