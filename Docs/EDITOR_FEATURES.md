# Editor shortcuts and commands

`F1` opens the list of keys and gestures in the editor, and `Ctrl+P` opens the command palette, which finds and runs any command by its name.

## Contents

- [Keyboard shortcuts and mouse gestures](#keyboard-shortcuts-and-mouse-gestures)
- [Touch and touchpad](#touch-and-touchpad)
- [Command palette](#command-palette)
- [More gestures](#more-gestures)

## Keyboard shortcuts and mouse gestures

Keys that belong to a command, such as `Ctrl+S`, are in the [command table](#command-palette).

### General

| Keys / gesture | Action |
| --- | --- |
| `Ctrl+P` | Command palette |
| `Ctrl+Y` | Redo |
| `Alt+F4` | Quit (not on phones) |
| `Up, Down, Enter` | Choose and run in a search popup |
| `Escape` | Close a popup |
| `Shift+drag a number` | Change it in ten times finer steps |
| `Double-click a number` | Type its value |
| `Ctrl+click a slider` | Type its value |

### Graph

| Keys / gesture | Action |
| --- | --- |
| `Ctrl+A` | Select all |
| `Alt+A` | Clear the selection |
| `Delete` | Delete the selected link, frames or nodes |
| `Ctrl+Backspace` | Delete and reconnect, like Ctrl+Delete |
| `Ctrl+D` | Duplicate the selected nodes |
| `Middle drag, Space+drag, right drag` | Pan the view |
| `Wheel` | Zoom |
| `Two-finger scroll` | Pan the view |
| `Touchpad pinch` | Zoom around the pointer |
| `Click or drag the minimap` | Move the view |
| `Click` | Select a node, a frame or a link |
| `Shift+click` | Add a node to the selection |
| `Ctrl+click` | Add or remove a node |
| `Ctrl+Shift+click` | Preview a node |
| `Drag empty space` | Box select |
| `Shift, Ctrl or Alt+box` | Add to, invert or remove from the selection |
| `Drag a node` | Move; onto a link to put it in |
| `Ctrl while moving` | Snap to the grid |
| `Alt while moving` | Do not put the node into a link |
| `Drag a socket` | Make a link |
| `Alt+click a link or socket` | Remove its links |
| `Escape or right click` | Cancel a left drag |
| `Right click` | Context menu; on a value field, reset it |
| `Double-click empty space` | Add a node |
| `Click a switch or colour` | Switch it, or open the colour picker |

### Outliner

| Keys / gesture | Action |
| --- | --- |
| `Ctrl+click` | Add or remove a node |
| `Double-click, F2` | Rename |
| `Drag onto a node` | Make it a child |
| `Right click` | Context menu |
| `Delete` | Delete the selected nodes |
| `Ctrl+Z` | Undo a scene edit |
| `Ctrl+Shift+Z, Ctrl+Y` | Redo a scene edit |

### Viewer

| Keys / gesture | Action |
| --- | --- |
| `Left drag` | Orbit the model |
| `Wheel` | Zoom |
| `Double-click` | Return to the first view |

## Touch and touchpad

| Gesture | Action |
| --- | --- |
| One-finger swipe up or down in a panel with more rows than room | Scroll the panel; the value under the finger stays as it is. A drag that starts sideways changes the value or moves the row |
| One-finger swipe up or down in a menu or popup taller than the screen | Scroll it; no item runs |
| Two-finger drag on the canvas | Pan the view (the finger centre acts as a middle-button drag) |
| Pinch on the canvas | Zoom around the fingers (about one wheel notch per 10 % change of the finger distance) |
| Touchpad two-finger scroll | Pan the view (Windows; on Linux it zooms) |
| Touchpad pinch | Zoom around the pointer (Windows) |
| Long press (500 ms) without moving | Same as a right click |

## Command palette

Open it with `Ctrl+P` (or **Help > Command palette...**), type words of a command name in any order and any case (`perf hud` finds *View: Toggle Performance HUD*), choose with `Up` / `Down`, run with `Enter`, close with `Escape`.

| Command | Shortcut | What it does |
| --- | --- | --- |
| Edit: Undo | `Ctrl+Z` | Take back the last edit of the open document (Ctrl+Z). |
| Edit: Redo | `Ctrl+Shift+Z` | Apply the edit that was undone last again (Ctrl+Shift+Z or Ctrl+Y). |
| Edit: Earlier state (any branch) | `Ctrl+Alt+Z` | Go to the state made before this one, on any undo branch (Ctrl+Alt+Z). |
| Edit: Later state (any branch) | `Ctrl+Alt+Shift+Z` | Go to the state made after this one, on any undo branch (Ctrl+Alt+Shift+Z). |
| View: History (undo tree) |  | Bring the History panel, which shows the undo tree, to the front. |
| Help: Tour - node editor basics |  | Start the guided tour that builds a graph step by step in a fresh document; asks first when yours has unsaved changes. |
| Help: Keyboard shortcuts | `F1` | List every key and mouse gesture of the editor (F1). |
| Node: Add node... | `Shift+A` | Search the node catalogue and add the chosen node to the graph (Shift+A). |
| Node: Delete selection | `X` | Remove the selected link, or the selected frames and nodes with their links (X or Delete). |
| Node: Delete and reconnect | `Ctrl+Delete` | Remove the selected nodes and link what fed them to what they fed, where the types fit (Ctrl+Delete or Ctrl+Backspace). |
| Edit: Cut nodes | `Ctrl+X` | Move the selected nodes, with the links among them, to the clipboard (Ctrl+X). |
| Edit: Copy nodes | `Ctrl+C` | Copy the selected nodes, with the links among them, to the clipboard (Ctrl+C). |
| Edit: Paste nodes | `Ctrl+V` | Add the copied nodes: at the pointer when it is over the graph, beside the originals otherwise (Ctrl+V). |
| Node: Duplicate selection | `Shift+D` | Copy the selected nodes, with the links among them, beside themselves; the clipboard stays as it is (Shift+D or Ctrl+D). |
| Node: Bypass selection | `M` | Bypass the selected nodes: the cards are dimmed and the compiled material passes each matching input through (M). |
| Node: Frame selection | `Ctrl+J` | Draw a new frame around the selected nodes (Ctrl+J). |
| Select: All | `A` | Select every node and frame of the graph (A or Ctrl+A). |
| View: Fit all | `Home` | Move and zoom the graph view to show every node and frame, at 100 percent zoom at most (Home). |
| View: Fit selection | `.` | Move and zoom the graph view to show the selected nodes, at 100 percent zoom at most (period key). |
| View: Toggle minimap |  | Show or hide the small map of the whole graph on the canvas. |
| View: Toggle grid |  | Show or hide the background grid of the canvas. |
| View: Reset Dock Layout |  | Put the panels back into the default dock layout. |
| Scene: Material (copper) |  | Replace the open document with the copper material graph; asks first when there are unsaved changes. |
| Scene: Stress (200 nodes) |  | Replace the open document with a 200-node test graph; asks first when there are unsaved changes. |
| Scene: Showcase (card states) |  | Replace the open document with a graph that shows the node card states; asks first when there are unsaved changes. |
| Scene: Empty |  | Replace the open document with an empty graph; asks first when there are unsaved changes. |
| File: Import MaterialX... |  | Open a MaterialX file (.mtlx) as a new material graph; what cannot be mapped is listed in the Log. |
| File: Export MaterialX... |  | Write the open material graph to a MaterialX file (.mtlx). |
| File: New document | `Ctrl+N` | Replace the open document with a new material graph (a surface and the output); asks first when there are unsaved changes (Ctrl+N). |
| File: Open document... | `Ctrl+O` | Open a saved material graph (.prismdoc); asks first when there are unsaved changes (Ctrl+O). |
| File: Save document | `Ctrl+S` | Save the open material graph to its file; the first save asks for a name. Other graphs cannot be saved (Ctrl+S). |
| File: Save document as... | `Ctrl+Shift+S` | Save the open material graph to another .prismdoc file, which Save then writes to (Ctrl+Shift+S). |
| Edit: Preferences |  | Open the preferences: idle power-save, Performance HUD, UI scale and autosave. |
| View: Toggle Idle Power-Save |  | Draw fewer frames while nothing changes (15, then about 4 per second), or the full rate always. |
| View: Toggle Performance HUD |  | Show or hide the live frame numbers over the node canvas. |
| View: Performance |  | Bring the Performance tab to the front: frame times, CPU and GPU time, draws, memory. |
| View: UI Scale Increase |  | Make the interface 25 % larger (at most 400 %). |
| View: UI Scale Decrease |  | Make the interface 25 % smaller (at least 50 %). |
| View: UI Scale Reset |  | Let the interface follow the scale of the display again. |

Nine more commands, `Help: Tour - <name>`, start a bundled guided tour in a fresh document and ask first when yours has unsaved changes.
The names are: brushed copper PBR material; glossy car paint PBR material; emissive energy core PBR material; matte ceramic PBR material; procedural anodized metal PBR material; model viewer, outliner and lights; renderer stress and Frame Graph; complete feature showcase; and editor graph features ([WRITING_TOURS.md](WRITING_TOURS.md#where-tours-live)). [Videos.md](Videos.md) shows the same lessons as videos.

## More gestures

These work too, but are not in the `F1` list.

- **Graph**
  - Drag the end of a link to move it to another socket, or drop it on empty canvas to remove it.
  - Drop a new link on empty canvas to search for a node that fits the socket.
  - Drag a number field to change its value.
  - Press the header of a frame to select the frame with its nodes, and drag to move them.
  - Hold a node, link or box near the edge of the canvas and the view follows.
  - The buttons in the bottom corner zoom and fit the view; **View > Zoom controls and status** hides them.
- **Library**
  - Click a node type to add it at the centre of the view, or drag it onto the graph.
  - Click a category to fold it.
- **Outliner**
  - Drag a row onto empty space to move it to the top level.
  - Click the check box of a row to show or hide the object.
- **Material preview**
  - Left drag turns the shape, middle drag moves it, the wheel zooms, and a double-click goes back to the first view.
- **Panels**
  - Drag the tab of a panel to move it, split the window or stack it with another panel. The layout is kept in `imgui.ini`; **View > Reset panel layout** restores the default.
  - `Tab`, the arrow keys, `Enter` and `Space` move through the controls of a panel, except in the graph.
- **Android and OpenHarmony/HarmonyOS**
  - The back key closes the top popup, then an open search, palette or Preferences window, and then asks to quit.
