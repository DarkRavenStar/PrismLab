# source/render (`render::`)

The renderer: stage R0 (SDL GPU device, material preview, golden test) and stage R1 (DOD tables, CPU culling, sort keys, draw stream, stats, the entity store comparison).
Numbers: [BENCHMARKS.md](BENCHMARKS.md).

## Layout

| Target | Files | Needs |
|---|---|---|
| `prismlab::render_core` | [vecmath.h](vecmath.h), [mesh.h](mesh.h), [scene.h](scene.h), [cull.h](cull.h), [stress.h](stress.h), [instances_entities.h](instances_entities.h), [framegraph/framegraph.h](framegraph/framegraph.h) | no SDL, no GPU: builds and tests with every compiler |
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

## Frame graph ([framegraph/framegraph.h](framegraph/framegraph.h), stage R2)

A typed frame graph (declare, compile, execute; declaration order is the timeline), generic and with what tile GPUs need.
Passes declare what they touch: colour and depth attachments (a clear value, or "load what is there"), sampled reads, a readback, transient textures they create.
`FgCompile` then:

- culls passes that do not contribute to an output or a side effect (and the producers only they needed);
- validates read-before-write and feedback loops (errors with the pass and texture names; a graph with errors is not executed);
- merges adjacent passes with the same attachments into one render pass when the later one loads what the earlier drew (the mobile rule);
- derives each attachment's load op (`LOAD` / `CLEAR` / `DONT_CARE`) and store op (`STORE` only when the result is read later or leaves the graph), so a transient nobody reads again never leaves tile memory;
- assigns transient textures to pool slots by lifetime: equal format and size with disjoint lifetimes share one slot (pool reuse; true placed-resource aliasing is R4); the pool persists across frames and releases slots idle for 8 frames (`FgTrimPool`).

`FgStats` records passes, culled, merged, render passes, copies, attachment bytes (loads plus stores), transient and pool bytes.
`FgBuildDebugView(graph)` returns plain data (passes with culled / merged flags, resources with lifetimes and which transients share a slot, render passes with each attachment's ops and bytes) for the editor to draw; `FgDescribe(graph)` prints the same as text (`prismlab_render --preview out.png --frame-graph`).
[framegraph/framegraph_gpu.h](framegraph/framegraph_gpu.h) executes a compiled graph on the Device: pool slots become GPU textures, each compiled render pass is one SDL render pass with the planned ops, the merged passes record their draws in it.
The renderer builds its frame this way: `Forward` (imported colour target, transient depth) plus `Readback` when the pixels are wanted; the preview is exactly one render pass whose only attachment traffic is storing the colour (`prismlab_render --golden-check` asserts it: 1 pass, width x height x 4 bytes).
Not in the graph yet: buffer uploads (they stay explicit copy passes before the frame), the material surface-dump pass, compute passes (R3).

## GPU-driven tier ([gpu_cull.h](gpu_cull.h), [shaders/cull.hlsl](shaders/cull.hlsl), stage R3)

Four compute kernels cull the instance table on the GPU (a sphere against six planes, the same test as `CullInstances`), count the visible instances per mesh, prefix-sum the counts into one indexed indirect draw per mesh slot, and scatter the visible rows into that layout.
The forward pass then issues all draws with one `SDL_DrawGPUIndexedPrimitivesIndirect`; the CPU never sees the visible set (only a few hundred bytes of counters come back for the statistics).
It is a capability tier, the CPU path (R1) is the default:

```cpp
render::EnableGpuCulling(renderer, shaderDir);               // creates the compute pipelines; false = not available
renderer.m_CullMode = render::CullMode::AUTO;                // CPU (default), GPU, or AUTO: GPU from 30000 instances, only when the probe recommends it
const render::GpuDrivenProbe probe = render::ProbeGpuDriven(device, shaderDir);   // supported / recommended / reason
```

`prismlab_render --scene stress --cull cpu|gpu|auto` runs either path; `prismlab_render_gpu_cull_test` checks that the GPU visible set equals the CPU one.
What SDL GPU can and cannot express, the numbers at 10k to 1M instances and the verdict are in [BENCHMARKS.md](BENCHMARKS.md).
Mobile platforms are never recommended by the probe (not measured on a device).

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

### What `[[vk::binding(0, 2)]]` is for, and whether we need it

Example, from [cull.hlsl](shaders/cull.hlsl): `[[vk::binding(0, 2)]] ConstantBuffer<CullParams> g_Params : register(b0, space2);`.
The `register(b0, space2)` part is the Direct3D 12 address: register 0 of class b (constant buffer) in register space 2.
The `[[vk::binding(0, 2)]]` part is the Vulkan address: binding 0 of descriptor set 2.
Only DXC reads the attribute, and only when it writes SPIR-V; for DXIL it is ignored.

SDL GPU fixes the Vulkan descriptor set layout, so the shader must put every resource in the set and binding SDL will bind it to:

| Stage | Set 0 | Set 1 | Set 2 | Set 3 |
|---|---|---|---|---|
| Vertex | sampled textures, then storage textures, then storage buffers | uniform buffers | | |
| Fragment | | | sampled textures, then storage textures, then storage buffers | uniform buffers |
| Compute | sampled textures, read-only storage textures, read-only storage buffers | read-write storage textures, read-write storage buffers | uniform buffers | |

(SDL documentation, `SDL_CreateGPUShader` and `SDL_CreateGPUComputePipeline`; bindings inside a set count up in the order of the row.)

What DXC does without the attribute: for `-spirv` it maps the register space to the descriptor set and the register number to the binding, so `register(b0, space2)` becomes set 2, binding 0 by itself.
The collision case is two register classes sharing one space and number (for example `t0` and `u0` in `space0`, or `b0` and `t0`), because SPIR-V has one binding number per set; DXC's `-fvk-b-shift`, `-fvk-t-shift`, `-fvk-s-shift`, `-fvk-u-shift` options add a per-class offset to the binding to separate them.
Our shaders avoid the collision by choosing the spaces SDL uses for HLSL (the SDL documentation's own convention), so the numbers are already right.

Checked: I compiled `CSCount` and `CSScatter` of `cull.hlsl` and `VSMain` and `PSMain` of `forward.hlsl` with and without the `[[vk::binding]]` attributes using the same DXC options, and the SPIR-V is byte-identical in all four.
So in our shaders the binding attributes are redundant; they only document the mapping.
They would be needed only where the same space holds two classes with the same number, or where SDL's order differs from the register numbers; no shader of ours has that case (not checked for the generated material wrapper in `material_pass.cpp`, which also uses `[[vk::combinedImageSampler]]`; that attribute is a different one and is needed to merge a texture and its sampler into one SPIR-V combined image sampler).

Do we need a different route for Android Vulkan?
No: SDL GPU takes SPIR-V on Vulkan, and the Android driver reads the same blob as a desktop driver; HLSL to GLSL would add a step and a format SDL GPU does not accept.
The Vulkan 1.1 target (`-fspv-target-env=vulkan1.1`) is what Android devices of the last years expose.
What a different tool would change:

| Tool | Changes | Cost |
|---|---|---|
| DXC alone (today) | Nothing: HLSL to DXIL and SPIR-V, no Metal | Already working; Apple needs another route |
| SDL_shadercross | Same DXC and SPIRV-Cross inside one library and tool: HLSL to SPIR-V, DXIL and MSL, SPIR-V to the others, reflection of binding counts for the pipeline create info | A dependency to build and pin; it follows SDL's set convention, so the binding attributes are not needed there either |
| Slang | One language that targets SPIR-V, DXIL, MSL and GLSL, with its own binding rules (parameter blocks, `-fvk-*` style shifts); can read HLSL | A larger dependency and a language to learn; the material compiler already emits HLSL text, so it would be a second backend, not a replacement |

Unverified: the exact option names Slang uses for binding shifts, and whether SDL_shadercross needs any attribute for storage buffers at all; neither tool was run.
Recommendation: keep DXC for SPIR-V and DXIL now (it works on both desktop backends, SDL's convention is the register-space convention, and the measured SPIR-V is identical without attributes).
Plan SDL_shadercross when an Apple (Metal) target starts, because it produces MSL from the same HLSL and reports resource counts.
Do not adopt Slang unless the material compiler needs generics or automatic differentiation.
The attribute can be dropped from `cull.hlsl` when the shaders are formatted; it is harmless.

## glTF import and test assets ([gltf_import.h](gltf_import.h), [model.h](model.h))

`ImportGltfFile` / `ImportGltfMemory` turn a `.gltf` or `.glb` into a host-free `ModelAsset` (primitives, metallic-roughness materials, decoded images, flattened instances) with cgltf and stb_image (vendored: [thirdparty/cgltf](../../thirdparty/cgltf/README.md), [thirdparty/stb](../../thirdparty/stb/README.md)).
What is not imported is listed in the header and reported as warnings.

Real models are never committed.
`PRISMLAB_GLTF_SAMPLES` names the `Models` folder of a local clone of Khronos glTF-Sample-Assets; without it the sample test prints a note and passes.
The models the tests use and their licences, from each model's own README (checked 2026-11-02):

| Model | Licence |
|---|---|
| Box, MetalRoughSpheres | CC BY 4.0 (Cesium; Analytical Graphics) |
| BoxTextured | CC BY 4.0 with trademark limitations (Cesium) |
| Avocado, BoomBox, WaterBottle, FlightHelmet | CC0 1.0 |
| DamagedHelmet | excluded: the README credits an earlier version under CC BY-NC 4.0 |

## PBR model viewer ([model_viewer.h](model_viewer.h), [ibl.h](ibl.h), [shaders/pbr.hlsl](shaders/pbr.hlsl), stage R5)

A `ModelAsset` (glTF or the built-in material grid) drawn with metallic-roughness PBR and image based lighting, orbit camera, offscreen.
`ibl.h` builds the lighting on the CPU (deterministic, so D3D12 and Vulkan get the same bytes): 9 spherical-harmonics coefficients for diffuse, a GGX-prefiltered specular cube (one roughness per mip, importance sampling) and the split-sum BRDF table.
The environment is the procedural sky or an equirectangular Radiance `.hdr` image; OpenEXR files load through tinyexr ([thirdparty/tinyexr](../../thirdparty/tinyexr/README.md), `DecodeExrImage`), but only the compressions tinyexr knows (none, RLE, ZIP, PIZ): the Blender studio lights are DWAB-compressed (compression 9) and fail with "Unknown compression type"; the ZIP/PIZ path is untested because no such file was at hand. A real environment that works today: a Radiance `.hdr` (checked with a 1k Poly Haven beach image).
`pbr.hlsl` reads base colour, metal-rough, normal, occlusion and emissive textures (sRGB formats for the colour ones, mip chains made on the CPU), builds the tangent frame from screen-space derivatives, and ends with exposure, a filmic curve and display gamma.
Not done: alpha blending (BLEND materials draw opaque), KHR_texture_transform, KHR extensions beyond the core material, skins and animation, shadows, direct lights (the sky's sun is part of the image based lighting).

```
prismlab_render --viewer grid|model.glb [--env sky|file.hdr] [--yaw R] [--pitch R] [--size 512x512] --screenshot out.png
prismlab_render --viewer-golden tests/golden/viewer_material_grid.png [--write] [--backend direct3d12|vulkan]
```

The golden is a 7 x 5 grid of spheres (roughness along the columns, metallic down the rows) in the procedural sky; CTest `prismlab_render_viewer_golden_<backend>` checks both backends against one stored image (they agree to the pixel on this machine).
Screenshots of real models: [WaterBottle](../../docs/screenshots/render_viewer_waterbottle.png), [FlightHelmet](../../docs/screenshots/render_viewer_flighthelmet.png), the grid [render_viewer_material_grid.png](../../docs/screenshots/render_viewer_material_grid.png).
Material graph in the viewer: `ViewerSetGraphMaterial(viewer, service, key, materialHlsl, params)` compiles the generated surface (`material::EmitHlsl`) together with [shaders/pbr_lighting.hlsli](shaders/pbr_lighting.hlsli) into one pixel shader (`PSGraph`) on the shader service's threads; `ViewerUseGraphMaterial` switches the draw to it, `ViewerSetGraphParam` edits values without a recompile, `ViewerSetGraphTexture` fills the `prism_texture` slots.
The graph's base colour, metalness, roughness, index of refraction (as the dielectric reflectance), emission and normal go through the same `ShadePbr` as glTF materials, so graph and glTF look the same under one environment.
`compile_shaders.py` copies the `.hlsli` next to the blobs because the pixel shader text is assembled at run time. Test: `RunViewerGraph` in `prismlab_render_material_test` (both backends).
GPU details: `TextureKind::CUBE`, mip levels and sampled-only textures in `device.h`; `UploadToTextureLevel` uploads one face of one mip.

## Model showcase ([showcase.h](showcase.h), stage R6)

`prismlab_render --scene stress --models a.glb,b.glb,grid --instances 20000 --cull gpu --screenshot out.png` fills the stress lattice with copies of real models (each normalised to about one unit, tinted in 8 material variants) and draws them through the same CPU or GPU-driven path as the primitives.
[docs/screenshots/render_showcase_models_20000.png](../../docs/screenshots/render_showcase_models_20000.png): 20,000 copies of WaterBottle, Avocado and BoomBox, 19.4 million triangles submitted, GPU culling, frame wall time 3.4 ms (Direct3D 12, RTX 4070, Debug build of the tool; measured once, not a benchmark table).
Material parameters are per instance in both paths (material id in the instance record, factors in a storage buffer): `gpu_cull_test` renders a 20,000-instance scene with 32 variants through the CPU path and the GPU path and the two pictures are identical (mean difference 0.000) on both backends.
Textures per instance are the limit: SDL GPU has no bindless tables, so the tables carry colour, metallic and roughness only; a texture array indexed by material is the next step if it is wanted (the viewer draws textured models, one draw per instance).

## GPU particles ([particles.h](particles.h), [shaders/particles.hlsl](shaders/particles.hlsl), stage R7)

A pool of particles simulated by three compute kernels (reset, simulate plus compaction of the live ones, indirect-draw arguments), drawn by one indirect indexed draw of camera-facing quads: the CPU only supplies the time step.
`renderer.m_Particles = &system` makes `RenderScene` record the simulation before the forward pass and draw inside it (the camera axes come from `ViewParams`).
`prismlab_render --scene stress --models ... --particles 200000 --screenshot out.png`: [docs/screenshots/render_showcase_particles.png](../../docs/screenshots/render_showcase_particles.png) (a fountain among thousands of glTF models).
Numbers and limits are in [BENCHMARKS.md](BENCHMARKS.md), "GPU particles".

## Tests

| Test | What it proves | Where |
|---|---|---|
| `prismlab_render_tests` (26: 15 renderer, 11 frame graph) | meshes well formed and wound outwards, frustum, cull equals brute force, radix sort stable, stream grouping and delta encoding, dirty ranges, handle checks, entity store equals DOD at 0 and 8 workers, entity store identical at 0, 3, 8, 27 workers, Hidden tag | host-free, every compiler |
| `prismlab_render_ui_tests` | the stats panel draws a headless ImGui frame | apps build |
| `prismlab_render_golden_direct3d12`, `_vulkan` | the preview image matches the stored PNG within tolerance, and the frame graph plan of that frame is asserted (1 render pass, 262144 attachment bytes) | needs a GPU and compiled shaders, else SKIP (exit 77) |
| `prismlab_render_material_golden_direct3d12`, `_vulkan` | per fixture (orange metal, checker + Fresnel, the full node set; parameters and baked), the generated HLSL on the GPU equals the CPU interpreter (`material::Interpret`) at 1024 points, all 13 surface fields; a parameter edit without recompile follows; a negative control proves the comparison can fail; the lit preview draws; texture slot 0 returns the CPU bilinear sample; the editor feed (`SyncMaterial`: recompile on a new version, values only without a compile, a broken text keeps the last good pipeline) and `EditorPreview` (one texture, renders only on change) | needs metagen (host builds), DXC, a GPU, else SKIP (77) |
| `prismlab_render_gpu_cull_direct3d12`, `_vulkan` | GPU culling equals the CPU: visible count, per-mesh counts and row sets, offsets, indirect arguments; empty cases | needs a GPU and compiled shaders, else SKIP (77) |
| `prismlab_render_stress_bench` | the stress path runs end to end | any machine |

Manual test: run `prismlab_render --preview out.png` on each backend and look at the image; a lit orange sphere on a dark background is right.
To refresh the golden after an intended shading change: `prismlab_render --golden-check <golden.png> --backend direct3d12 --write`, look at it, commit it.

## Limits (stage R2)

One pipeline, one pass, opaque only; materials are a colour, metallic and roughness (the HLSL backend of `source/material` comes later); no textures; one frame in flight (the device waits for the GPU each frame); GPU-driven culling is a capability tier (R3), not the default; pool reuse, not placed-resource aliasing (R4).
Android: `render_core` and `render_gpu` compile, the tool and shaders are not built there (Vulkan 1.1 path not exercised yet).
