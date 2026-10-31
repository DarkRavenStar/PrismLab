# source/render (`render::`)

The renderer: stage R0 (SDL GPU device, material preview, golden test) and stage R1 (DOD tables, CPU culling, sort keys, draw stream, stats, the entity store comparison).
Numbers: [BENCHMARKS.md](BENCHMARKS.md).

## Layout

| Target | Files | Needs |
|---|---|---|
| `prismlab::render_core` | [vecmath.h](vecmath.h), [mesh.h](mesh.h), [scene.h](scene.h), [cull.h](cull.h), [stress.h](stress.h), [instances_entities.h](instances_entities.h) | no SDL, no GPU: builds and tests with every compiler |
| `prismlab::render_gpu` | [device.h](device.h), [renderer.h](renderer.h), [preview.h](preview.h), [shaders/forward.hlsl](shaders/forward.hlsl) | SDL3 (apps build) |
| `prismlab::render_ui` | [ui/stats_panel.h](ui/stats_panel.h) | ImGui |
| `prismlab_render` | [tools/render_tool.cpp](tools/render_tool.cpp) | the command-line tool |

## DOD and entity store side by side

The same job (cull instances, then build the draw stream) exists twice, to read together:
[scene.cpp](scene.cpp) and [cull.cpp](cull.cpp) are the table version, [instances_entities.cpp](instances_entities.cpp) the `engine/entities` version.
The header comment of [instances_entities.h](instances_entities.h) lists the differences in one table; sort and stream are shared.

## Use it

Material preview from the editor (no window needed, the editor uploads the pixels into its own texture):

```cpp
render::Device device;
render::CreateDevice(device, {});                       // SDL GPU: Direct3D 12 or Vulkan, nullptr = SDL's choice
render::ShaderBlobs blobs;
render::LoadShaderBlobs("<exe folder>/shaders", blobs);  // written by tools/compile_shaders.py next to the executable
render::MaterialPreview preview;
render::CreateMaterialPreview(preview, device, blobs, 256);
render::SetPreviewShape(preview, render::MeshShape::SPHERE);
render::SetPreviewMaterial(preview, { .m_BaseColor = { 0.8f, 0.3f, 0.2f }, .m_Metallic = 0.0f, .m_Roughness = 0.4f });
std::vector<u8> rgba;                                    // 256 x 256 x 4, top row first
render::RenderPreview(preview, rgba);
```

Your own scene: fill a `MeshTable`, `MaterialTable` and `InstanceTable` (`AddMesh`, `AddMaterial`, `AddInstance`), make a `CullView` (`MakeCullView(viewProj, cameraPosition, farDistance, pass)`) and call `RenderScene` with a `Renderer`.
Only dirty rows of the instance table go to the GPU (`SetTransform` marks them).
Host-free use (tests, tools): `PrepareDrawStream` gives the `DrawStream`, `ExecuteDrawStream(stream, sink)` decodes it into `SetPipeline / SetMesh / Draw` calls.

Command line (no window, no input; Windows needs the Vulkan SDK for DXC when the shaders are built):

```
prismlab_render --caps [--backend direct3d12|vulkan]
prismlab_render --preview out.png --shape sphere|plane|cube|torus|cylinder --size 256 --color 0.8,0.3,0.2 --metallic 0 --roughness 0.4
prismlab_render --golden-check source/render/tests/golden/preview_sphere.png --backend vulkan      # exit 77 = skipped
prismlab_render --scene stress --bench --instances 100000 --frames 200                             # CPU, DOD against entity store
prismlab_render --scene stress --instances 10000 --frames 60 --animate 1 --screenshot out.png      # GPU
```

## Shaders

[tools/compile_shaders.py](../../tools/compile_shaders.py) compiles every `shaders/*.hlsl` with DXC into `.dxil` and `.spv` (Vulkan 1.1 target) beside the executable.
It finds DXC in the Vulkan SDK first (only that build emits SPIR-V), signs DXIL with `dxil.dll` from the Windows SDK, and prints SKIP, exit 0, when DXC is missing, so a machine without the SDK still builds and the GPU tests report SKIP.
Entry points are declared in the HLSL header as `// shader: VSMain vs`.
Until `source/material` generates HLSL, `forward.hlsl` is the fixed shader.

## Tests

| Test | What it proves | Where |
|---|---|---|
| `prismlab_render_tests` (15) | meshes well formed and wound outwards, frustum, cull equals brute force, radix sort stable, stream grouping and delta encoding, dirty ranges, handle checks, entity store equals DOD at 0 and 8 workers, entity store identical at 0, 3, 8, 27 workers, Hidden tag | host-free, every compiler |
| `prismlab_render_ui_tests` | the stats panel draws a headless ImGui frame | apps build |
| `prismlab_render_golden_direct3d12`, `_vulkan` | the preview image matches the stored PNG within tolerance | needs a GPU and compiled shaders, else SKIP (exit 77) |
| `prismlab_render_stress_bench` | the stress path runs end to end | any machine |

Manual test: run `prismlab_render --preview out.png` on each backend and look at the image; a lit orange sphere on a dark background is right.
To refresh the golden after an intended shading change: `prismlab_render --golden-check <golden.png> --backend direct3d12 --write`, look at it, commit it.

## Limits (stage R1)

One pipeline, one pass, opaque only; materials are a colour, metallic and roughness (the HLSL backend of `source/material` comes later); no textures; one frame in flight (the device waits for the GPU each frame); no frame graph (R2); no GPU-driven culling (R3).
Android: `render_core` and `render_gpu` compile, the tool and shaders are not built there (Vulkan 1.1 path not exercised yet).
