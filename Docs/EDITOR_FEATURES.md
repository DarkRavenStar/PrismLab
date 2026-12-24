# Editor shortcuts, commands and feature coverage

This page lists the keys, mouse gestures, touch gestures, commands and controls of the editor and says which of them a test covers.
It is for anyone using the editor who wants to work without the menus, and for a contributor who wants to find an untested control or add a test.
The keys, gestures and commands are the ones the editor's own help lists (**Help > Keyboard shortcuts**, `F1`, and the command palette, `Ctrl+P`); a few more gestures exist in the editor and are [listed separately](#keys-and-gestures-outside-the-shortcuts-table).
Their sources are `Source/Editor/Shortcuts.cpp` (gestures) and the `COMMANDS` table in `Source/Editor/Workspace.cpp` (commands).

It lists the controls found in the source; it is not proof that every feature works.
In the tables, **Tested by** names the test that covers a row, or `none`.
In the lists, a checked entry names the test that covers it and an unchecked entry has no verified UI test mapping.
Dynamic labels, custom widgets, commands and controls implemented outside `Source/Editor` need a manual audit.
Backend tests alone do not prove a UI control.
A named test denotes existing coverage, not a passing result.

## Contents

- [Keyboard shortcuts and mouse gestures](#keyboard-shortcuts-and-mouse-gestures)
- [Touch and touchpad](#touch-and-touchpad)
- [Command palette](#command-palette)
- [Keys and gestures outside the shortcuts table](#keys-and-gestures-outside-the-shortcuts-table)
- [Controls found in editor source](#controls-found-in-editor-source)
- [Other existing interaction coverage](#other-existing-interaction-coverage)
- [Command-driven menu items](#command-driven-menu-items)
- [Runtime-generated menus and inspector controls](#runtime-generated-menus-and-inspector-controls)
- [Command-line options](#command-line-options)
- [Tour model](#tour-model)
- [Additional literal controls](#additional-literal-controls)

## Keyboard shortcuts and mouse gestures

These are the gesture rows in `Shortcuts.cpp`; command-defined shortcuts also require an audit.

### General

| Keys / gesture | Action | Tested by |
| --- | --- | --- |
| `Ctrl+P` | Command palette | `ControlPOpensAndEscapeClosesTheCommandPalette` |
| `Ctrl+Y` | Redo | `ControlYRedoesAGraphEdit` |
| `Alt+F4` | Quit (not on phones) | none |
| `Up, Down, Enter` | Choose and run in a search popup | none |
| `Escape` | Close a popup | none |
| `Shift+drag a number` | Change it in ten times finer steps | `Shift drags a field ten times finer and a field drag starts no box select` (SelfTest.cpp) |
| `Double-click a number` | Type its value | `double-click on a number types a value, Enter commits it` (SelfTest.cpp) |
| `Ctrl+click a slider` | Type its value | none |

### Graph

| Keys / gesture | Action | Tested by |
| --- | --- | --- |
| `Ctrl+A` | Select all | `A and Ctrl+A select every node` (SelfTest.cpp) |
| `Alt+A` | Clear the selection | `graph: Alt+A clears selection` (SelfTest.cpp) |
| `Delete` | Delete the selected link, frames or nodes | partly: node covered by `graph: Delete removes the selected node` (SelfTest.cpp); links and frames remain uncovered |
| `Ctrl+Backspace` | Delete and reconnect, like Ctrl+Delete | none |
| `Ctrl+D` | Duplicate the selected nodes | `graph: Ctrl+D duplicates the selected node` (SelfTest.cpp) |
| `Middle drag, Space+drag, right drag` | Pan the view | `UiMouseAndSpaceDragsPanWithoutOpeningTheContextMenu` |
| `Wheel` | Zoom | `wheel zooms at the cursor (the world point under it stays put)` (SelfTest.cpp) |
| `Two-finger scroll` | Pan the view | `UiATouchpadScrollPansBothAxesAndKeepsTheZoom` (wheel-pan input) |
| `Touchpad pinch` | Zoom around the pointer | none |
| `Click or drag the minimap` | Move the view | none |
| `Click` | Select a node, a frame or a link | none |
| `Shift+click` | Add a node to the selection | `Shift+click adds a node to the selection and never removes it` (SelfTest.cpp) |
| `Ctrl+click` | Add or remove a node | `Ctrl+click adds a node and takes a selected one out` (SelfTest.cpp) |
| `Ctrl+Shift+click` | Preview a node | `Ctrl+Shift+click makes a node the previewed one and keeps the selection` (SelfTest.cpp) |
| `Drag empty space` | Box select | `box select selects the nodes it touches` (SelfTest.cpp) |
| `Shift, Ctrl or Alt+box` | Add to, invert or remove from the selection | `Shift+drag adds the box to the selection; Ctrl+drag inverts the selection of what the box covers; Alt+drag removes the box from the selection` (SelfTest.cpp) |
| `Drag a node` | Move; onto a link to put it in | none |
| `Ctrl while moving` | Snap to the grid | `UiCtrlDuringADragPutsTheDraggedCardOnTheGrid` |
| `Alt while moving` | Do not put the node into a link | `UiAltHeldDuringANodeDragOnlyMovesTheNode`, `UiAltLetGoDuringANodeDragBringsTheInsertBack` |
| `Drag a socket` | Make a link | `dragging output to input connects compatible sockets` (SelfTest.cpp) |
| `Alt+click a link or socket` | Remove its links | `UiAnAltClickOnALinkRemovesIt`, `UiAnAltClickOnASocketRemovesAllItsLinksInOneFrame` |
| `Escape or right click` | Cancel a left drag | `UiEscapeCancelsANodeDrag`, `UiRightClickCancelsANodeDragAndOpensNoMenu` |
| `Right click` | Context menu; on a value field, reset it | partly: empty canvas request covered by `UiRightClickOnEmptyCanvasOpensAContextMenuWithoutPanning`; value-field reset covered by `right-click on a field resets it from the menu` (SelfTest.cpp) |
| `Double-click empty space` | Add a node | none |
| `Click a switch or colour` | Switch it, or open the colour picker | `clicking a bool field toggles it, undo restores; clicking a colour field opens the picker that changes the colour` (SelfTest.cpp) |

### Outliner

| Keys / gesture | Action | Tested by |
| --- | --- | --- |
| `Ctrl+click` | Add or remove a node | `outliner: ctrl-click adds a row to the selection` (SelfTest.cpp) |
| `Double-click, F2` | Rename | none |
| `Drag onto a node` | Make it a child | `outliner: dragging a row onto another reparents it (second undo step)` (SelfTest.cpp) |
| `Right click` | Context menu | none |
| `Delete` | Delete the selected nodes | none |
| `Ctrl+Z` | Undo a scene edit | `outliner: Ctrl+Z with the outliner focused undoes the scene only, not the material graph` (SelfTest.cpp) |
| `Ctrl+Shift+Z, Ctrl+Y` | Redo a scene edit | `outliner: Ctrl+Y redoes the scene rename`; `outliner: Ctrl+Shift+Z redoes the scene rename` (SelfTest.cpp) |

### Viewer

| Keys / gesture | Action | Tested by |
| --- | --- | --- |
| `Left drag` | Orbit the model | ModelViewerPictureDragOrbitsAndKeepsTheWindow |
| `Wheel` | Zoom | ModelViewerPictureWheelZoomsWithoutScrolling |
| `Double-click` | Return to the first view | ModelViewerPictureDoubleClickGoesBackToTheFirstView |

## Touch and touchpad

| Gesture | Action | Tested by |
| --- | --- | --- |
| Two-finger drag on the canvas | Pan the view (the finger centre acts as a middle-button drag) | none |
| Pinch on the canvas | Zoom around the fingers (about one wheel notch per 10 % change of the finger distance) | none |
| Touchpad two-finger scroll | Pan the view | `UiATouchpadScrollPansBothAxesAndKeepsTheZoom` (wheel-pan input) |
| Touchpad pinch | Zoom around the pointer | none |
| Long press (500 ms) without moving | Same as a right click | none |

## Command palette

Open it with `Ctrl+P` (or **Help > Command palette...**), type words of a command name in any order and any case (`perf hud` finds *View: Toggle Performance HUD*), choose with `Up` / `Down`, run with `Enter`, close with `Escape`.
The shortcut column shows the key of each command.
The shortcut column is what the command table advertises, not evidence that pressing it works.

| Command | Shortcut | What it does | Tested by |
| --- | --- | --- | --- |
| Edit: Undo | `Ctrl+Z` | Take back the last edit of the open document (Ctrl+Z). | `palette: Edit: Undo` (SelfTest.cpp) |
| Edit: Redo | `Ctrl+Shift+Z` | Apply the edit that was undone last again (Ctrl+Shift+Z or Ctrl+Y). | `palette: Edit: Redo` (SelfTest.cpp) |
| Edit: Earlier state (any branch) | `Ctrl+Alt+Z` | Go to the state made before this one, on any undo branch (Ctrl+Alt+Z). | none |
| Edit: Later state (any branch) | `Ctrl+Alt+Shift+Z` | Go to the state made after this one, on any undo branch (Ctrl+Alt+Shift+Z). | none |
| View: History (undo tree) |  | Bring the History panel, which shows the undo tree, to the front. | none |
| Help: Tour - node editor basics |  | Start the guided tour that builds a graph step by step in a fresh document; asks first when yours has unsaved changes. | none |
| Help: Keyboard shortcuts | `F1` | List every key and mouse gesture of the editor (F1). | `palette: Help: Keyboard shortcuts` (SelfTest.cpp) |
| Node: Add node... | `Shift+A` | Search the node catalogue and add the chosen node to the graph (Shift+A). | `palette: Node: Add node...` (SelfTest.cpp) |
| Node: Delete selection | `X` | Remove the selected link, or the selected frames and nodes with their links (X or Delete). | `palette: Node: Delete selection` (SelfTest.cpp) |
| Node: Delete and reconnect | `Ctrl+Delete` | Remove the selected nodes and link what fed them to what they fed, where the types fit (Ctrl+Delete or Ctrl+Backspace). | none |
| Edit: Cut nodes | `Ctrl+X` | Move the selected nodes, with the links among them, to the clipboard (Ctrl+X). | none |
| Edit: Copy nodes | `Ctrl+C` | Copy the selected nodes, with the links among them, to the clipboard (Ctrl+C). | none |
| Edit: Paste nodes | `Ctrl+V` | Add the copied nodes: at the pointer when it is over the graph, beside the originals otherwise (Ctrl+V). | none |
| Node: Duplicate selection | `Shift+D` | Copy the selected nodes, with the links among them, beside themselves; the clipboard stays as it is (Shift+D or Ctrl+D). | `palette: Node: Duplicate selection` (SelfTest.cpp) |
| Node: Bypass selection | `M` | Bypass the selected nodes: the cards are dimmed and the compiled material passes each matching input through (M). | `palette: Node: Bypass selection` (SelfTest.cpp) |
| Node: Frame selection | `Ctrl+J` | Draw a new frame around the selected nodes (Ctrl+J). | `palette: Node: Frame selection` (SelfTest.cpp) |
| Select: All | `A` | Select every node and frame of the graph (A or Ctrl+A). | `palette: Select: All` (SelfTest.cpp) |
| View: Fit all | `Home` | Move and zoom the graph view to show every node and frame, at 100 percent zoom at most (Home). | none |
| View: Fit selection | `.` | Move and zoom the graph view to show the selected nodes, at 100 percent zoom at most (period key). | none |
| View: Toggle minimap |  | Show or hide the small map of the whole graph on the canvas. | `palette: View: Toggle minimap` (SelfTest.cpp) |
| View: Toggle grid |  | Show or hide the background grid of the canvas. | `palette: type Toggle grid and press Enter to change the grid` (SelfTest.cpp) |
| View: Reset Dock Layout |  | Put the panels back into the default dock layout. | none |
| Scene: Material (copper) |  | Replace the open document with the copper material graph; asks first when there are unsaved changes. | none |
| Scene: Stress (200 nodes) |  | Replace the open document with a 200-node test graph; asks first when there are unsaved changes. | none |
| Scene: Showcase (card states) |  | Replace the open document with a graph that shows the node card states; asks first when there are unsaved changes. | none |
| Scene: Empty |  | Replace the open document with an empty graph; asks first when there are unsaved changes. | none |
| File: Import MaterialX... |  | Open a MaterialX file (.mtlx) as a new material graph; what cannot be mapped is listed in the Log. | none |
| File: Export MaterialX... |  | Write the open material graph to a MaterialX file (.mtlx). | none |
| File: New document | `Ctrl+N` | Replace the open document with a new material graph (a surface and the output); asks first when there are unsaved changes (Ctrl+N). | none |
| File: Open document... | `Ctrl+O` | Open a saved material graph (.prismdoc); asks first when there are unsaved changes (Ctrl+O). | none |
| File: Save document | `Ctrl+S` | Save the open material graph to its file; the first save asks for a name. Other graphs cannot be saved (Ctrl+S). | none |
| File: Save document as... | `Ctrl+Shift+S` | Save the open material graph to another .prismdoc file, which Save then writes to (Ctrl+Shift+S). | none |
| Edit: Preferences |  | Open the preferences: idle power-save, Performance HUD, UI scale and autosave. | none |
| View: Toggle Idle Power-Save |  | Draw fewer frames while nothing changes (15, then about 4 per second), or the full rate always. | none |
| View: Toggle Performance HUD |  | Show or hide the live frame numbers over the node canvas. | none |
| View: Performance |  | Bring the Performance tab to the front: frame times, CPU and GPU time, draws, memory. | none |
| View: UI Scale Increase |  | Make the interface 25 % larger (at most 400 %). | none |
| View: UI Scale Decrease |  | Make the interface 25 % smaller (at least 50 %). | none |
| View: UI Scale Reset |  | Let the interface follow the scale of the display again. | none |

Nine more commands, `Help: Tour - <name>`, start a bundled guided tour in a fresh document and ask first when yours has unsaved changes.
The names are brushed copper PBR material, glossy car paint PBR material, emissive energy core PBR material, matte ceramic PBR material, procedural anodized metal PBR material, model viewer, outliner and lights, renderer stress and Frame Graph, complete feature showcase, and editor graph features ([WRITING_TOURS.md](WRITING_TOURS.md#where-tours-live)).
A test compares these names with the entries of Help > Tours; no test starts a tour from the palette.

## Keys and gestures outside the shortcuts table

The gesture tables above come from `Shortcuts.cpp`. These exist in the code and are not in that table.

- [ ] Key: Android and OHOS back key - closes the top popup, else an open tool window (node search, command palette, shortcuts, Preferences), else asks to quit (`GoBack`, `Workspace.cpp`): `TheBackKeyClosesAnOpenToolWindowBeforeItQuits`
- [ ] Key: ImGui keyboard navigation - Tab, arrows, Enter and Space on widgets (`NavEnableKeyboard`, `EditorHost.cpp`; the Graph window sets `NoNavInputs`): none
- [ ] Graph: Drag the end of an existing link (press an occupied input) - Move or remove that link: none
- [ ] Graph: Drop a new link on empty canvas - Opens the add-node search with that socket: none
- [ ] Graph: Overlay buttons zoom in, zoom out and Fit (bottom corner of the canvas; View > Zoom controls and status hides them): none
- [ ] Graph: Drag near the canvas edge - Edge pan while a move, box or link drag is held (after `EDGE_PAN_DELAY_SECONDS`): none
- [ ] Graph: Press and drag a number field - Change the value (the Shift and double-click rows above are the variants): none
- [ ] Graph: Press a frame header - Select the frame with its nodes and drag them: none
- [ ] Library: Click a row - Add the node at the view centre; drag a row onto the graph also adds it: none
- [ ] Library: Click a category header - Collapse or expand it: none
- [ ] Outliner: Click select, Ctrl+click add or remove, expand arrow, double-click rename, right-click menu, drag to re-parent or to root, visibility checkbox: individual cases are listed above.
- [ ] Viewport (material preview): Left drag turns the shape, wheel zooms, middle drag pans, double-click resets (`ControlPreviewView`, `ViewportSlot.h`): none
- [ ] Touch: Long press (500 ms) - Same as a right click (`TOUCH_LONG_PRESS_MILLISECONDS`, `TouchGestures.h`): none
- [ ] Docking: Drag a window tab to move, split or tab a panel; `imgui.ini` keeps the layout (View > Reset panel layout restores it): none
- [ ] Windows: Close box of Preferences, Keyboard shortcuts, the add-node search and the command palette (`Begin(..., &open)`): none

## Controls found in editor source

This section lists 152 ImGui calls in `Source/Editor` and `Source/UI`: Library, Inspector, Graph, viewport, tour and modal controls, the canvas hit area and colour picker, and the reflected Inspector fields.
Line numbers are left out because they drift when the files change: search the file for the label.
A label of `(dynamic)` is built at run time.
Not counted: the status bar, the self-test caption bar and `render::DrawStatsWindow` (no caller), which draw text only.

### FrameGraphPanel.cpp

- [ ] `CollapsingHeader` `Buffers and barriers`: none
- [ ] `Begin` `Frame Graph`: none

### ModelViewerPanel.cpp

- [x] `InvisibleButton` `##picture_camera`: `ModelViewerPictureDragOrbitsAndKeepsTheWindow`, `ModelViewerPictureWheelZoomsWithoutScrolling`, `ModelViewerPictureDoubleClickGoesBackToTheFirstView`
- [ ] `BeginCombo` `Type`: none
- [ ] `ColorEdit4` `Colour`: none
- [ ] `DragFloat` `Intensity`: none
- [ ] `SliderFloat` `Azimuth`: none
- [ ] `SliderFloat` `Elevation`: none
- [ ] `SliderFloat` `Distance`: none
- [ ] `SliderFloat` `Cone`: none
- [ ] `Checkbox` `Casts shadows`: none
- [ ] `CollapsingHeader` `Lights`: none
- [ ] `Checkbox` `Use the model's lights`: none
- [ ] `Checkbox` `##enabled`: none
- [ ] `Checkbox` `Shadows`: none
- [ ] `SliderFloat` `Depth bias (texels)`: none
- [ ] `SliderFloat` `Normal bias (texels)`: none
- [ ] `SliderInt` `Filter radius (texels)`: none
- [ ] `InputText` `Model folder`: none
- [ ] `InputText` `Environment folder`: none
- [ ] `RadioButton` `Model materials`: none
- [ ] `RadioButton` `Open material graph`: none
- [ ] `SliderFloat` `Exposure`: none
- [ ] `Checkbox` `Bloom`: none
- [ ] `SliderFloat` `Bloom strength`: none
- [ ] `SliderFloat` `Environment rotation`: none
- [ ] `Checkbox` `Orbit`: none
- [ ] `Begin` `Model Viewer`: none

### OutlinerPanel.cpp

- [ ] `MenuItem` `Add child`: none
- [ ] `MenuItem` `Rename`: none
- [ ] `MenuItem` `Make root`: none
- [ ] `MenuItem` `Delete`: none
- [x] `Checkbox` `##visible`: `OutlinerVisibilityCheckboxTakesTheClick`
- [ ] `Button` `Undo`: none
- [ ] `Button` `Redo`: none
- [ ] `Button` `Add`: none
- [ ] `Button` `Delete`: none
- [ ] `Button` `Save`: none
- [ ] `Button` `Load`: none
- [ ] `Button` `Discard and load`: none
- [ ] `Button` `Cancel`: none
- [ ] `Button` `Discard edits and show the model`: none
- [ ] `Button` `Replace file`: none
- [ ] `Button` `Cancel##save`: none
- [ ] `InputText` `##path`: none
- [ ] `Begin` `Outliner`: none
- [ ] `InvisibleButton` `##root-drop`: none

### PerformancePanel.cpp

- [ ] `Begin` `Performance`: none
- [ ] `Begin` `Performance HUD`: none

### Shortcuts.cpp

- [x] `Begin` `Keyboard shortcuts`: `F1OpensTheKeyboardShortcutsWindow`

### StressPanel.cpp

- [ ] `BeginCombo` `Instances`: none
- [x] `BeginCombo` `Particle count`: `StressPanelControlsWriteTheirChoices`
- [x] `BeginCombo` `Culling`: `StressPanelControlsWriteTheirChoices`
- [x] `Checkbox` `Particles`: `StressPanelControlsWriteTheirChoices`
- [ ] `Checkbox` `Orbit`: none
- [ ] `Checkbox` `Run`: none
- [ ] `RadioButton` `Map`: none
- [ ] `RadioButton` `3D`: none
- [ ] `Checkbox` `Viewport`: none
- [ ] `Begin` `Renderer Stress`: none

### Workspace.cpp

- [ ] `MenuItem` `Tooltips`: none
- [ ] `MenuItem` `Performance`: none
- [ ] `MenuItem` `Performance HUD`: none
- [ ] `BeginMenu` `Autosave`: none
- [ ] `BeginMenu` `Open recent`: none
- [ ] `BeginMenu` `Bundled Examples`: none
- [ ] `BeginMenu` `File`: none
- [ ] `MenuItem` `Quit`: none
- [ ] `BeginMenu` `Edit`: none
- [ ] `BeginMenu` `View`: none
- [ ] `MenuItem` `Minimap`: none
- [ ] `MenuItem` `Grid`: none
- [ ] `MenuItem` `Zoom controls and status`: none
- [ ] `MenuItem` `Toggle system console`: none
- [ ] `BeginMenu` `Node`: none
- [ ] `BeginMenu` `Help`: none
- [ ] `MenuItem` `Command palette...`: none
- [ ] `BeginMenu` `Tours`: none
- [ ] `TreeNodeEx` `(dynamic)`: Library category header, collapsible; none
- [ ] `Selectable` `##kind`: none
- [ ] `Begin` `Library`: none
- [ ] `DragFloat` `##v`: none
- [ ] `BeginPopupContextItem` `(dynamic)`: Inspector field context menu; none
- [ ] `MenuItem` `(dynamic)`: Inspector field context menu, reset one component; none
- [ ] `MenuItem` `Reset to default`: none
- [ ] `ColorEdit3` `##c`: none
- [ ] `Checkbox` `##b`: none
- [ ] `DragInt` `##i`: none
- [ ] `DragFloat` `##f`: none
- [ ] `CollapsingHeader` `Node`: none
- [ ] `Checkbox` `Thumbnail`: none
- [ ] `Checkbox` `Bypass`: none
- [ ] `Checkbox` `Preview this`: none
- [ ] `CollapsingHeader` `Inputs`: none
- [x] `Button` `Reset all inputs`: `Reset all inputs restores every changed input as one undo step` (SelfTest.cpp)
- [ ] `CollapsingHeader` `Outputs`: none
- [ ] `Begin` `Inspector`: none
- [ ] `Begin` `Viewport`: none
- [ ] `InvisibleButton` `##viewport_input`: Viewport panel mouse input; none
- [ ] `Begin` `Log`: none
- [ ] `SmallButton` `Clear`: none
- [ ] `MenuItem` `(dynamic)`: graph value-field context menu, reset one component (tooltip "Put this component back to the default of its node type."); none
- [x] `MenuItem` `Reset to default`: `right-click on a field resets it from the menu` (SelfTest.cpp)
- [ ] `MenuItem` `Reset all inputs`: none
- [ ] `MenuItem` `Add node...`: none
- [ ] `MenuItem` `Bypass`: none
- [ ] `MenuItem` `Frame selection`: none
- [ ] `MenuItem` `Preview this node`: none
- [ ] `MenuItem` `Cut`: none
- [ ] `MenuItem` `Copy`: none
- [ ] `MenuItem` `Paste`: none
- [ ] `MenuItem` `Duplicate`: none
- [ ] `MenuItem` `Delete`: none
- [ ] `MenuItem` `Delete and reconnect`: none
- [ ] `Begin` `Graph`: the node canvas window; none
- [ ] `Begin` `##add_node_search`: none
- [ ] `Begin` `Preferences`: none
- [ ] `Checkbox` `Idle power-save`: none
- [ ] `Checkbox` `Performance HUD`: none
- [ ] `SliderFloat` `##ui_scale`: none
- [ ] `Button` `Reset`: none
- [ ] `InputInt` `Autosave (seconds, 0 = off)`: Preferences, typed or +/- step; none
- [ ] `Begin` `##command_palette`: none
- [ ] `Begin` `History`: none
- [ ] `BeginPopupModal` `Start the tour?`: modal frame, its three buttons have rows above; none
- [ ] `Button` `Save first`: none
- [ ] `Button` `Discard and start`: none
- [ ] `Button` `Cancel`: none
- [ ] `Button` `Return to the tour`: none
- [ ] `Button` `Back`: none
- [ ] `Button` `Start`: tour player, one call: the label switches between Start and Next; none
- [ ] `Begin` `Tour`: none
- [ ] `Button` `Cancel the tour`: none
- [ ] `Button` `Close`: tour player, one call: the label switches between Stop and Close; none
- [ ] `BeginPopupModal` `File changed`: modal frame (title is a constant), its Overwrite, Save as... and Cancel buttons have rows below; none
- [ ] `Button` `Overwrite`: none
- [ ] `Button` `Save as...`: none
- [ ] `Button` `Cancel`: none
- [ ] `BeginPopupModal` `Unsaved changes`: modal frame (title is a constant), its Save, Discard and Cancel buttons have rows above; none
- [ ] `Button` `Save`: none
- [ ] `Button` `Discard`: none
- [ ] `Button` `Cancel`: none
- [ ] `BeginPopupModal` `Recover last session`: modal frame (title is a constant), its Recover and Discard buttons have rows above; none
- [ ] `Button` `Recover`: none
- [ ] `Button` `Discard`: none
- [ ] `Selectable` `##path`: none

### CanvasDraw.cpp (Source/UI)

- [ ] `ColorPicker3` `##color`: colour picker popup of a card swatch: none
- [ ] `InvisibleButton` `##node_canvas`: canvas hit area, every canvas gesture starts here: none

### Inspector.cpp (Source/UI)

- [ ] `DragScalar` `##v`: reflected integer field (Outliner record: Model Instance, Source Node): none
- [ ] `DragFloat` `##v`: reflected float field (`NodeSettings` Width): none
- [ ] `DragScalarN` `##v`: reflected float array (Outliner Position, Rotation, Scale): none
- [ ] `TreeNodeEx` `(dynamic)`: reflected group header (Local transform of the Outliner record): none

## Other existing interaction coverage

- [x] Graph zoom, pan, selection, links and node fields: individually named above where the full gesture is covered by `Source/Editor/SelfTest.cpp`.
- [x] Outliner visibility: `OutlinerVisibilityCheckboxTakesTheClick`.
- [x] Keyboard shortcuts window: `F1OpensTheKeyboardShortcutsWindow`.
- [ ] Frame graph controls: none mapped.
- [ ] Complete dynamic menus and reflected property controls: none mapped.

## Command-driven menu items

A command's menu item and palette entry are separate interaction paths (palette coverage is in the [command palette](#command-palette) table). Unless a named test says otherwise, neither is covered. Shortcuts listed here are the command table's advertised shortcuts, not evidence that pressing them works.

- [ ] Menu `New document` (Ctrl+N): none
- [ ] Menu `New: Material scene`: none
- [ ] Menu `New: Stress scene (200 nodes)`: none
- [ ] Menu `New: Showcase scene`: none
- [ ] Menu `New: Empty`: none
- [ ] Menu `Open document...` (Ctrl+O): none
- [ ] Menu `Save document` (Ctrl+S): none
- [ ] Menu `Save document as...` (Ctrl+Shift+S): none
- [ ] Menu `Import MaterialX...`: none
- [ ] Menu `Export MaterialX...`: none
- [ ] Menu `Undo` (Ctrl+Z), shown as `Undo <step name>`: none
- [ ] Menu `Redo` (Ctrl+Shift+Z), shown as `Redo <step name>`: none
- [ ] Menu `Earlier state` (Ctrl+Alt+Z): none
- [ ] Menu `Later state` (Ctrl+Alt+Shift+Z): none
- [ ] Menu `Cut` (Ctrl+X): none
- [ ] Menu `Copy` (Ctrl+C): none
- [ ] Menu `Paste` (Ctrl+V): none
- [ ] Menu `Duplicate` (Shift+D): none
- [ ] Menu `Select all` (A): none
- [ ] Menu `Delete` (X): none
- [ ] Menu `Delete and reconnect` (Ctrl+Delete): none
- [ ] Menu `Fit all` (Home): none
- [ ] Menu `Fit selection` (.): none
- [ ] Menu `History (undo tree)`: none
- [ ] Menu `Reset panel layout`: none
- [ ] Menu `Preferences...`: none
- [ ] Menu `Add node...` (Shift+A): none
- [ ] Menu `Bypass` (M): none
- [ ] Menu `Frame selection` (Ctrl+J): none
- [ ] Menu `Keyboard shortcuts` (F1): none
- [ ] Menu `Node editor basics` (Help > Tours): none
- [ ] Menu `Brushed copper PBR material` (Help > Tours): none
- [ ] Menu `Glossy car paint PBR material` (Help > Tours): none
- [ ] Menu `Emissive energy core PBR material` (Help > Tours): none
- [ ] Menu `Matte ceramic PBR material` (Help > Tours): none
- [ ] Menu `Procedural anodized metal PBR material` (Help > Tours): none
- [ ] Menu `Model Viewer, Outliner and lights` (Help > Tours): none
- [ ] Menu `Renderer stress and Frame Graph` (Help > Tours): none
- [ ] Menu `Complete Feature Showcase` (Help > Tours): none
- [ ] Menu `Editor graph features` (Help > Tours, the tenth bundled tour, `all_features.tour.json`): none
- [ ] Menu `Bundled Examples`, each of the five `.mtlx` files (File menu): none

## Runtime-generated menus and inspector controls

- [ ] File > Autosave: Off, Every minute, Every 2 minutes, Every 5 minutes, Every 10 minutes: none
- [x] File > Open recent, each path: `ARecentPathWithTwoHashSignsIsShownWholeAndCanBeChosen` (path menu item interaction).
- [ ] Model Viewer > Model and Environment: built-in choice and each scanned file: none
- [ ] Model Viewer > Lights: expand section and each light; per-light controls appear according to light type: none
- [ ] Library: search field, collapsible category headers, each node type (click adds it at the view centre, drag onto the graph also adds it): none
- [ ] Inspector: expand Node, Inputs and Outputs; reflected `NodeSettings` fields Show Thumbnail, Is Bypassed, Is Collapsed, Is Active and Width: none
- [ ] Inspector: each node-type input (scalar, vector components, colour, boolean, integer and enum), and linked-input disabled state: none
- [x] Inspector: reset one input and reset all inputs: `the Inspector's reset button restores the default, undo brings the value back`; `Reset all inputs restores every changed input as one undo step` (SelfTest.cpp).
- [ ] Outliner: row selection, collapse/expand, rename field, drag-to-root and reflected scene properties: none as a group; individual row and drag cases are listed under gestures above.
- [ ] History toolbar: Undo, Redo, Earlier, Later; click each history row to jump: none
- [ ] Graph canvas toolbar/overlays, minimap navigation, frame controls and socket controls: none as a complete group; individual gestures are listed above.
- [ ] Frame Graph: read-only canvas pan/zoom/selection and resource table scrolling: none
- [ ] Tour: the `Start`, `Next`, `Back`, `Stop` and `Close` buttons, return, cancel and discard/save choices: none as a complete group; tour state is tested by named cases in `HistoryTourTests.cpp`.
- [ ] Search and command palette: text entry, result selection, Up/Down and Enter: none
- [ ] Native file dialogs and their open/save/import/export answers: none

The `none` entries remain unproven: they need interaction tests for the individual UI paths, including conditional controls and dynamic items. Some underlying document and tour operations have unit coverage, but those tests do not establish that their controls route input correctly. This list is not an exhaustive proof; custom canvas widgets and reflected scene fields need a manual audit.

## Command-line options

The editor's options are the reflected struct `AppOptions` (`Source/Editor/AppOptions.h`); each field is the flag `--app.<name>`, and the older spelling in brackets, `(alias ...)`, is an alias. `--help` lists them with their tooltips, and an unknown flag is an error. The OpenHarmony app also reads extra arguments from an `arguments.txt` in its package (`EditorHost.cpp`); no other build reads one. None of these is exercised by a tour; `tour-path`, `tour-step-count` and `tour-frame-prefix` play tours, and `open-panel` and `scene` share names with the tour fields.

- [ ] `--app.is-smoke-run` (alias `--smoke`)
- [ ] `--app.is-self-test` (alias `--selftest`)
- [ ] `--app.self-test-frame-prefix` (alias `--selftest-frames`)
- [ ] `--app.should-start-profiler` (alias `--profile`)
- [ ] `--app.zone-summary-path` (alias `--zone-summary`)
- [ ] `--app.screenshot-path` (alias `--screenshot`)
- [ ] `--app.tour-frame-prefix` (alias `--tour-frames`)
- [ ] `--app.should-play-tour` (alias `--tour-play`)
- [ ] `--app.screenshot-after-frames` (alias `--after`)
- [ ] `--app.size` (alias `--size`)
- [ ] `--app.ui-scale` (alias `--ui-scale`)
- [ ] `--app.is-fullscreen` (alias `--fullscreen`)
- [ ] `--app.should-report-timing` (alias `--report-timing`)
- [ ] `--app.should-show-performance-hud` (alias `--perf-hud`)
- [ ] `--app.should-disable-frame-limit` (alias `--no-frame-limit`)
- [ ] `--app.inject-device-loss-frame` (alias `--inject-device-loss`)
- [ ] `--app.scene` (alias `--scene`)
- [ ] `--app.renderer-name` (alias `--renderer`)
- [ ] `--app.cull-mode` (alias `--cull`)
- [ ] `--app.demo-name` (alias `--demo`)
- [ ] `--app.select-nodes` (alias `--select`)
- [ ] `--app.open-panel` (alias `--open`)
- [ ] `--app.zoom` (alias `--zoom`)
- [ ] `--app.focus-node` (alias `--focus`)
- [ ] `--app.should-reset-layout` (alias `--reset-layout`)
- [ ] `--app.worker-thread-count` (alias `--jobs`)
- [ ] `--app.tour-path` (alias `--tour`)
- [ ] `--app.import-path` (alias `--import`)
- [ ] `--app.document-path` (alias `--document`)
- [ ] `--app.save-document-path` (alias `--save-document`)
- [ ] `--app.tour-step-count` (alias `--tour-steps`)
- [ ] `--help` and the errors for unknown flags (`reflect::CommandLine`)
- [ ] Environment variables: `PRISMLAB_MODELS` and `PRISMLAB_ENVIRONMENTS` (start folders of the Model Viewer, else the bundled `Assets/` folder when one is found, or the package's `models` folder on Android and HarmonyOS, `ModelViewerPanel.cpp`), `PRISMLAB_CPU_CANVAS` (draw the canvas on the CPU, `EditorHost.cpp`), `PRISMLAB_PLANNED_BARRIERS` (`0` disables planned barriers, `Source/Render/Device.cpp`)
- [ ] The separate `prismlab_cli` tool (`Source/CLI/CLIOptions.h`): `--cli.import-mtlx`, `--cli.export-mtlx`, `--cli.hlsl`, `--cli.material`, `--cli.sample`, `--cli.cache-lines`, `--cli.cache-line-bytes`, `--version`, `--help`

## Tour model

A tour is a `.tour.json` file ([Docs/WRITING_TOURS.md](WRITING_TOURS.md) has the format; the types are in `Source/Editor/Tour.h`). A step of a bundled tour edits the document through `IDocument` or a panel setup; none drives a widget, so the bundled tours do not prove that a control works. One test, `EveryBundledTourPlaysToItsEndAndBackInTheEditor` (`HistoryTourTests.cpp`), plays every bundled tour in a headless workspace.

- [ ] `TourCommand`: `NONE`, `ADD_NODE`, `CONNECT`, `SET_VALUE`, `MOVE_NODE`, `SET_ACTIVE`, `UNDO`, `REDO`, `JUMP_TO_STEP`; [pointer commands](WRITING_TOURS.md#pointer-commands), used by no bundled tour: `MOVE_POINTER`, `CLICK`, `DOUBLE_CLICK`, `DRAG`, `TYPE_TEXT`, `PRESS_KEY`, `WHEEL`, `RUN_COMMAND`
- [ ] `TourValueType`: `FLOAT`, `INT`, `BOOL`, `VECTOR2`, `VECTOR3`, `COLOR3` (no bundled tour sets an `INT`, `BOOL`, `VECTOR2` or `VECTOR3` value)
- [ ] Panel targets (`m_Highlight`, `TOUR_PANEL_TARGETS`): `library`, `inspector`, `history`, `canvas`, `viewport`, `log`, `outliner`, `model_viewer`, `frame_graph`, `stress`, `menu`, or `node:N`
- [ ] Panel setups (`m_OpenPanel`, `TOUR_PANEL_SETUPS`): `framegraph`, `history`, `model-viewer`, `model-viewer-graph`, `stress`, `stress-3d`, `stress-viewport`
- [ ] Bundled tours (`BUNDLED_TOURS`, Help > Tours, 10): node editor basics, brushed copper, glossy car paint, emissive energy core, matte ceramic, procedural anodized metal, Model Viewer and Outliner, renderer stress and Frame Graph, Complete Feature Showcase, Editor graph features

## Additional literal controls

- [ ] Outliner: inline rename (`##name`, OutlinerPanel.cpp): none
- [ ] Library: filter (`##library_filter`): none
- [ ] Add-node search: query (`##q`) and each result (`##hit`): query and Enter covered by `search: type a query and press Enter to add a node` (SelfTest.cpp); clicking results is not covered.
- [ ] Command palette: query (`##pq`) and each result (`##cmd`): query and Enter covered by `palette: type Toggle grid and press Enter to change the grid` (SelfTest.cpp); clicking results is not covered.
- [ ] Inspector (`Source/UI/Inspector.cpp`): enum combo `##v` and boolean checkbox `##v`: none
- [x] Canvas value field (`Source/UI/CanvasDraw.cpp`): text entry `##value`: `double-click on a number types a value, Enter commits it` (SelfTest.cpp)
