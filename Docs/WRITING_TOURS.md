# Writing a guided tour

A tour walks a newcomer through the editor one step at a time.
Each step shows a short text and can edit the document, for example add a node or connect two nodes.
It can also outline the panel or node it talks about.
A tour is a JSON file; no code is needed to write one.
This page is for anyone who wants to play a tour, write a new one or record one as a video.

## Contents

- [How a tour plays](#how-a-tour-plays)
- [A small example](#a-small-example)
- [The file](#the-file)
- [Pointer commands](#pointer-commands)
- [Checks](#checks)
- [Where tours live](#where-tours-live)
- [Testing a tour](#testing-a-tour)
- [Recording a tour](#recording-a-tour)

## How a tour plays

![The basics tour at step 11: the tour window top right, the History panel outlined, with the new branch in a second column](Screenshots/history_tour.png)

```
 Start ──► step 0 ──► step 1 ──► step 2 ──► ...      Next = do the step's command, show its text
       ◄──        ◄──        ◄──                     Back = return to the state before the step
```

- **Help > Tours** starts a bundled tour; `--app.tour-path=my.tour.json` (short: `--tour my.tour.json`) starts any tour file.
- The tour opens a **fresh document** made from the scene the tour names.
  If the open document has unsaved changes, the editor first asks: *Save first*, *Discard and start*, or *Cancel*.
- **Next** runs the step's command as an ordinary edit, so it lands in the undo history like any other.
  **Back** jumps to the state the step started from.
  Going forward again after Back redoes the same states; it does not add new ones.
- If you edit the graph between steps, the tour notices and offers **Return to the tour**.
  Your edits stay in the History panel as a branch, so nothing you did is lost.

Undo and the History panel are explained in [Source/Undo](Modules/Undo.md).

## A small example

```json
{
  "m_Version": 1,
  "m_Name": "Two nodes",
  "m_Description": "Add a value and feed it into a surface.",
  "m_Scene": "material_empty",
  "m_Steps": [
    { "m_Title": "A number", "m_Text": "Value makes a constant.", "m_Command": "ADD_NODE",
      "m_NodeType": "Value", "m_Position": [0, 0], "m_Highlight": "library" },
    { "m_Title": "A surface", "m_Text": "OpenPbrSurface describes the surface.", "m_Command": "ADD_NODE",
      "m_NodeType": "OpenPbrSurface", "m_Position": [300, 0], "m_Highlight": "node:1" },
    { "m_Title": "A link", "m_Text": "The value now drives the roughness.", "m_Command": "CONNECT",
      "m_Node": 0, "m_Output": "value", "m_ToNode": 1, "m_Input": "specular_roughness", "m_Highlight": "node:1" }
  ]
}
```

Nodes are numbered in the order the tour adds them, starting at 0: here `Value` is node 0 and `OpenPbrSurface` is node 1.
Node types are named as in the Library (`"CheckerTexture"`, `"OpenPbrSurface"`).
Sockets are named as on the node card (`"uv"`, `"color"`, `"specular_roughness"`).

## The file

The file is the reflected struct `editor::TourFile` ([Source/Editor/Tour.h](../Source/Editor/Tour.h)).
It is read by the same JSON reader as documents and settings: unknown keys are skipped, and a missing key keeps its default.

| Key | Meaning |
|---|---|
| `m_Version` | 1, or 2 for a tour with [pointer commands](#pointer-commands). A file with a newer version is refused. |
| `m_Name` | Shown in the tour window and the log. |
| `m_Description` | Shown before the first step. |
| `m_Scene` | The demo scene the fresh document starts from; default `empty`. The bundled tours use `material_empty` (an empty material graph), `pbr` and `stress`; the names of `--scene` work too ([RUNNING.md](RUNNING.md#the-editor)). |
| `m_Steps` | The steps, in order. |

A step:

| Key | Used by | Meaning |
|---|---|---|
| `m_Title`, `m_Text` | every step | The heading and the text of the step. |
| `m_Command` | every step | What Next does; see the next table and [Pointer commands](#pointer-commands). Default `NONE`. |
| `m_NodeType` | `ADD_NODE` | Library name of the node. |
| `m_Position` | `ADD_NODE`, `MOVE_NODE` | Canvas position of the new node, or the offset of a move. |
| `m_Node` | `CONNECT`, `SET_VALUE`, `MOVE_NODE`, `SET_ACTIVE` | Tour node number. |
| `m_Output` | `CONNECT` | Output socket of `m_Node`. |
| `m_ToNode`, `m_Input` | `CONNECT` | Node and input socket the link goes into. |
| `m_Input` | `SET_VALUE` | Input socket of `m_Node`. |
| `m_ValueType` | `SET_VALUE` | The type of the value: `FLOAT` (default), `INT`, `BOOL`, `VECTOR2`, `VECTOR3` or `COLOR3`. It must be the input's type. |
| `m_Value` | `SET_VALUE` | The number of a `FLOAT`, `INT` (a whole number) or `BOOL` (0 or 1). |
| `m_Vector` | `SET_VALUE` | The components of a `VECTOR2` or `VECTOR3`, or the linear `r, g, b` of a `COLOR3`, for example `[0.92, 0.50, 0.30]`. |
| `m_TourStep` | `JUMP_TO_STEP` | Index of an earlier step whose result to return to. |
| `m_Highlight` | every step | What to outline; see below. Empty: nothing. |
| `m_OpenPanel` | every step | A panel to open in a given mode when the step is shown; see below. Empty: nothing. |

Commands:

| `m_Command` | What it does |
|---|---|
| `NONE` | Nothing: a text-only step. |
| `ADD_NODE` | Adds a node of `m_NodeType` at `m_Position`. |
| `CONNECT` | Links `m_Output` of `m_Node` to `m_Input` of `m_ToNode`. An input takes one link, so a new link replaces the old one. |
| `SET_VALUE` | Sets the value of an unlinked input through the document's own edits. A colour is one undo step; a vector is one undo step per component. A type the input does not take is refused. |
| `MOVE_NODE` | Moves a node by `m_Position`. |
| `SET_ACTIVE` | Makes a node the active one, so the Inspector shows its settings. |
| `UNDO` | One undo, like Ctrl+Z. |
| `REDO` | One redo down the branch that was undone last, like Ctrl+Shift+Z. |
| `JUMP_TO_STEP` | Returns to the state right after step `m_TourStep`, even when it is on another branch of the history. |

Highlight targets:
`library`, `inspector`, `history`, `canvas`, `viewport`, `log`, `outliner`, `model_viewer`, `frame_graph`, `stress` (the Renderer Stress panel), `menu` (the menu bar), or `node:N` for tour node N.
A highlighted panel that is a hidden tab is brought to the front when the step is shown (every target except `canvas` and `menu`).
The list is `TOUR_PANEL_TARGETS` in [Tour.h](../Source/Editor/Tour.h).

Panel setups (`m_OpenPanel`), a subset of the names of `--open`:
`framegraph`, `history`, `model-viewer` (the model's own materials), `model-viewer-graph` (the open material graph on the model), `stress` (the top-down map), `stress-3d` (the renderer's picture in the panel) and `stress-viewport` (also in the Viewport).
A setup is view state, not an edit of the document: it is applied each time its step is shown, by Next or by Back, and it is not undone when you go back past it.

## Pointer commands

A pointer command shows how a hand would do it.
While its step is shown, a drawn pointer moves to a control and clicks, drags or types there.
It feeds the editor's own input only; the mouse and keyboard of the computer stay yours.

| `m_Command` | What the pointer does |
|---|---|
| `MOVE_POINTER` | Moves to `m_Target`. |
| `CLICK`, `DOUBLE_CLICK` | Moves to `m_Target` and clicks `m_Button` once or twice. |
| `DRAG` | Holds `m_Button` at `m_Target`, moves to `m_DragTarget`, or by `m_DragOffset` when that is empty, and releases. |
| `WHEEL` | Turns the wheel over `m_Target` by `m_Wheel` notches. |
| `TYPE_TEXT` | Clicks `m_Target` when one is named, then types `m_TypedText` into the field that has the keyboard. |
| `PRESS_KEY` | Clicks `m_Target` when one is named, then presses `m_Key`. |
| `RUN_COMMAND` | Opens the command palette, types `m_TypedText` (the name of a command) and presses Enter. |

| Key | Meaning |
|---|---|
| `m_Target` | The control to go to; see below. |
| `m_DragTarget`, `m_DragOffset` | Where a `DRAG` ends: another target, or `[x, y]` pixels from its start at UI scale 1. |
| `m_Button` | `LEFT` (default), `RIGHT` or `MIDDLE`. |
| `m_Modifiers` | Keys held meanwhile: `Ctrl`, `Shift`, `Alt`, joined by `+` (`"Ctrl+Shift"`). |
| `m_Key` | The key of `PRESS_KEY`, or a key held during a click, drag or wheel turn (`"Space"` for Space+drag); named as Dear ImGui names it, for example `"Enter"`, `"F2"` or `"Z"`. |
| `m_TypedText` | The text of `TYPE_TEXT`, or the command of `RUN_COMMAND`. |
| `m_HoldFrames` | Frames the button or key stays down. |
| `m_Wheel` | `[across, up]` notches. |
| `m_Pause` | Frames the pointer stands still after the command. |
| `m_Expect` | A target that should be on screen afterwards; when it is not, the Log says so and the tour goes on. |

A target is one of these:

- a control by its name in [EDITOR_FEATURES.md](EDITOR_FEATURES.md), written `<source file>/<call>/<label>`, for example `ModelViewerPanel/SliderFloat/Exposure`.
  When several controls share a name, `/item:N` at its end picks one, counted from 0;
- `node:N`, `socket:N:name` or `value:N:name`: tour node N, one of its sockets, or the value field of an input (a card that is zoomed out below 35 percent, at a UI scale of 1, shows no values, and the step then ends with `the widget is not in view`);
- `frame:N` (a frame of the graph), `canvas:centre`, or `panel:NAME` with a name of the highlight list;
- `window:TITLE` or `close:TITLE`: a window, or its close button.

`A > B > C` clicks A and B before it goes to C, for a menu and its submenus (up to 6 controls):

```json
{ "m_Title": "The grid", "m_Text": "The View menu turns the grid off.", "m_Command": "CLICK",
  "m_Target": "Workspace/BeginMenu/View > Workspace/MenuItem/Grid" }
```

## Checks

The file is checked when it is read, and the editor's log names the first problem with its step number:

- every `m_Node` and `m_ToNode` names a node an earlier step added;
- every `m_TourStep` names an earlier step;
- an `INT` value is a whole number, a `BOOL` value is 0 or 1, and every value is a finite number;
- every `m_Highlight` is a panel target or a `node:N` that this or an earlier step added;
- every `m_OpenPanel` is a panel setup;
- a pointer command has the target, text or key it needs, its keys and modifiers are known names, and a target that names a tour node or a panel names one that exists;
- the version is not newer than the editor's.

Names of node types and sockets are checked when Next runs the step.
A wrong name shows "This step could not run: ..." in the tour window and leaves the document as it was.
The name of a control is looked up while the step plays; when it is not found, the Log says so and the tour goes on.

## Where tours live

- Bundled tours are in [Source/Editor/Tours](../Source/Editor/Tours).
  The build copies them next to the editor executable (`<exe folder>/tours/`), the way it copies the fonts.
- Help > Tours lists the tours of `BUNDLED_TOURS` in [Tour.h](../Source/Editor/Tour.h):
  - [node_editor_basics.tour.json](../Source/Editor/Tours/node_editor_basics.tour.json) builds a small material.
    It then undoes a value, makes a second branch and jumps back between the two.
  - [brushed_copper_pbr.tour.json](../Source/Editor/Tours/brushed_copper_pbr.tour.json) builds the material of [Examples/01_brushed_copper.mtlx](../Examples/01_brushed_copper.mtlx) from an empty graph, with typed colour and float values.
  - [clearcoat_carpaint_pbr.tour.json](../Source/Editor/Tours/clearcoat_carpaint_pbr.tour.json), [emissive_energy_core_pbr.tour.json](../Source/Editor/Tours/emissive_energy_core_pbr.tour.json), [matte_ceramic_pbr.tour.json](../Source/Editor/Tours/matte_ceramic_pbr.tour.json) and [procedural_anodized_metal_pbr.tour.json](../Source/Editor/Tours/procedural_anodized_metal_pbr.tour.json) build [Examples/02](../Examples/02_clearcoat_carpaint.mtlx) to [Examples/05](../Examples/05_procedural_anodized_metal.mtlx) the same way.
  - [model_viewer_and_outliner.tour.json](../Source/Editor/Tours/model_viewer_and_outliner.tour.json) walks through the Model Viewer (models, environments, lights, shadows), the Outliner and the Frame Graph.
  - [stress_and_frame_graph.tour.json](../Source/Editor/Tours/stress_and_frame_graph.tour.json) shows the 200-node graph, the Renderer Stress panel with its map and 3D picture, and the Frame Graph.
  - [complete_feature_showcase.tour.json](../Source/Editor/Tours/complete_feature_showcase.tour.json) visits every editor panel (Library, Outliner, Inspector, Viewport, Log, Frame Graph, Renderer Stress, Model Viewer, History) and the graph features: nodes, sockets, typed float and colour values, frames, bypass, copy and paste, and a branching undo tree.
  - [all_features.tour.json](../Source/Editor/Tours/all_features.tour.json) (Help > Tours > Editor graph features) uses every graph command in 16 steps: adding, connecting, setting a value, making a node active, moving, undo, redo, a history branch and a jump between states.
- To add a tour to the Help menu, add a row to `BUNDLED_TOURS`; the menu and the tests pick it up.

## Testing a tour

[Source/Editor/Tests/HistoryTourTests.cpp](../Source/Editor/Tests/HistoryTourTests.cpp) plays every tour of `BUNDLED_TOURS` to its end and back in headless editor frames, with no error and no error line in the log, and checks that each panel setup is applied and each highlighted panel is brought to the front.
It checks that each example tour (01 to 05) builds the same nodes, links and input values as its imported example, compiles with no errors and leaves no two node cards overlapping.
For the basics tour, on both document backends, it checks:

- the node and link counts;
- the values after the undo, branch and jump steps;
- that Back and then Next replay the same states.

A new tour can be checked the same way:
read it with `ReadTourFile`, then call `StartTour`, `BeginTour` on a fresh document and `TourNext` until it finishes.

To see a step without clicking, render it headless (`--tour-steps` applies the commands to the graph at once; a pointer command of an earlier step is not played, so record a tour with pointer steps instead):

```powershell
build/<preset>/bin/<config>/prismlab_editor --tour Source/Editor/Tours/node_editor_basics.tour.json --tour-steps 11 --open history --screenshot tour.png --size 1600x900
```

## Recording a tour

With an existing editor executable, create an empty output directory and run:

```powershell
New-Item -ItemType Directory -Force tour-frames
<editor-executable> --tour Source/Editor/Tours/node_editor_basics.tour.json --tour-frames tour-frames/frame-
python -I Tools/EncodeTour.py tour-frames/frame- tour.mp4
```

The editor runs headless, writes `frame-000001.png` onwards, and advances one step every 120 frames.
The encoder requires `ffmpeg` on PATH and uses 60 frames per second.
Use a fresh directory for each
recording; existing files are overwritten and leftover frames from a longer run would be included.
The frame prefix cannot be combined with another scripted mode or `--tour-steps`.
A step that ends the tour, such as the command `File: New document`, ends the recording with exit code 1.
For a crisp 4K recording add `--size 3840x2160 --ui-scale 2 --renderer gpu`: MSDF node-graph text and panel-sized GPU pictures.
To record what the native Vulkan renderer draws, add `--renderer vulkan-native` (the window stays hidden; it needs a Vulkan 1.3 device and
a surface whose swapchain images can be copied, and exits with code 77 without one).
The renderer copies each frame into a buffer of its frame slot while it draws it and reads the buffer two frames later, when the slot's
fence has signalled, so the recording never waits for the GPU; the files are numbered and written as with the other renderers.
`--renderer auto` records with native Vulkan when it starts and with an SDL renderer when it does not.
