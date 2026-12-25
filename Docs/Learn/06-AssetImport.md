# Importing assets: glTF and MaterialX

Files from outside are untrusted input.
This guide follows two imports from the file's bytes to the tables the rest of the engine uses.
In both, a third-party library parses the file and PrismLab stores the result as plain data.

## The problem

- A glTF model is a JSON header plus binary buffers plus images.
  It can name a file outside the model's folder, ask for an extension the importer does not implement, or carry an image that decodes to gigabytes.
- A MaterialX file describes a shader graph in XML, in one of several versions, with node types that PrismLab may not have.
- The parsing libraries (cgltf, stb_image, MaterialX) are not written in our style:
  some allocate on their own, and MaterialX reports errors by throwing exceptions and holds shared pointers.
- Decoding images is the slow part of a model import, and the application must stay responsive.

## The idea

1. **A library reads the file**, because parsing glTF and XML correctly is not what this project is about.
2. **The result is copied into plain tables** that nothing outside the importer has to know the library for.
   glTF becomes a `ModelAsset`; MaterialX becomes a `MaterialDescription` (a flat list of nodes, links and values).
3. **Every refusal is a value.**
   An error is a string in a report, not an exception; a feature the importer does not support is a warning, not a crash, and is never silently dropped.
4. **Memory and threads come from the caller.**
   The glTF importer gets an allocator and a job system in its options and creates neither.

```mermaid
flowchart TB
    subgraph gltf["glTF: render_import, host-free"]
        g1[".gltf or .glb bytes"] -->|"cgltf_parse<br/>on the caller's allocator"| g2["required extensions<br/>checked, else error"]
        g2 --> g3["cgltf_load_buffers<br/>refuses URIs outside the model folder"]
        g3 --> g4["cgltf_validate"]
        g4 --> g5["ImportParsed<br/>samplers, materials, primitives"]
        g5 -->|"ParallelFor on the job system"| g6["image decode and mesh optimise"]
        g6 --> g7["ModelAsset<br/>plain tables"]
    end
    subgraph mx["MaterialX: material"]
        m1[".mtlx text"] -->|"MaterialX library<br/>read, upgrade to 1.39, validate"| m2["Document<br/>one Element row per XML element"]
        m2 -->|"ImportMaterialX<br/>maps nodes through the catalogue"| m3["MaterialDescription<br/>nodes, links, values + Report"]
        m3 -->|"BuildGraph"| m4["graph::Graph<br/>(tables and undo guides)"]
        m4 -->|"DescribeGraph"| m3
        m3 -->|"ExportMaterialX"| m5[".mtlx text"]
    end
    g7 --> up["model viewer upload, or<br/>mesh and material tables<br/>(tables and frame graph guides)"]
```

## A small example

glTF, with the API of [GLTFImport.h](../../Source/Render/GLTFImport.h#L1):

```cpp
render::ModelAsset model;
render::GLTFReport report;
render::GLTFImportOptions options;
options.m_Jobs = &jobSystem;                      // images decode in parallel; null = one after the other, same result
if (!render::ImportGLTFFile("model.glb", model, report, options))
{
    // report.m_Error says why: not a glTF file, required extension X not implemented, a buffer outside the folder, ...
}
// report.m_Warnings lists what was skipped: skins, animations, morph targets, unsupported material extensions
```

MaterialX, from [MaterialX.h](../../Source/Material/MaterialX.h#L14):

```cpp
material::MaterialDescription description;  material::Report report;
if (material::ImportMaterialX(text, catalogue, {}, description, report))
{
    material::BuildGraph(description, catalogue, graph, defaults);   // description -> an editable graph
}
for (const material::Message& m : report.m_Messages) { /* every unmapped node or input is a WARNING */ }
```

## The real code

### glTF

- [`GLTFImportOptions`](../../Source/Render/GLTFImport.h#L75) carries the `core::Allocator` (for cgltf and for stb_image), the `JobSystem*`, and switches for tangent generation, mesh optimisation and meshopt decoding.
  The importer never creates a thread and never reads a global.
- [`ImportGLTFMemory`](../../Source/Render/GLTFImport.cpp#L2529) is the entry; [`ImportGLTFFile`](../../Source/Render/GLTFImport.cpp#L2637) reads the file and calls it.
  Its order is the safety order: parse, check `extensionsRequired` against the implemented list (an unknown required extension is an error that names it, as the specification asks), load buffers through a reader that refuses paths leaving the model's folder ([`NormalizeURIInsideModelFolder`](../../Source/Render/GLTFImport.cpp#L618)), `cgltf_validate`, decode compressed buffer views ([`DecodeMeshoptViews`](../../Source/Render/GLTFMeshopt.h#L40)), then import.
- [`ImportParsed`](../../Source/Render/GLTFImport.cpp#L2317) imports samplers and materials, decodes images as one job each with [`ParallelFor`](../../Source/Jobs/JobSystem.h#L592) (each task writes only its own image and warning slot, so the result is identical with or without jobs; guide 3), and then converts primitives and instances.
- [`ImportPrimitive`](../../Source/Render/GLTFImport.cpp#L1578) reads accessors, computes normals if missing, and skips (with a warning) a primitive whose accessors cannot be read in full.
  An image larger than `MAX_DECODED_IMAGE_PIXELS` is refused from its header, before any pixel memory exists.
- The result, [`ModelAsset`](../../Source/Render/ModelAsset.h#L93), is vectors of plain records (primitives, materials, images, samplers, nodes, instances, lights).
  The model viewer's [`ViewerSetModel`](../../Source/Render/ModelViewer.cpp#L1710) uploads it into its own vertex and index buffers, textures and samplers, and makes its own material list and one draw per instance.
  [`CreateModelShowcase`](../../Source/Render/ModelShowcase.cpp#L509) is the path into the [mesh, material and instance tables](01-DODTablesAndHandles.md): a mesh per primitive and materials with the glTF factors plus image numbers; `UploadShowcaseTextures` (`ModelImages.cpp`) uploads the images and turns the numbers into bindless heap indices, so the stress scene samples the real textures on native Vulkan.
- The showcase textures have limits:
  every map uses the first UV set and ignores `KHR_texture_transform`; the normal map takes the vertex tangent when the mesh has one and rebuilds the frame from screen derivatives otherwise, and its blue channel is read; the textures show on the native Vulkan bindless path only, and a run with an environment (`--env`) is textured too when the `ForwardEnvironmentBindless` shader blobs exist, otherwise it draws the factors and logs a warning.
- The tests show each refusal as a test case: [`RequiredExtensionWeDoNotImplementIsAnError`](../../Source/Render/Tests/GLTFImportTests.cpp#L709), [`BrokenInputIsAnErrorNotACrash`](../../Source/Render/Tests/GLTFImportTests.cpp#L574), [`AccessorWhoseBufferHasNoDataSkipsThePrimitive`](../../Source/Render/Tests/GLTFImportTests.cpp#L752).

### MaterialX

- [`ReadDocument`](../../Source/Material/MaterialXDocument.h#L68) is the boundary with the library.
  The library parses (text longer than 16 MiB is refused first), upgrades older versions to 1.39 and validates against the standard definitions; its exceptions are caught in one file and turned into report messages.
  What comes out is a [`Document`](../../Source/Material/MaterialXDocument.h#L56): one [`Element`](../../Source/Material/MaterialXDocument.h#L45) row per XML element, parents before children, which the debugger shows as plain rows.
- [`ImportMaterialX`](../../Source/Material/MaterialXImport.cpp#L2791) reads only that table and maps standard nodes and the `open_pbr_surface` surface node to the node catalogue (`standard_surface` and `gltf_pbr` are read too).
  Every node, input or value without an equivalent adds a warning to the [`Report`](../../Source/Material/MaterialX.h#L78); nothing is dropped silently.
- [`MaterialDescription`](../../Source/Material/MaterialX.h#L58) is the one shape shared by the editor document, a bare graph and files, so import, export and the command line tool take one path.
  [`BuildGraph`](../../Source/Material/MaterialX.h#L186) makes a `graph::Graph` from it (an out-of-range link is an error, never an out-of-range read), and [`DescribeGraph`](../../Source/Material/MaterialX.h#L173) goes the other way.
- [`ExportMaterialX`](../../Source/Material/MaterialX.h#L107) writes it back, converting types and warning for nodes that MaterialX has no name for.
- The editor calls it from [`ImportMaterialXText`](../../Source/Editor/MaterialXFile.cpp#L68), whose messages go to the log panel.
- The tests:
  [`ImportsOpenPbrFixture`](../../Source/Material/Tests/MaterialXTests.cpp#L757) reads a fixture from `Source/Material/Tests/Mtlx`, and `SampleRoundTripsAndEvaluatesTheSame` exports, re-imports, and checks that the two descriptions are equivalent and evaluate to the same surface.

## Try it

- Import a glTF whose `extensionsRequired` lists `KHR_draco_mesh_compression`; read the error message.
- Put `"../secret.bin"` in a buffer URI of a test model and watch the importer refuse it.
- Run the material tests and read the warnings `PrintReport` prints for a fixture that uses a node PrismLab does not have.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L963` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g Source/Render/GLTFImport.cpp:963` from the repository root.
- A header line `// Guide: Docs/Learn/06-AssetImport.md` is a plain path: copy it into `Ctrl+P`.
- `python -I Tools/CheckRepository.py --rule links` checks the targets and line numbers of the links in the guides, and that a link on a code name still finds it.

## Where next

The [index of the guides](README.md) lists them in reading order, and [Docs/ARCHITECTURE.md](../ARCHITECTURE.md) has the layer rules that tie the modules together.
