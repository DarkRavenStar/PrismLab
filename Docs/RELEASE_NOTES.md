# Release notes

## PrismLab 1.0.0

The first public release: a node-based OpenPBR material and scene editor, a glTF 2.0 renderer and the C++20 engine below them.
Start with the [README](../README.md) or the [videos](Videos.md); [PLATFORM_STATUS.md](PLATFORM_STATUS.md) lists what runs on which platform.

### What is in it

- **Editor:** node canvas, searchable node library, inspector, branching undo with a History panel, scene outliner, model viewer, guided tours and headless screenshots.
- **Materials:** graphs compile live to HLSL (DXIL and SPIR-V), and MaterialX 1.39 files import and export.
- **Renderer:** native Vulkan 1.3 or SDL GPU (Direct3D 12 and Vulkan), a frame graph with automatic barriers, image-based lighting, and culling on the CPU or the GPU.
- **Engine:** caller-supplied allocators, generational handles, a work-stealing job system and compile-time reflection.
- **Tools:** the code generator, the formatter with its VS Code extension, the lint program, and one script that builds the project and runs its tests.

### Files and recovery

- Unsaved edits go to a recovery copy every few minutes, and also when Android closes the app in the background, Windows shuts down or signs out, a Linux terminal closes or the graphics device is lost.
  The next start offers the copy.
- Save asks before it replaces a file that another program changed.
  It refuses to write a file that Open would not read, and it leaves a read-only file alone.
- The undo history is saved beside the document and comes back with it.
- Damaged glTF, PNG, JPEG, HDR, EXR and undo files are refused with a reason.
- File and folder names can use any language, and paths can be close to the length limit of Windows.
- Two editors can be open at the same time and share the preferences and the list of recent files.

### Rendering

- The renderer handles glass, blended surfaces, mirrored and unevenly scaled parts, clearcoat and tiled or PIZ-compressed EXR environments.
- Models without normals are shaded flat, as glTF asks.
- After a graphics driver reset the interface, the previews and the model viewer come back.

### MaterialX

- Import uses the defaults of the MaterialX standard, reads sRGB and linear Rec. 709 colours, and warns about what it leaves out.
- Export follows bypassed nodes, and warns about frames and about nodes it cannot write.

### Phones and large displays

- A tap selects, two close taps are a double-click, a long press is a right click, and long menus scroll by finger.
- The interface starts at a size that fits the screen, and a graph opens with all its nodes in view.
- The UI scale goes up to 400 percent, and every size follows it.

### Building

- [Setup.bat](../Setup.bat) and [Setup.sh](../Setup.sh) install what the build needs, after asking, then build and start the editor.
- PrismLab builds from a ZIP download as well as from a clone, and without the Vulkan SDK (then without its shaders).
- The Android script can download the parts of Gradle that a new computer lacks.
- The release archives carry the licences of the libraries and fonts built into them.

### Known limits

- The packaged editor is for Windows x64, Android and OpenHarmony/HarmonyOS x86_64; on Linux, build it from source.
  The Android and OpenHarmony/HarmonyOS packages carry a development signature. The OpenHarmony/HarmonyOS package has run only in the emulator, and there is none for OpenHarmony/HarmonyOS on Arm.
- Linux is tested only in WSL and without a graphics processor; the editor has not run on a native Linux desktop.
- On Linux, scrolling with two fingers on a touchpad zooms the graph instead of moving it, and a touchpad pinch does nothing. The mouse and the mini-map work.
- On the PC, rendered pictures are checked on one graphics card only, an NVIDIA GeForce RTX 4070.
- On the phone, touch is tested only with simulated input.
- OpenHarmony/HarmonyOS phones and Adreno graphics processors are not tested; macOS and iOS have never been built.
- The material output has seven of the OpenPBR inputs: base colour, metalness, roughness, index of refraction, emission colour, normal and opacity.
  In the 3D previews a see-through material casts no shadow, and some back layers inside one see-through mesh are not shown.
- The renderer shows no skins and no animation, does not show glass behind glass, and sorts blended surfaces per object.
- The lights of a glTF file stay as the file sets them: hiding or moving their node in the Outliner does not change them.
- In a small window the Graph is narrow. Enlarge the window, or drag the border of the panel beside it.
- A new checker texture node shows one flat colour until a texture coordinate node is connected to its `uv` input.
- A file name typed without its ending gets `.prismdoc`. If a file of that name exists already, the new file is saved without the ending, and the Open window does not list it. Type the ending, or type the full name in the Open window.
- On a drive that cannot swap two files in one step (FAT, some network shares), a change that another program writes at the same moment as a save can be lost.
- A number that is typed but not confirmed with Enter is lost when Windows or Android ends the program by force.
- MaterialX files keep no frames, card widths or collapsed cards; a scene file does. Pictures that a MaterialX file names are not loaded.

Measured build times, memory and frame times are in [PERFORMANCE.md](PERFORMANCE.md).
