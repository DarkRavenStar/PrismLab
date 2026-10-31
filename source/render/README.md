# source/render (`render::`)

The renderer: stage R0 (SDL GPU device, material preview, golden test) and stage R1 (DOD tables, CPU culling, sort keys, draw stream, stats, the entity store comparison).
Numbers: [BENCHMARKS.md](BENCHMARKS.md).

## Layout

| Target | Files | Needs |
|---|---|---|
| `prismlab::render_core` | [vecmath.h](vecmath.h), [mesh.h](mesh.h), [scene.h](scene.h), [cull.h](cull.h), [stress.h](stress.h), [instances_entities.h](instances_entities.h) | no SDL, no GPU: builds and tests with every compiler |
| `prismlab::render_gpu` | [device.h](device.h), [renderer.h](renderer.h), [preview.h](preview.h), [material_pass.h](material_pass.h), [shaders/forward.hlsl](shaders/forward.hlsl) | SDL3, `prismlab::material` (apps build) |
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

## Compiled materials ([material_pass.h](material_pass.h))

A material graph becomes pixels in four steps: `material::Lower` + `Optimize` give the IR, `EmitHlsl` gives the material text, [material_pass.cpp](material_pass.cpp) adds the renderer's wrapper (vertex shader, lighting, a surface-dump entry), and `material::ShaderService` compiles it with DXC (asynchronous, cached, last known good kept) into DXIL (Direct3D 12, signed) or SPIR-V (Vulkan 1.1).

```cpp
material::ShaderService* service = material::ShaderServiceCreate({});
render::MaterialProgram program;
render::SubmitMaterial(program, device, *service, materialId, ir, /*withDump*/ false);   // returns at once
while (render::PollMaterial(program) == render::ProgramState::COMPILING) { /* the preview keeps its last good pipeline */ }
render::SetPreviewProgram(preview, &program);                                           // the sphere now shows the graph
render::SetMaterialParam(program, slot, { 0.5f });                                      // value edit: no recompile
```

Bindings (checked on SDL 3.4.10, Direct3D 12 and Vulkan): fragment uniform slot 0 = `cbuffer MaterialParams : register(b0, space3)`, slot 1 = the renderer's frame constants (`b1, space3`), vertex uniform slot 0 = frame constants, vertex storage slot 0 = instance records.
Texture slots: four `Texture2D` + `SamplerState` pairs in fragment set 2 (`t0..t3`, `s0..s3`, `space2`, combined image samplers in SPIR-V), `prism_texture(slot, uv)` is declared ahead of the generated text, empty slots read a 1 x 1 white texture, textures are RGBA8 with a linear / repeat sampler (`CreateTexture`, `UploadToTexture`, `SetMaterialTexture`).
`ImageTexture` samples these slots since 5244593 (Op::TEXTURE, slot fixed at compile time, CPU `material::SampleTexture`); the golden test binds a 4 x 4 image to slot 0 and compares the interpreter with the GPU (tolerance 6e-3 absolute for texture fixtures: the GPU filters with fixed-point weights). `CheckerTexture` is the old procedural node.

### Editor feed ([editor_preview.h](editor_preview.h))

`render::EditorPreview` is everything the editor's Viewport panel needs: its own device, the shader service, the preview scene, the compiled program and the `SDL_Texture` the ImGui SDL_Renderer backend draws.
Once per frame the editor passes what `editor::MaterialResult` publishes (version, HLSL, parameter block):

```cpp
static render::EditorPreview preview;   // creates itself on first use; no GPU or no DXC means nullptr and the placeholder stays
const editor::MaterialResult* m = workspace.m_Doc->Material();
if (m && m->m_Version != 0)
{
    SDL_Texture* t = render::UpdateEditorPreview(preview, renderer, { .m_Version = m->m_Version, .m_Hlsl = &m->m_Hlsl, .m_Params = &m->m_Params });
    slot.m_Texture = reinterpret_cast<u64>(t);
    slot.m_Width = slot.m_Height = render::EDITOR_PREVIEW_SIZE;
}
// at exit: render::DestroyEditorPreview(preview);
```

A new version recompiles in the background while the old pipeline keeps drawing (and keeps its own parameter layout); the same version with other values rewrites the parameter block only; a broken text fails and the last good picture stays; nothing is rendered when nothing changed.
`SyncMaterial` ([material_pass.h](material_pass.h)) is the same logic without the texture, for other hosts.
The editor does not call it yet (editor-ui owns `source/editor`).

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
| `prismlab_render_material_golden_direct3d12`, `_vulkan` | per fixture (orange metal, checker + Fresnel, the full node set; parameters and baked), the generated HLSL on the GPU equals the CPU interpreter (`material::Interpret`) at 1024 points, all 13 surface fields; a parameter edit without recompile follows; a negative control proves the comparison can fail; the lit preview draws; texture slot 0 returns the CPU bilinear sample; the editor feed (`SyncMaterial`: recompile on a new version, values only without a compile, a broken text keeps the last good pipeline) and `EditorPreview` (one texture, renders only on change) | needs metagen (host builds), DXC, a GPU, else SKIP (77) |
| `prismlab_render_stress_bench` | the stress path runs end to end | any machine |

Manual test: run `prismlab_render --preview out.png` on each backend and look at the image; a lit orange sphere on a dark background is right.
To refresh the golden after an intended shading change: `prismlab_render --golden-check <golden.png> --backend direct3d12 --write`, look at it, commit it.

## Limits (stage R1)

One pipeline, one pass, opaque only; materials are a colour, metallic and roughness (the HLSL backend of `source/material` comes later); no textures; one frame in flight (the device waits for the GPU each frame); no frame graph (R2); no GPU-driven culling (R3).
Android: `render_core` and `render_gpu` compile, the tool and shaders are not built there (Vulkan 1.1 path not exercised yet).
