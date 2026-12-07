# Writing a guided tour

A tour walks a newcomer through the editor one step at a time.
Each step shows a short text and can edit the document, for example add a node or connect two nodes.
It can also outline the panel or node it talks about.
A tour is a JSON file; no code is needed to write one.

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

Undo and the History panel are explained in [Engine/Undo](../Engine/Undo/README.md).

## A small example

```json
{
  "m_Version": 1,
  "m_Name": "Two nodes",
  "m_Description": "Add a value and feed it into a surface.",
  "m_Scene": "empty",
  "m_Steps": [
    { "m_Title": "A number", "m_Text": "Value makes a constant.", "m_Command": "ADD_NODE",
      "m_NodeType": "Value", "m_Position": [0, 0], "m_Highlight": "library" },
    { "m_Title": "A surface", "m_Text": "Principled BSDF describes the surface.", "m_Command": "ADD_NODE",
      "m_NodeType": "Principled BSDF", "m_Position": [300, 0], "m_Highlight": "node:1" },
    { "m_Title": "A link", "m_Text": "The value now drives the roughness.", "m_Command": "CONNECT",
      "m_Node": 0, "m_Output": "Value", "m_ToNode": 1, "m_Input": "Roughness", "m_Highlight": "node:1" }
  ]
}
```

Nodes are numbered in the order the tour adds them, starting at 0: here `Value` is node 0 and `Principled BSDF` is node 1.
Sockets are named as on the node card (`"Base Color"`, `"Roughness"`).
Node types are named as in the Library (`"Noise Texture"`).

## The file

The file is the reflected struct `editor::TourFile` ([Source/Editor/Tour.h](../Source/Editor/Tour.h)).
It is read by the same JSON reader as documents and settings: unknown keys are skipped, and a missing key keeps its default.

| Key | Meaning |
|---|---|
| `m_Version` | 1. A file with a newer version is refused. |
| `m_Name` | Shown in the tour window and the log. |
| `m_Description` | Shown before the first step. |
| `m_Scene` | The demo scene the fresh document starts from: `empty`, `material`, `showcase`, `stress`, `pbr`. |
| `m_Steps` | The steps, in order. |

A step:

| Key | Used by | Meaning |
|---|---|---|
| `m_Title`, `m_Text` | every step | The heading and the text of the step. |
| `m_Command` | every step | What Next does; see the next table. Default `NONE`. |
| `m_NodeType` | `ADD_NODE` | Library name of the node. |
| `m_Position` | `ADD_NODE`, `MOVE_NODE` | Canvas position of the new node, or the offset of a move. |
| `m_Node` | `CONNECT`, `SET_VALUE`, `MOVE_NODE`, `SET_ACTIVE` | Tour node number. |
| `m_Output` | `CONNECT` | Output socket of `m_Node`. |
| `m_ToNode`, `m_Input` | `CONNECT` | Node and input socket the link goes into. |
| `m_Input`, `m_Value` | `SET_VALUE` | Input socket of `m_Node` and its new value. |
| `m_TourStep` | `JUMP_TO_STEP` | Index of an earlier step whose result to return to. |
| `m_Highlight` | every step | What to outline; see below. Empty: nothing. |

Commands:

| `m_Command` | What it does |
|---|---|
| `NONE` | Nothing: a text-only step. |
| `ADD_NODE` | Adds a node of `m_NodeType` at `m_Position`. |
| `CONNECT` | Links `m_Output` of `m_Node` to `m_Input` of `m_ToNode`. An input takes one link, so a new link replaces the old one. |
| `SET_VALUE` | Sets the value of an unlinked input. |
| `MOVE_NODE` | Moves a node by `m_Position`. |
| `SET_ACTIVE` | Makes a node the active one, so the Inspector shows its settings. |
| `UNDO` | One undo, like Ctrl+Z. |
| `REDO` | One redo down the branch that was undone last, like Ctrl+Shift+Z. |
| `JUMP_TO_STEP` | Returns to the state right after step `m_TourStep`, even when it is on another branch of the history. |

Highlight targets: `library`, `inspector`, `history`, `canvas`, `viewport`, `log`, `outliner`, `menu` (the menu bar), or `node:N` for tour node N.
A highlighted `history`, `inspector` or `library` panel that is a hidden tab is brought to the front when the step is shown.

## Checks

The file is checked when it is read, and the editor's log names the first problem with its step number:

- every `m_Node` and `m_ToNode` names a node an earlier step added;
- every `m_TourStep` names an earlier step;
- the version is not newer than the editor's.

Names of node types and sockets are checked when Next runs the step.
A wrong name shows "This step could not run: ..." in the tour window and leaves the document as it was.

## Where tours live

- Bundled tours are in [Source/Editor/Tours](../Source/Editor/Tours).
  The build copies them next to the editor executable (`<exe folder>/tours/`), the way it copies the fonts.
- [node_editor_basics.tour.json](../Source/Editor/Tours/node_editor_basics.tour.json) builds a small material.
  It then undoes a value, makes a second branch and jumps back between the two.
- To add a tour to the Help menu, add a `menuItem` in `DrawMenuBar` ([Workspace.cpp](../Source/Editor/Workspace.cpp)), as `START_TOUR` does for the basics tour, with a command that calls `StartTourFromPath`.

## Testing a tour

[Source/Editor/Tests/HistoryTourTests.cpp](../Source/Editor/Tests/HistoryTourTests.cpp) plays the bundled tour headless on both document backends.
It checks:

- the node and link counts;
- the values after the undo, branch and jump steps;
- that Back and then Next replay the same states.

A new tour can be checked the same way: read it with `ReadTourFile`, then call `StartTour`, `BeginTour` on a fresh document and `TourNext` until it finishes.

To see a step without clicking, render it headless:

```
build/<preset>/bin/<config>/prismlab_editor --tour Source/Editor/Tours/node_editor_basics.tour.json --tour-steps 11 --open history --screenshot tour.png --size 1600x900
```

## Recording a tour

With an existing editor executable, create an empty output directory and run:

```powershell
New-Item -ItemType Directory -Force tour-frames
<editor-executable> --tour Source/Editor/Tours/node_editor_basics.tour.json --tour-frames tour-frames/frame-
python -I Tools/encode_tour.py tour-frames/frame- tour.mp4
```

The editor runs headless, writes `frame-000001.png` onwards, and advances one step every 120 frames.
The encoder requires `ffmpeg` on PATH and uses 60 frames per second. Use a fresh directory for each
recording; existing files are overwritten and leftover frames from a longer run would be included.
The frame prefix cannot be combined with another scripted mode, an explicit renderer, or `--tour-steps`.
