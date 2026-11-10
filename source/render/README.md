# source/render (`render::`)

The renderer: a GPU device with two backends (native Vulkan 1.3 and SDL GPU), material preview, golden test, instance tables, CPU culling, sort keys, draw stream and stats.
Numbers: [BENCHMARKS.md](BENCHMARKS.md).

## Layout

| Target | Files | Needs |
|---|---|---|
| `prismlab::render_core` | [Mesh.h](Mesh.h), [SceneTables.h](SceneTables.h), [Cull.h](Cull.h), [StressScene.h](StressScene.h), [framegraph/FrameGraph.h](framegraph/FrameGraph.h) | no SDL, no GPU: builds and tests with every compiler |
| `prismlab::render_gpu` | [Device.h](Device.h), [vulkan/VulkanDevice.h](vulkan/VulkanDevice.h), [Renderer.h](Renderer.h), [MaterialPreview.h](MaterialPreview.h), [MaterialProgram.h](MaterialProgram.h), [shaders/Forward.hlsl](shaders/Forward.hlsl) | SDL3, `prismlab::material`, vendored Vulkan headers and VulkanMemoryAllocator (apps build) |
| `prismlab::render_ui` | [ui/StatsPanel.h](ui/StatsPanel.h) | ImGui |
| `prismlab_render` | [tools/RenderTool.cpp](tools/RenderTool.cpp) | the command-line tool |

## Use it

Material preview from the editor (no window needed, the editor uploads the pixels into its own texture):

```cpp
render::Device device;
render::CreateDevice(device, {});                       // native Vulkan when the probe passes, else SDL GPU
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
prismlab_render --caps [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--disable-tier bindless,...]
prismlab_render --preview out.png --shape sphere|plane|cube|torus|cylinder --size 256 --color 0.8,0.3,0.2 --metallic 0 --roughness 0.4
prismlab_render --golden-check source/render/tests/golden/preview_sphere.png --backend vulkan      # exit 77 = skipped
prismlab_render --scene stress --bench --instances 100000 --frames 200                             # CPU
prismlab_render --scene stress --instances 10000 --frames 60 --animate 1 --screenshot out.png      # GPU
prismlab_render --scene stress --instances 100000 --frames 100 --cull gpu --occlusion on        # GPU culling with Hi-Z occlusion
```

## Frame graph ([framegraph/FrameGraph.h](framegraph/FrameGraph.h))

A typed frame graph in the declare / compile / execute style (declaration order is the timeline), generic and with what tile GPUs need.
Passes declare what they touch: colour and depth attachments (a clear value, or "load what is there"), sampled reads, a readback, transient textures they create, and for compute and transfer passes imported buffers (`ImportBuffer`, `ReadBuffer`, `WriteBuffer`) and storage textures (`ReadStorageTexture`, `WriteStorageTexture`).
`CompileFrameGraph` then:

- culls passes that do not contribute to an output or a side effect (and the producers only they needed);
- validates read-before-write (textures and buffers) and feedback loops (errors with the pass and resource names; a graph with errors is not executed);
- derives the barriers the declaration order owes (`FrameGraph::m_Barriers`: read after write, write after read, write after write, between different compiled passes); SDL GPU inserts the native transitions itself, so the list is the plan's own record for validation, the debug view and a backend that does insert them;
- merges adjacent passes with the same attachments into one render pass when the later one loads what the earlier drew (the mobile rule);
- derives each attachment's load op (`LOAD` / `CLEAR` / `DONT_CARE`) and store op (`STORE` only when the result is read later or leaves the graph), so a transient nobody reads again never leaves tile memory;
- assigns transient textures to pool slots by lifetime: equal format and size with disjoint lifetimes share one slot (pool reuse; true placed-resource aliasing is not implemented); the pool persists across frames and releases slots idle for 8 frames (`TrimPool`).

`FrameGraphStats` records passes, culled, merged, render passes, copies, attachment bytes (loads plus stores), transient and pool bytes.
`BuildDebugView(graph)` returns plain data (passes with culled / merged flags, resources with lifetimes and which transients share a slot, render passes with each attachment's ops and bytes) for the editor to draw; `DescribeFrameGraph(graph)` prints the same as text (`prismlab_render --preview out.png --frame-graph`).
[framegraph/FrameGraphExecutor.h](framegraph/FrameGraphExecutor.h) executes a compiled graph on the Device: pool slots become GPU textures, each compiled render pass is one SDL render pass with the planned ops, the merged passes record their draws in it.
CPU work a pass needs before recording goes in an optional prepare callback (`AddPass(graph, name, setup, prepare, execute)`): `ExecuteFrameGraph(..., context)` runs the prepare of every surviving pass as one job on `context.m_Jobs` (`RunFrameGraphPrepares`), waits for them, then records in plan order on the calling thread. A culled pass's prepare is never submitted. Prepares may overlap, so each one writes only what its own recording reads and makes no GPU call; with no job system they run on the caller in plan order, with the same result. On the renderer's CPU path the `Forward` prepare does cull, sort and stream, and the `Uploads` pass then copies the row list it built.
The renderer builds its frame this way: `Forward` (imported colour target, transient depth) plus `Readback` when the pixels are wanted; the preview is exactly one render pass whose only attachment traffic is storing the colour (`prismlab_render --golden-check` asserts it: 1 pass, width x height x 4 bytes).
Pass kinds: `RENDER`, `COPY` (readback), `COMPUTE` and `TRANSFER` (`SetPassKind`). A compute or transfer pass is never merged; the executor gives its callback no render pass (`m_NativeRenderPass` is null): a compute callback records its own SDL compute passes, the `Uploads` transfer pass runs `FlushUploads`. `ResolveGraphTexture` / `ResolveGraphBuffer` ([framegraph/FrameGraphExecutor.h](framegraph/FrameGraphExecutor.h)) turn a graph handle into the GPU object inside a callback. A pass that writes an imported buffer is never culled (the data outlives the frame).
Buffers are imported only (no transient buffer pool yet); `R32F` is a texture format for compute-written storage textures (the Hi-Z levels).
Not in the graph yet: the material surface-dump pass (the golden test records it on its own) and the GPU particle system's own buffers (its simulation pass is declared, with no buffer edges).
The renderer's frame, GPU path with occlusion, is `Uploads` -> `Particles` -> `CullPhase1` -> `Forward` -> `HizLevel0..n` -> `CullPhase2` -> `UpdateHistory` -> `ForwardPhase2` -> `Readback`; `prismlab_render --frame-graph` prints it, the Frame Graph panel draws it (compute passes blue, buffers as circle sockets).

## GPU-driven tier ([GpuCuller.h](GpuCuller.h), [shaders/Cull.hlsl](shaders/Cull.hlsl))

Four compute kernels cull the instance table on the GPU (a sphere against six planes, the same test as `CullInstances`), count the visible instances per mesh, prefix-sum the counts into one indexed indirect draw per mesh slot, and scatter the visible rows into that layout.
The forward pass then issues all draws with one `SDL_DrawGPUIndexedPrimitivesIndirect`; the CPU never sees the visible set (only a few hundred bytes of counters come back for the statistics).
It is a capability tier, the CPU path is the default:

```cpp
render::EnableGpuCulling(renderer, shaderDir);               // creates the compute pipelines; false = not available
renderer.m_CullMode = render::CullMode::AUTO;                // CPU (default), GPU, or AUTO: GPU from 30000 instances, only when the probe recommends it
const render::GpuCullingProbe probe = render::ProbeGpuCulling(device, shaderDir);   // supported / recommended / reason
```

`prismlab_render --scene stress --cull cpu|gpu|auto` runs either path; `prismlab_render_gpu_cull_test` checks that the GPU visible set equals the CPU one.
What SDL GPU can and cannot express, the numbers at 10k to 1M instances and the instance count at which the GPU path pays are in [BENCHMARKS.md](BENCHMARKS.md).
Mobile platforms are never recommended by the probe (not measured on a device).

## Hi-Z occlusion culling ([Occlusion.h](Occlusion.h), [shaders/Hiz.hlsl](shaders/Hiz.hlsl), [shaders/Cull.hlsl](shaders/Cull.hlsl))

Two-phase occlusion on top of the GPU-driven tier (`renderer.m_IsOcclusionEnabled = true`, `prismlab_render --scene stress --cull gpu --occlusion on`):

1. **Phase 1** culls with the frustum and keeps only the instances that were drawn last frame (a per-row visibility history buffer); the forward pass draws them and writes the depth.
2. The depth is reduced to a pyramid: one compute pass per level, each texel the farthest depth of a 2x2 block (level 0 is half the depth resolution, the last level is 1x1; sizes that are not a power of two are handled, the edge block is smaller). The levels are separate `R32F` transient textures of the frame graph (SDL GPU cannot bind one mip of a texture as a sampler while another is a storage target).
3. **Phase 2** tests every other instance that is inside the frustum against the pyramid: the eight corners of the box around the bounding sphere are projected, the level is the coarsest one that covers the rectangle with at most 2x2 texels, the sphere is hidden when its nearest depth is behind the farthest stored depth (plus `HIZ_DEPTH_BIAS`). A second forward pass loads colour and depth and draws what survived.
4. `UpdateHistory` re-tests every instance with the final pyramid and stores the result for the next frame (and counts frustum-visible and hidden instances for the statistics).

Why it is conservative: an instance is dropped only when it is behind depth that this frame's phase 1 really drew, so a camera that moved or an object that appeared cannot make it disappear wrongly; the history decides only how much work phase 1 and phase 2 share. The first frame has an empty history: phase 1 draws nothing, there is no depth to hide anything behind, so phase 2 draws everything in the frustum; the next frame draws that set in phase 1 and already hides what its depth covers, and from the third frame of a static view on the history holds only visible instances (an instance drawn in phase 1 that is hidden by this frame's depth is still drawn once, and leaves the history).
Documented limits: the occlusion test is for opaque geometry (no alpha-tested or transparent occluders exist yet); the bounding sphere is conservative but loose, so the culled share is below the ideal; a box that reaches the camera plane is never culled; instances drawn in phase 1 that turn out hidden are still drawn once (they leave the history for the next frame); two forward passes cost a depth store and two attachment loads (the frame graph plans them: see the attachment bytes in `--frame-graph`).
`prismlab_render_occlusion_test` (every backend) draws a wall of cubes over a field of spheres while the camera turns, with and without occlusion: the pictures must match (nothing visible was culled), frame 0 must draw everything in the frustum, repeated frames from the third of a static view must satisfy drawn + occluded = frustum-visible, and every later frame must have occluded instances. [tests/OcclusionTests.cpp](tests/OcclusionTests.cpp) tests the maths host-free (pyramid sizes and texels on odd sizes, level choice, projection, and a randomised check that "hidden" means behind every depth pixel of the rectangle). Numbers: [BENCHMARKS.md](BENCHMARKS.md).

## Compiled materials ([MaterialProgram.h](MaterialProgram.h))

A material graph becomes pixels in four steps: `material::Lower` + `Optimize` give the IR, `EmitHlsl` gives the material text, [MaterialProgram.cpp](MaterialProgram.cpp) adds the renderer's wrapper (vertex shader, lighting, a surface-dump entry), and `material::ShaderService` compiles it with DXC (asynchronous, cached, last known good kept) into DXIL (Direct3D 12, signed) or SPIR-V (Vulkan 1.1).

```cpp
material::ShaderService* service = material::ShaderServiceCreate({});
render::MaterialProgram program;
render::SubmitMaterial(program, device, *service, materialId, ir, /*withDump*/ false);   // returns at once
while (render::PollMaterial(program) == render::MaterialProgramState::COMPILING) { /* the preview keeps its last good pipeline */ }
render::SetPreviewProgram(preview, &program);                                           // the sphere now shows the graph
render::SetMaterialParameter(program, slot, { 0.5f });                                      // value edit: no recompile
```

Bindings (checked on SDL main of 2026-10-25 (dedb925), Direct3D 12 and Vulkan): fragment uniform slot 0 = `cbuffer MaterialParams : register(b0, space3)`, slot 1 = the renderer's frame constants (`b1, space3`), vertex uniform slot 0 = frame constants, vertex storage slot 0 = instance records.
Texture slots: four `Texture2D` + `SamplerState` pairs in fragment set 2 (`t0..t3`, `s0..s3`, `space2`, combined image samplers in SPIR-V), `prism_texture(slot, uv)` is declared ahead of the generated text, empty slots read a 1 x 1 white texture, textures are RGBA8 with a linear / repeat sampler (`CreateTexture`, `UploadToTexture`, `SetMaterialTexture`).
`ImageTexture` samples these slots since 5244593 (Op::TEXTURE, slot fixed at compile time, CPU `material::SampleTexture`); the golden test binds a 4 x 4 image to slot 0 and compares the interpreter with the GPU (tolerance 6e-3 absolute for texture fixtures: the GPU filters with fixed-point weights). `CheckerTexture` is the old procedural node.

### Editor feed ([EditorPreview.h](EditorPreview.h))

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
`SyncMaterial` ([MaterialProgram.h](MaterialProgram.h)) is the same logic without the texture, for other hosts.
The editor does not call it yet.

## Shaders

[tools/compile_shaders.py](../../tools/compile_shaders.py) compiles every `shaders/*.hlsl` with DXC into `.dxil` and `.spv` (Vulkan 1.1 target) beside the executable.
It finds DXC in the Vulkan SDK first (only that build emits SPIR-V), signs DXIL with `dxil.dll` from the Windows SDK, and prints SKIP, exit 0, when DXC is missing, so a machine without the SDK still builds and the GPU tests report SKIP.
Entry points are declared in the HLSL header as `// shader: VSMain vs`.
Until `source/material` generates HLSL, `Forward.hlsl` is the fixed shader.

### Vulkan binding attributes (`[[vk::binding(0, 2)]]`)

Example, from [Cull.hlsl](shaders/Cull.hlsl): `[[vk::binding(0, 2)]] ConstantBuffer<CullParameters> g_Params : register(b0, space2);`.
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
Our shaders avoid the collision by using the register spaces SDL uses for HLSL, so the numbers are already right.

Compiling `CSCount` and `CSScatter` of `Cull.hlsl` and `VSMain` and `PSMain` of `Forward.hlsl` with and without the `[[vk::binding]]` attributes, with the same DXC options, gives byte-identical SPIR-V, so in these shaders the attributes only document the mapping.
They matter only where one space holds two register classes with the same number, or where SDL's order differs from the register numbers; no shader here has that case.
The generated material wrapper in `MaterialProgram.cpp` also uses `[[vk::combinedImageSampler]]`, a different attribute that merges a texture and its sampler into one SPIR-V combined image sampler.

SDL GPU takes SPIR-V on Vulkan, so Android uses the same blob as desktop; the target is Vulkan 1.1 (`-fspv-target-env=vulkan1.1`).

## glTF import and test assets ([GltfImport.h](GltfImport.h), [ModelAsset.h](ModelAsset.h))

`ImportGltfFile` / `ImportGltfMemory` turn a `.gltf` or `.glb` into a host-free `ModelAsset` (primitives, metallic-roughness materials, decoded images, flattened instances) with cgltf and stb_image (vendored: [thirdparty/cgltf](../../thirdparty/cgltf/README.md), [thirdparty/stb](../../thirdparty/stb/README.md)).
What is not imported is listed in the header and reported as warnings.
Images decode in parallel when the caller passes its job system: `ImportGltfFile(path, model, report, { .m_Jobs = &jobSystem })` runs one task per image (the importer starts no threads and reads no globals); without it they decode one after the other, with the same result.

Real models are never committed.
`PRISMLAB_GLTF_SAMPLES` names the `Models` folder of a local clone of Khronos glTF-Sample-Assets; without it the sample test prints a note and passes.
`tools/check.py` sets it from the row `gltf_samples<TAB><folder>` of the untracked `deps.local.tsv` and says in its note column whether the sample models were exercised.
The models the tests use and their licences, from each model's own README (checked 2026-11-02):

| Model | Licence |
|---|---|
| Box, MetalRoughSpheres | CC BY 4.0 (Cesium; Analytical Graphics) |
| BoxTextured | CC BY 4.0 with trademark limitations (Cesium) |
| Avocado, BoomBox, WaterBottle, FlightHelmet | CC0 1.0 |
| DamagedHelmet | excluded: the README credits an earlier version under CC BY-NC 4.0 |

## PBR model viewer ([ModelViewer.h](ModelViewer.h), [Ibl.h](Ibl.h), [shaders/Pbr.hlsl](shaders/Pbr.hlsl))

A `ModelAsset` (glTF or the built-in material grid) drawn with metallic-roughness PBR and image based lighting, orbit camera, offscreen.
`Ibl.h` builds the lighting on the CPU (deterministic, so D3D12 and Vulkan get the same bytes): 9 spherical-harmonics coefficients for diffuse, a GGX-prefiltered specular cube (one roughness per mip, importance sampling) and the split-sum BRDF table.
The environment is the procedural sky or an equirectangular Radiance `.hdr` image; OpenEXR files load through tinyexr ([thirdparty/tinyexr](../../thirdparty/tinyexr/README.md), `DecodeExrImage`), but only the compressions tinyexr knows (none, RLE, ZIP, PIZ): the Blender studio lights are DWAB-compressed (compression 9) and fail with "Unknown compression type"; the ZIP/PIZ path is untested because no such file was at hand. A real environment that works today: a Radiance `.hdr` (checked with a 1k Poly Haven beach image).
`Pbr.hlsl` reads base colour, metal-rough, normal, occlusion and emissive textures (sRGB formats for the colour ones, mip chains made on the CPU), builds the tangent frame from screen-space derivatives, and ends with exposure, a filmic curve and display gamma.
Not done: KHR_materials_transmission (and volume, sheen, iridescence, anisotropy, unlit; the importer warns), order-independent transparency (blended surfaces are sorted per instance, not per triangle), skins and animation, cascaded shadow maps and shadows from point and spot lights (one shadow map, for the first shadow-casting directional light), area lights.

```
prismlab_render --viewer grid|lit-grid|model.glb [--env sky|file.hdr] [--yaw R] [--pitch R] [--size 512x512] [--light model|none|sun|point|spot[,...]] [--shadow on|off] [--shadow-size N] --screenshot out.png
prismlab_render --viewer-golden tests/golden/viewer_material_grid.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-lights-golden tests/golden/viewer_lit_grid.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-alpha-golden tests/golden/viewer_alpha_blend.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-coat-golden tests/golden/viewer_clearcoat_transform.png [--write] [--backend direct3d12|vulkan]
```

The golden is a 7 x 5 grid of spheres (roughness along the columns, metallic down the rows) in the procedural sky; CTest `prismlab_render_viewer_golden_<backend>` checks both backends against one stored image (the two backends agree to the pixel).
Screenshots of real models: [WaterBottle](../../docs/screenshots/render_viewer_waterbottle.png), [FlightHelmet](../../docs/screenshots/render_viewer_flighthelmet.png), the grid [render_viewer_material_grid.png](../../docs/screenshots/render_viewer_material_grid.png).
Material graph in the viewer: `ViewerSetGraphMaterial(viewer, service, key, materialHlsl, params)` compiles the generated surface (`material::EmitHlsl`) together with [shaders/PbrLighting.hlsli](shaders/PbrLighting.hlsli) into one pixel shader (`PSGraph`) on the shader service's threads; `ViewerUseGraphMaterial` switches the draw to it, `ViewerSetGraphParameter` edits values without a recompile, `ViewerSetGraphTexture` fills the `prism_texture` slots.
The graph's base colour, metalness, roughness, index of refraction (as the dielectric reflectance), emission and normal go through the same `ShadePbr` as glTF materials, so graph and glTF look the same under one environment.
`compile_shaders.py` copies the `.hlsli` next to the blobs because the pixel shader text is assembled at run time. Test: `RunViewerGraph` in `prismlab_render_material_test` (both backends).
GPU details: `TextureType::CUBE`, mip levels and sampled-only textures in `Device.h`; `UploadToTextureLevel` uploads one face of one mip.

## glTF materials ([ModelMaterial.h](ModelMaterial.h), [PbrConstants.h](PbrConstants.h), [shaders/Pbr.hlsl](shaders/Pbr.hlsl))

`ModelMaterial` carries the metallic-roughness core plus the extensions the renderer draws; its structs (`ModelMaterial`, `ModelTextureSlot`, `ModelSampler` and their enums) have metagen tags, so the inspector and JSON read them, and `prismlab_render_core` registers them next to the light structs.

| Feature | Import | Rendering |
|---|---|---|
| Alpha `MASK` | `alphaMode`, `alphaCutoff` | the pixel shader discards below the cutoff (base colour alpha x factor); masked materials cast alpha-tested shadows (`VSShadowMask` / `PSShadowMask`) |
| Alpha `BLEND` | `alphaMode` | a second frame graph pass, `Transparent`, draws these instances after the opaque ones: source-alpha blending, depth test on, depth write off, back to front by the distance from the eye to the instance's bounding sphere centre (`SortBackToFront`). The pass loads the colour and depth of `Viewer`, so the compiler merges both into one render pass. Blended surfaces cast no shadow. Blending happens in display space (the tone curve and gamma are applied in the shader), and sorting is per instance, so intersecting or self-overlapping geometry can still sort wrongly |
| `KHR_texture_transform` | offset, rotation, scale and `texCoord` per texture slot | `SlotUv` applies the 2 x 3 matrix of `TextureTransformMatrix` after choosing UV set 0 or 1 (`TEXCOORD_1` is a second vertex stream, zeros when a primitive has none) |
| Samplers | `ModelSampler`: wrap per axis, min / mag / mip filter, `m_UsesMips` false for glTF `NEAREST` / `LINEAR` minification | one `SDL_GPUSampler` per glTF sampler, chosen per texture slot (a texture without one gets repeat / linear / mips); mip chains are always built |
| `KHR_materials_emissive_strength` | factor | multiplies the emissive factor on the CPU (`PackPbrMaterial`) |
| `KHR_materials_ior` | `m_Ior` | `DielectricF0FromIor`: reflectance `((ior - 1) / (ior + 1))^2` replaces the fixed 0.04 |
| `KHR_materials_specular` | factor, colour, two textures | dielectric `F0 = min(f0(ior) x specularColor, 1) x specular`, `F90 = specular`; the metal blend and the direct and image based specular use both |
| `KHR_materials_clearcoat` | factor, roughness, three textures | `ShadePbrSurface` in [shaders/PbrLighting.hlsli](shaders/PbrLighting.hlsli): a second specular lobe (index of refraction 1.5, its own roughness and normal) from the image based lighting and every direct light; the layers below are dimmed by `1 - coat x Fresnel(coat normal . view)` |

The shared lighting include also serves the material graph pixel shader: `ShadePbr` keeps its signature and calls `ShadePbrSurface` without a coat.
`PbrMaterialConstants` ([PbrConstants.h](PbrConstants.h)) is the one C++ definition of the fragment material block; `struct MaterialConstants` in `Pbr.hlsl` lists the same members, and `static_assert`s pin every offset and the size.
Texture registers of the model pixel shader: `t0..t4` base colour, metal-rough, normal, occlusion, emissive; `t5..t7` environment (specular cube, BRDF table, shadow map); `t8..t12` specular, specular colour, clearcoat, clearcoat roughness, clearcoat normal (13 samplers; `PbrRegisterOfSlot`).
Loading: `ViewerSetModel(viewer, model, &jobSystem)` builds the mip chains of all images as one task per image (`BuildModelMipChains`); GPU uploads stay serial because they record into the device's copy pass.

Not drawn: `KHR_materials_transmission` and the volume / sheen / iridescence / anisotropy extensions are reported by the importer and ignored.

## Mesh optimisation ([MeshOptimize.h](MeshOptimize.h))

The importer reorders every primitive with meshoptimizer 1.2 ([thirdparty/meshoptimizer](../../thirdparty/meshoptimizer/README.md), MIT) unless `GltfImportOptions::m_IsMeshOptimized` is false:

- **Vertex cache:** `meshopt_optimizeVertexCache` reorders the triangles for the GPU post-transform cache.
- **Vertex fetch:** `meshopt_optimizeVertexFetchRemap` puts the vertices in the order the triangles first use them (unused vertices are dropped); the second UV stream of the primitive follows the same remap.
- **LOD:** `MeshOptimizeOptions::m_LodCount` (command line `--lods N`) adds simplified levels (`meshopt_simplify`, borders locked, each level keeping `m_LodIndexRatio` of the one before, within `m_LodTargetError` of the mesh extent). The levels live in `ModelPrimitive::m_Lods` / `m_LodIndices` and index the same vertex array. The viewer appends them to its shared index buffer and draws, per instance, the coarsest level whose error stays under one pixel at the instance's distance (`SelectLodByErrors`, `ModelViewer::m_UsesLods`); the shadow pass always draws the full mesh.

The triangles do not change, so the picture does not either; `GltfReport::m_MeshOptimization` has the figures before and after (index-weighted ACMR with a 16-entry cache, fetch overfetch), and `prismlab_render --viewer model.glb` prints them.

How it keeps to the engine rules: `OptimizeModel(model, options, &jobSystem)` runs one task per primitive on the caller's job system (without one, in order, same result); meshoptimizer starts no threads.
The library has no per-call allocator (only a process-wide `meshopt_setAllocator`, which the wrapper never calls), so its scratch memory is internal and short-lived and every buffer that stays is a caller-owned `std::vector` filled through the library's destination pointers.
`MeshOptimizeOptions` is metagen-reflected (inspector and JSON).

## Tangents ([Tangents.h](Tangents.h))

glTF says a normal map is authored against the MikkTSpace tangent basis ([thirdparty/mikktspace](../../thirdparty/mikktspace/README.md), the reference code, zlib licence).
The importer reads a `TANGENT` attribute (VEC4) when the file has one; a primitive whose material has a normal texture and no tangents gets MikkTSpace tangents from its normals and the UV set the normal texture reads (`GltfImportOptions::m_AreTangentsGenerated`, `GenerateModelTangents`, one task per primitive on the caller's job system).
Mikkelsen's algorithm gives one tangent per triangle corner, so vertices are split where the frame differs (UV seams, mirrored islands) and equal corners are merged again with `meshopt_generateVertexRemapMulti`; the triangles stay the same.
The texture coordinate `v` is flipped on the way into MikkTSpace (glTF's origin is the top left of the image, the normal map's green points up), so the returned sign is the one glTF defines: `bitangent = cross(normal, tangent.xyz) * tangent.w`.

`ModelPrimitive::m_Tangents` (four floats per vertex) is uploaded as a third vertex stream (`TEXCOORD4`, zero where a primitive has none); `Pbr.hlsl` builds the world-space frame from it for the normal map when the normal texture reads UV set 0 without a rotation or scale (`CanUseVertexTangent`), flips it on back faces of double-sided surfaces, and otherwise keeps the frame from screen-space derivatives of the transformed UV (also used for the clearcoat normal map and for primitives without tangents).
MikkTSpace uses the C heap for scratch arrays during one call and has no allocator hook; nothing it allocates outlives the call.

`prismlab_render --viewer normal-map` draws a sphere with a built-in bump normal map (a grid of domes, [MakeNormalMapModel](ModelAsset.h)); `--tangents on|off` switches between the vertex tangents and the derivative frame.
`prismlab_render --viewer-normal-golden tests/golden/viewer_normal_map.png` renders it both ways and fails when the two frames differ by more than 3 of 255 on average (a flipped tangent or bitangent turns the domes into dents), then compares the vertex-tangent picture with [tests/golden/viewer_normal_map.png](tests/golden/viewer_normal_map.png) (CTest `prismlab_render_viewer_normal_golden_<backend>`).

## Direct lights and shadows ([Lights.h](Lights.h), [shaders/PbrLighting.hlsli](shaders/PbrLighting.hlsli))

The image based lighting is the ambient term; lights add to it, in the shared lighting include, so glTF materials (`Pbr.hlsl`) and compiled material graphs (`PSGraph`) get the same result.

- **Light table.** `LightTable` is a handle pool of `LightRecord` (directional, point, spot; linear RGBA colour, intensity, range, cone angles, position, direction, shadow flag). `AddLight` / `RemoveLight` / `FindLight` detect stale handles. Units follow glTF: lux for directional lights, candela for point and spot lights.
- **Light math** (host-free, tested in `tests/LightTests.cpp`): `PunctualAttenuation` is the KHR_lights_punctual inverse square with the smooth range window `clamp(1 - (d / range)^4, 0, 1)^2`, `SpotConeAttenuation` the reference squared ramp between the inner and the outer cone, `MakeSunLight` a directional light that matches a disc of sky radiance (illuminance = radiance x solid angle).
- **Shading.** Per light: GGX distribution, height-correlated Smith visibility and Schlick Fresnel for the specular, Lambert `albedo / pi` for the diffuse (the same diffuse the image based term uses, since its SH coefficients are irradiance / pi), times `N.L`, attenuation and shadow. Up to 8 enabled lights (`MAX_SHADER_LIGHTS`, table order) are packed by `PackLights` into the fragment constants; the sky's sun stays in the image based lighting, `--light sun` adds a directional light of the same direction and illuminance on top for sharp shading and shadows.
- **Shadows.** The first enabled directional light with `m_CastsShadow` renders a depth-only `Shadow` frame graph pass (an imported D32F texture, `ShadowSettings::m_Resolution`, 2048 by default) that the `Viewer` pass samples. `FitDirectionalShadow` fits an orthographic box to the model's bounding sphere and snaps its centre to whole texels, so the map does not shimmer when the camera or the model moves. The pixel shader moves the receiver along its normal (less where the surface faces the light), subtracts a constant depth bias and averages a `(2r+1)^2` box of point taps (PCF). `ShadowSettings` exposes the resolution, both biases (in texels, so they survive a resolution change), the filter radius and an on/off switch; the editor panel has the same controls.
- **Reflection and layout.** `LightRecord`, `LightType` and `ShadowSettings` carry metagen tags (`META_STRUCT(inspect)`, tooltips and ranges), so `prismlab_render_core` registers them (`REFLECT_DECLARE_MODULE(prismlab_render_core)`) and they serialise to JSON (tested); the position and direction of a light stay out of the tables because `core::Vec3` is not a reflected type yet. The editor panel's light controls are still hand-written ImGui. The fragment constants are one C++ struct (`FrameConstantsFragment` in `ModelViewer.cpp`) mirrored by one HLSL struct, with `static_assert` checks on every member offset and the size. Nothing here is parallelised: the loops are over at most 8 lights.
- **glTF.** `KHR_lights_punctual` lights become `ModelAsset::m_Lights` (world space, directional lights cast shadows) and `ViewerSetModel` adds them to the table.
- **Editor.** The Model Viewer panel has a Lights section: the model's lights on/off, four editable lights (type, colour, intensity, azimuth, elevation, distance, cone, shadow flag) and the shadow settings.
- **Test.** CTest `prismlab_render_viewer_lights_golden_<backend>` renders `lit-grid` (the material grid above a ground plane with a cube in front) with the sun and compares both backends with [tests/golden/viewer_lit_grid.png](tests/golden/viewer_lit_grid.png); [docs/screenshots/render_viewer_lit_grid.png](../../docs/screenshots/render_viewer_lit_grid.png) is the same scene larger (five times the matching sun, `--sun-scale 5`), [render_viewer_point_spot.png](../../docs/screenshots/render_viewer_point_spot.png) shows a point and a spot light without the sun (`--light none,point,spot`).

## Model showcase ([ModelShowcase.h](ModelShowcase.h))

`prismlab_render --scene stress --models a.glb,b.glb,grid --instances 20000 --cull gpu --screenshot out.png` fills the stress lattice with copies of real models (each normalised to about one unit, tinted in 8 material variants) and draws them through the same CPU or GPU-driven path as the primitives.
[docs/screenshots/render_showcase_models_20000.png](../../docs/screenshots/render_showcase_models_20000.png): 20,000 copies of WaterBottle, Avocado and BoomBox, 19.4 million triangles submitted, GPU culling, frame wall time 3.4 ms (Direct3D 12, RTX 4070, Debug build of the tool; measured once, not a benchmark table).
Material parameters are per instance in both paths (material id in the instance record, factors in a storage buffer): `gpu_cull_test` renders a 20,000-instance scene with 32 variants through the CPU path and the GPU path and the two pictures are identical (mean difference 0.000) on both backends.
Textures per instance are the limit: SDL GPU has no bindless tables, so the tables carry colour, metallic and roughness only; a texture array indexed by material is possible if it is wanted (the viewer draws textured models, one draw per instance).

## GPU particles ([ParticleSystem.h](ParticleSystem.h), [shaders/Particles.hlsl](shaders/Particles.hlsl))

A pool of particles simulated by three compute kernels (reset, simulate plus compaction of the live ones, indirect-draw arguments), drawn by one indirect indexed draw of camera-facing quads: the CPU only supplies the time step.
`renderer.m_Particles = &system` makes `RenderScene` record the simulation before the forward pass and draw inside it (the camera axes come from `ViewParameters`).
`prismlab_render --scene stress --models ... --particles 200000 --screenshot out.png`: [docs/screenshots/render_showcase_particles.png](../../docs/screenshots/render_showcase_particles.png) (a fountain among thousands of glTF models).
Numbers and limits are in [BENCHMARKS.md](BENCHMARKS.md), "GPU particles".

## MSDF text ([ui/MsdfTextRenderer.h](ui/MsdfTextRenderer.h), [shaders/MsdfText.hlsl](shaders/MsdfText.hlsl))

Text from a multi-channel signed distance field atlas (`engine/ui`, see [its README](../../engine/ui/README.md)): one textured quad per glyph, one pipeline with straight alpha blending, edges exactly one screen pixel wide at any zoom.
`CreateMsdfTextRenderer` uploads the atlas and builds the pipeline; `DrawMsdfText` records one pass (clear, then the quads) with weight, outline and shadow from a `ui::TextStyle`.
The shader has a second fragment entry, `PSMsdfTextSdl`, for SDL's GPU renderer (`SDL_GPURenderState`); the editor uses it with `--renderer gpu`.
`prismlab_render_text_test` renders the text at 0.25x, 1x and 8x on each backend and compares it with the CPU reference and with `tests/golden/msdf_text_zoom_*.png` (`--write` rewrites them from the CPU reference).

## Frame preparation on the job system ([RenderSystems.h](RenderSystems.h))

The application owns one `jobs::JobSystem` and hands it down in a `render::RenderContext { .m_Jobs = &jobSystem }`; no render code starts a thread.
`CullSystem`, `DrawItemSystem`, `SortSystem` and `PrepareDrawStreamSystem` take the context and tables and run their rows with `ParallelFor`.
Their result is identical to the serial functions in [Cull.h](Cull.h) for any worker count and steal seed.
`CreateRenderer`, `CreateMaterialPreview` and the editor previews take the same context.
glTF import converts its primitives one job each and decodes images one job each on the job system passed in `GltfImportOptions`; the model is the same for every worker count.
The statistics structs (`FrameStats`, `FrameGraphStats`, `StressDesc`) are reflected: [ui/StatsPanel.h](ui/StatsPanel.h) lists `FrameStats` from the registry, and the editor plots the tagged fields in its trace.
The GPU record structs in [SceneTables.h](SceneTables.h) carry the HLSL layout tag: metagen checks their offsets and sizes at compile time, and `tests/GpuLayoutTests.cpp` compares their member types with the structs the shaders declare.

## Backends ([Device.h](Device.h), [vulkan/](vulkan/VulkanDevice.h))

`render::Device` is one API over two backends; every command (`BeginRenderPass`, `BindGraphicsPipeline`, `PushVertexUniforms`, `DrawIndexed`, `DrawIndexedIndirectCount`, `BeginComputePass`, `Dispatch`, ...) is a free function that switches on `Device::m_Backend`.
Resources are named by the same generational handles on both; the native objects of a resource live in arrays indexed by its pool slot.

| Backend | `--backend` | What it is |
|---|---|---|
| native Vulkan | `vulkan` | our own Vulkan 1.3 backend ([vulkan/VulkanDevice.cpp](vulkan/VulkanDevice.cpp), [vulkan/VulkanCommands.cpp](vulkan/VulkanCommands.cpp)); entry points loaded at run time through SDL's Vulkan loader, memory through VulkanMemoryAllocator |
| SDL GPU | `sdlgpu` (SDL's choice), `direct3d12`, `sdlgpu-vulkan` | SDL3's GPU API: Direct3D 12 on Windows, Vulkan elsewhere |

Choice at start-up: with no `--backend` (and `CreateDevice(device, {})`), native Vulkan is used when the probe finds a Vulkan 1.3 device with dynamic rendering, synchronization2, timeline semaphores, maintenance4 and multi-draw indirect with a first instance; otherwise SDL GPU, and `--caps` prints why.
SDL stays in charge of the window, input and the Vulkan loader on every platform.

Binding: both backends use SDL GPU's slot convention (vertex shader: textures and storage buffers in set 0, uniforms in set 1; fragment shader: sets 2 and 3; compute: sampled textures and read-only buffers in set 0, read-write storage textures and buffers in set 1, uniforms in set 2), so one SPIR-V blob runs on both.
The native backend writes a descriptor set once per tuple of resources (textures with their samplers) and reuses it every frame; a uniform push is a copy into a per-frame ring plus a dynamic offset.
Compute storage textures (`TextureDesc::m_IsComputeWritable`: the Hi-Z levels) rest in the `GENERAL` layout on native Vulkan, where compute writes them and later passes sample them without a transition; sampled depth (shadow maps, the Hi-Z source) rests in `SHADER_READ_ONLY_OPTIMAL` between its depth passes.
Textures sampled with another filter or wrap than their own (glTF samplers in the model viewer) bind an explicit `SamplerHandle` (`CreateSampler`, `BindFragmentTextures` with samplers).
CPU memory of the native backend comes from `DeviceDesc::m_Allocator`: the driver and VMA through `VkAllocationCallbacks`, the bindless slot allocators (OffsetAllocator, a documented local patch) and the backend state directly.

Capability tiers of the native backend, probed per device; each has a fallback, and `--disable-tier <name>[,...]` (or `all`) forces the fallback so the tests can compare both paths:

| Tier | Probe | With the tier | Fallback |
|---|---|---|---|
| `bindless` | descriptor indexing (runtime arrays, partially bound, update-after-bind) | one global descriptor heap of sampled images, samplers and storage buffers; every texture and storage buffer gets its heap index once at creation; the stress scene's forward pass binds no per-draw sets and names its tables in push constants ([shaders/ForwardBindless.hlsl](shaders/ForwardBindless.hlsl)) | per-stage descriptor sets (cached) |
| `buffer-address` | buffer device address + 64-bit integers in shaders | the bindless forward pass reads the instance, material and frame tables through GPU addresses | heap indices |
| `indirect-count` | `drawIndirectCount` | GPU culling compacts the non-empty draws and writes the draw count; `vkCmdDrawIndexedIndirectCount` draws exactly that many | every mesh slot is drawn; the empty ones have zero instances (as on SDL GPU) |
| `local-read` | `VK_KHR_dynamic_rendering_local_read` | probed and reported; the frame graph does not use it yet | separate render passes |
| `transient` | a lazily allocated memory type | frame-graph attachments that are never loaded, stored, sampled or read back get transient usage and lazily allocated memory (on a tile GPU they can stay on chip) | ordinary device memory (desktop GPUs have no lazy memory type) |
| `aliasing` | always (a tier so it can be turned off) | frame-graph pool slots that need memory are placed in one memory block; slots whose lifetimes do not overlap share bytes ([framegraph/FrameGraph.h](framegraph/FrameGraph.h) `PlanAliasing`) | one allocation per pool slot |
| `async-compute` | a compute-only queue family | the GPU culling phases that read no depth pyramid of this frame (frustum only, occlusion phase 1) are submitted on the compute queue; timeline semaphores order them between the uploads and the draws. Phase 2, the history and the Hi-Z levels stay on the graphics queue, which has just written the depth they read | the frame's command buffer |
| `timestamps` | timestamp support on graphics and compute | GPU time of every frame (and of named scopes) in `Device::m_LastFrameGpuMilliseconds`, the profiler plot "gpu frame ms" and `--bench` | CPU wall time only |
| `pipeline-cache` | always | `VkPipelineCache` loaded from and saved to the user's preference folder (checked against the device's cache UUID) | no cache file |
| `debug-labels` | `VK_EXT_debug_utils` | object names and pass labels for RenderDoc and the validation layer | none |

Set `PRISMLAB_VULKAN_VALIDATION=1` to load the Khronos validation layer (when installed); messages go to the log and are counted.

## Texture compression ([TextureCompression.h](TextureCompression.h), [TextureCache.h](TextureCache.h), [TextureUpload.h](TextureUpload.h))

Model images (glTF) are compressed when they are uploaded, so they take a quarter to an eighth of the GPU memory and bandwidth of RGBA8.
The format depends on what the image is used for and what the device samples:

| Image role (from the materials that use it) | Desktop (Direct3D 12, Vulkan on Windows) | Android, HarmonyOS | Neither |
|---|---|---|---|
| base colour, emissive (`COLOR`, sRGB) | BC7 sRGB, 8 bits per texel | ASTC 4x4 sRGB, 8 bits per texel | RGBA8 sRGB |
| metallic-roughness, other data (`DATA`) | BC7 | ASTC 4x4 | RGBA8 |
| normal map used only as a normal (`NORMAL`) | BC5 (red and green; `Pbr.hlsl` reads `.xy`) | ASTC 4x4, blue and alpha constant and not counted by the encoder | RGBA8 |
| occlusion map no other slot shares (`SINGLE_CHANNEL`) | BC4 (red) | ASTC 4x4, red copied to rgb | RGBA8 |

Images whose width or height is not a multiple of 4 stay RGBA8 (block codecs need whole blocks); so does everything when the device probe reports no compressed format.
Every texture has a full mip chain built on the CPU (box filter; sRGB colour is averaged in linear light, normals are renormalised); each level is compressed on its own.

```cpp
// Uses of the pieces:
const render::TextureCodecSupport support = render::QueryTextureCodecSupport(device.m_Capabilities);   // the device probe
const render::TextureFormatChoice choice = render::ChooseTextureFormat(support, role, isSrgb, width, height);  // the one place that chooses
render::CompressedTexture texture;
render::LoadOrCompressTexture("cache/textures", rgba, width, height, role, choice, { .m_Jobs = &jobs }, texture, nullptr);
render::TextureHandle handle = render::CreateTextureFromCompressed(device, texture, "Albedo");     // creates the texture, queues every level

// ModelViewer does this for every glTF image; set these before ViewerSetModel:
viewer.m_Jobs = &jobs;                          // blocks are compressed in parallel (chunks of 32 block rows)
viewer.m_TextureCacheDirectory = "cache/textures";   // empty = compress on every load
viewer.m_TextureQuality = render::CompressionQuality::BALANCED;   // FAST, BALANCED, HIGH
viewer.m_IsTextureCompressionEnabled = false;   // RGBA8 only (golden images)
```

Libraries (all vendored, see [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md)): [bc7enc_rdo](../../thirdparty/bc7enc_rdo) (BC7, BC4, BC5; MIT or public domain), [astcenc](../../thirdparty/astcenc) 5.3.0 (ASTC 4x4; Apache-2.0) and [libktx](../../thirdparty/libktx) 4.4.2 with zstd 1.5.7 (the KTX2 cache container; Apache-2.0 and BSD-3-Clause), the same libktx, zstd and astcenc versions the Godot engine ships.
astcenc is built without SIMD so one build serves every platform and compiler; it is the slowest of the encoders, which the cache hides after the first load.
All encoding goes through [TextureEncoders.cpp](TextureEncoders.cpp), so replacing an encoder touches one file.

The cache is one `.ktx2` file per image and settings, named by a 64-bit hash of the pixels, size, role, format and quality (a changed image or setting is a different file, nothing is ever stale).
The file is a standard KTX2 container written and read by libktx (a texture viewer opens it), with the image role and the cache key as key/value entries (see [TextureCache.h](TextureCache.h)); a truncated or inconsistent file is rejected and the image is compressed again.
The device probe is `Capabilities::m_SupportsBc7 / Bc5 / Bc4 / Astc4x4`, filled in `CreateDevice` from `SDL_GPUTextureSupportsFormat`; the native Vulkan backend only has to fill `TextureCodecSupport`.

## Tests

| Test | What it proves | Where |
|---|---|---|
| `prismlab_render_tests` | meshes well formed and wound outwards, frustum, cull equals brute force, radix sort stable, stream grouping and delta encoding, dirty ranges, handle checks | host-free, every compiler |
| `prismlab_render_tests` (lights) | attenuation and range window, spot cone ramp, light table handles, shader packing (disabled lights skipped, one shadow caster), shadow fit contains the bounding sphere and snaps to whole texels, orthographic projection, glTF `KHR_lights_punctual` import | host-free, every compiler |
| `prismlab_render_tests` (tangents) | [tests/TangentTests.cpp](tests/TangentTests.cpp): the tangent follows the UV direction and the bitangent points up the image, a mirrored island flips the sign not the bitangent, unit tangents orthogonal to the normals with split seams on a sphere, UV set 1, only normal-mapped primitives without tangents are processed (serial equals parallel), the importer generates tangents or keeps the file's | host-free, every compiler |
| `prismlab_render_viewer_normal_golden_direct3d12`, `_vulkan` | the bump sphere with vertex tangents equals the same scene with the derivative frame (mean difference under 3 of 255) and the stored image | needs a GPU and compiled shaders, else SKIP (77) |
| `prismlab_render_tests` (mesh optimisation) | [tests/MeshOptimizeTests.cpp](tests/MeshOptimizeTests.cpp): a shuffled sphere keeps its triangle set and loses more than half its ACMR (figures printed), the second UV stream follows the vertex remap, LOD levels shrink with growing error and valid indices, `SelectLod` picks the coarsest level under the pixel limit, serial and job-system runs give the same primitives, the importer optimises unless told not to | host-free, every compiler |
| `prismlab_render_tests` (materials) | hand-written `.gltf` files in [tests/MaterialTests.cpp](tests/MaterialTests.cpp): alpha modes and cutoff, texture transform and its UV set override, sampler wrap and filter mapping, `TEXCOORD_1`, emissive strength / IOR / specular / clearcoat values and defaults, the transmission warning, the packed GPU constants and texture registers, `TextureTransformMatrix` against the specification, back-to-front sorting, mip chains with and without a job system, parallel decoding equal to serial, reflected material structs round-trip through JSON | host-free, every compiler |
| `prismlab_render_viewer_alpha_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | three blended panes (the nearest is added first, so the order is the sort's), opaque spheres behind them and a masked card with a cut-out shadow match [tests/golden/viewer_alpha_blend.png](tests/golden/viewer_alpha_blend.png) | needs a GPU and compiled shaders, else SKIP (77) |
| `prismlab_render_viewer_coat_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | five texture transforms (identity, scale, rotation, offset with a mirrored / clamped sampler, UV set 1) over five clearcoat weights match [tests/golden/viewer_clearcoat_transform.png](tests/golden/viewer_clearcoat_transform.png) | needs a GPU and compiled shaders, else SKIP (77) |
| `prismlab_render_viewer_lights_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | the lit grid with a shadow-casting sun matches one stored image on every backend | needs a GPU and compiled shaders, else SKIP (77) |
| `prismlab_render_tests` (textures) | format choice for desktop, mobile, both and neither capability sets, unaligned sizes fall back; block and mip sizes; image roles from material use; mip filter (linear-light sRGB, renormalised normals); round trip PSNR above a floor for BC7 (sRGB and linear), BC5, BC4 and ASTC (colour, two-channel, one-channel); parallel compression equals serial; cache file (KTX2) round trip, damaged files rejected, cache hit on the second load | host-free, every compiler |
| `prismlab_render_ui_tests` | the stats panel draws a headless ImGui frame | apps build |
| `prismlab_render_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | the preview image matches the stored PNG within tolerance, and the frame graph plan of that frame is asserted (1 render pass, 262144 attachment bytes) | needs a GPU and compiled shaders, else SKIP (exit 77) |
| `prismlab_render_material_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | per fixture (orange metal, checker + Fresnel, the full node set; parameters and baked), the generated HLSL on the GPU equals the CPU interpreter (`material::Interpret`) at 1024 points, all 13 surface fields; a parameter edit without recompile follows; a negative control proves the comparison can fail; the lit preview draws; texture slot 0 returns the CPU bilinear sample; the editor feed (`SyncMaterial`: recompile on a new version, values only without a compile, a broken text keeps the last good pipeline) and `EditorPreview` (one texture, renders only on change) | needs metagen (host builds), DXC, a GPU, else SKIP (77) |
| `prismlab_render_gpu_cull_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | GPU culling equals the CPU: visible count, per-mesh counts and row sets, offsets, indirect arguments, the GPU-written draw count; empty cases |
| `prismlab_render_tests` (frame graph prepare) | a culled pass's prepare never runs; two prepares must overlap on two threads (fails if the work runs on the caller's own loop); one job per surviving prepare, also for passes merged into one render pass; no job system runs them in plan order | host-free, every compiler |
| `prismlab_render_frame_prepare_direct3d12`, `_sdlgpu-vulkan`, `_vulkan` | through `ExecuteFrameGraph`: job count, culled pass costs nothing, prepares finish before the first command, recording in plan order on the device thread; `RenderScene`'s CPU path builds its draw stream in the `Forward` prepare job | needs a GPU and compiled shaders, else SKIP (77) |
| `prismlab_render_golden_vulkan_without_<tier>`, `prismlab_render_gpu_cull_vulkan_without_<tier>`, `prismlab_render_occlusion_vulkan_without_<tier>`, `prismlab_render_viewer_{lights,alpha,coat}_golden_vulkan_without_all` | native Vulkan with one tier (or all) forced off gives the same image, the same culling result and the same occlusion result | needs a Vulkan 1.3 GPU, else SKIP (77) |
| `prismlab_render_caps_vulkan` | the capability report of the native backend prints | needs a Vulkan 1.3 GPU, else SKIP (77) |
| `prismlab_render_stress_bench` | the stress path runs end to end | any machine |

Manual test: run `prismlab_render --preview out.png` on each backend and look at the image; a lit orange sphere on a dark background is right.
To refresh the golden after an intended shading change: `prismlab_render --golden-check <golden.png> --backend direct3d12 --write`, look at it, commit it.

## Limits

The preview and the stress path use one opaque pipeline with colour, metallic and roughness; the model viewer draws glTF materials (see above); one frame in flight (the device waits for the GPU each frame); GPU-driven culling is a capability tier, not the default; placed-resource aliasing only on native Vulkan (pool reuse on SDL GPU); the native backend renders offscreen only (no swapchain yet), and its barriers are memory barriers at pass boundaries, not derived from frame-graph edges.
Android: `render_core` and `render_gpu` compile, the tool and shaders are not built there (the Vulkan 1.1 path is not exercised yet).
