# Release notes

## PrismLab 1.0.0

The first public release: a node-based OpenPBR material and scene editor, a glTF 2.0 renderer and the C++20 engine below them.
[The top-level README](../README.md) says what it is and how to start it; [PLATFORM_STATUS.md](PLATFORM_STATUS.md) says what has been built and run on each platform.

### What is in it

- **Editor:** node canvas, searchable node library, inspector, branching undo with a History panel, scene outliner, model viewer, guided tours and headless screenshots.
- **Materials:** graphs compile live to HLSL (DXIL and SPIR-V), and MaterialX 1.39 files import and export.
- **Renderer:** native Vulkan 1.3 or SDL GPU (Direct3D 12 and Vulkan), a frame graph with automatic barriers, image-based lighting, and culling on the CPU or the GPU.
- **Engine:** caller-supplied allocators, generational handles, a work-stealing job system and compile-time reflection.
- **Tools:** the code generator, the formatter with its VS Code extension, the lint program, and one script that builds the project and runs its tests.

### Faults corrected before this release

The last test round combined reading the code, damaged and random input files, random graphs and edits, long runs, forced loss of the graphics device, and runs on a phone.
Where a test can show a fault, the fix has a test that fails without it.
These are the ones a user would notice most.

#### Saving and recovery

- Unsaved edits go to a recovery copy before Android closes the app in the background, before Windows shuts down or signs out, when a Linux terminal closes, and when the graphics device is lost.
  The next start offers it, also when the file was saved again since.
- Scene edits in the Outliner have an autosave, like material graphs.
- Save asks before it replaces a file that another program changed, and refuses to write a file that Open would not read.
- Saving through a symbolic link keeps the link (tested on Linux), and a read-only file stays as it is.
- The saved undo history survives large documents and unusual numbers, and a damaged undo file is refused.
- Two open editors no longer overwrite each other's preferences and recent files.
- Bundled examples, recent files and models ask before they replace unsaved work.

#### Damaged and unusual files

- Damaged glTF, PNG, JPEG, HDR, EXR and undo files are refused with a reason; they no longer end the program, read outside their memory or reserve gigabytes.
- Healthy tiled and PIZ-compressed EXR files load with the right pixels.
- Files and folders with names outside ASCII, and paths near the Windows length limit, open and save in the editor and in the command-line tools.
- Running out of memory during an import cancels the import; the editor stays open.

#### Pictures

- Faults in the light and the order of glass, blended surfaces, light ranges, mirrored parts and unevenly scaled parts are corrected.
- Models without normals are shaded flat, as glTF asks.
- Bloom keeps its strength at low exposure, and invalid values (NaN) no longer turn a picture black.
- The 3D previews show the opacity of a material.
- The interface, the previews and the model viewer come back after a graphics driver reset, with the culling choice kept.

#### Materials and MaterialX

- MaterialX import uses the standard's own defaults, reads sRGB and linear Rec. 709 colours, and warns about what it leaves out.
- MaterialX export follows bypassed nodes, and warns about frames and about nodes it cannot write.
- The HLSL that the command line writes declares every texture it reads, and an old shader never receives the values of a newer graph.
- Errors are named once, at the node that causes them, and disappear when the graph compiles again.

#### Editing

- Undo restores links, the order of siblings and the selection.
- Losing the focus, or pressing a key, during a drag no longer moves or changes other nodes.
- Delete and X leave the graph alone while another panel holds the selection.
- Typed values stay inside their ranges, and holding an arrow key makes one undo step.
- For phones, a tap selects, two close taps are a double click, and the Back key closes an open window before it quits.
- On a phone the interface starts at a size that fits the screen, a graph opens with all its nodes in view, and long menus scroll by finger.
- At a UI scale of 200 percent and more, all sizes follow the scale.
- Frame rates and times change twice a second, so they can be read; the graphs still show every frame.

#### Building and tools

- PrismLab builds from a ZIP download, and without the Vulkan SDK, with the documented steps.
- The Android script can download the parts of Gradle that a new computer lacks.
- `Metagen --check` notices an edited generated file, and `Format.py --check` changes nothing.
- Command-line options that cannot work say why and return an error code.
- The release archives name their version and carry the licences of the libraries and fonts built into them.

### Known limits

- The packaged editor is for Windows x64, Android and OpenHarmony x86_64; on Linux, build it from source.
  The Android and OpenHarmony packages carry a development signature. The OpenHarmony package has run only in the emulator, and there is none for OpenHarmony on Arm.
- Linux is tested only in WSL and without a graphics processor; the editor has not run on a native Linux desktop.
- On Linux, scrolling with two fingers on a touchpad zooms the graph instead of moving it, and a touchpad pinch does nothing. The mouse and the mini-map work.
- On the PC, pictures are compared on one graphics card, an NVIDIA GeForce RTX 4070.
- On the phone, touch is tested only with simulated input.
- HarmonyOS phones and Adreno graphics processors are not tested; macOS and iOS have never been built.
- The material output has seven of the OpenPBR inputs: base colour, metalness, roughness, index of refraction, emission colour, normal and opacity.
  In the 3D previews a see-through material casts no shadow, and some back layers inside one see-through mesh are not shown.
- The renderer shows no skins and no animation, does not show glass behind glass, and sorts blended surfaces per object.
- The lights of a glTF file stay as the file sets them: hiding or moving their node in the Outliner does not change them.
- In a small window the Graph is narrow. Enlarge the window, or drag the border of the panel beside it.
- A new checker texture node shows one flat colour until a texture coordinate node is connected to its `uv` input.
- A file name typed without its ending gets `.prismdoc`, except when a file of that name exists already: then the new file is saved without the ending, and the Open window does not list it. Type the ending, or type the full name in the Open window.
- On a drive that cannot swap two files in one step (FAT, some network shares), a change that another program writes at the same moment as a save can be lost.
- A number that is typed but not confirmed with Enter is lost when Windows or Android ends the program by force.
- MaterialX files keep no frames, card widths or collapsed cards; a scene file does. Pictures that a MaterialX file names are not loaded.

Measured build times, memory and frame times are in [PERFORMANCE.md](PERFORMANCE.md).
