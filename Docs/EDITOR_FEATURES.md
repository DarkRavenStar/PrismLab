# Editor feature coverage (working inventory)

This is a source-based starting inventory, not proof that every editor feature works. Unchecked entries have no verified UI test mapping. Dynamic labels, custom widgets, commands and controls implemented outside `Source/Editor` need a manual audit. Backend tests alone do not prove a UI control. A named test denotes existing coverage, not a passing result in this run.

## Controls found in editor source

### FrameGraphPanel.cpp

- [ ] `Begin` `Frame Graph` (line 444): none

### ModelViewerPanel.cpp

- [x] `InvisibleButton` `##picture_camera` (line 103): `ModelViewerPictureDragOrbitsAndKeepsTheWindow`, `ModelViewerPictureWheelZoomsWithoutScrolling`, `ModelViewerPictureDoubleClickGoesBackToTheFirstView`
- [ ] `Checkbox` `Use the model's lights` (line 134): none
- [ ] `Checkbox` `##enabled` (line 142): none
- [ ] `Combo` `Type` (line 150): none
- [ ] `ColorEdit4` `Colour` (line 154): none
- [ ] `DragFloat` `Intensity` (line 158): none
- [ ] `SliderFloat` `Azimuth` (line 164): none
- [ ] `SliderFloat` `Elevation` (line 166): none
- [ ] `SliderFloat` `Distance` (line 170): none
- [ ] `SliderFloat` `Cone` (line 175): none
- [ ] `Checkbox` `Casts shadows` (line 180): none
- [ ] `Checkbox` `Shadows` (line 190): none
- [ ] `SliderFloat` `Depth bias (texels)` (line 193): none
- [ ] `SliderFloat` `Normal bias (texels)` (line 195): none
- [ ] `SliderInt` `Filter radius (texels)` (line 200): none
- [ ] `Begin` `Model Viewer` (line 246): none
- [ ] `InputText` `Model folder` (line 263): none
- [ ] `InputText` `Environment folder` (line 269): none
- [ ] `RadioButton` `Model materials` (line 302): none
- [ ] `RadioButton` `Open material graph` (line 305): none
- [ ] `SliderFloat` `Exposure` (line 309): none
- [ ] `SliderFloat` `Environment rotation` (line 314): none
- [ ] `Checkbox` `Orbit` (line 319): none

### OutlinerPanel.cpp

- [ ] `MenuItem` `Add child` (line 293): none
- [ ] `MenuItem` `Rename` (line 298): none
- [ ] `MenuItem` `Make root` (line 303): none
- [ ] `MenuItem` `Delete` (line 308): none
- [x] `Checkbox` `##visible` (line 338): `OutlinerVisibilityCheckboxTakesTheClick`
- [ ] `Button` `Undo` (line 417): none
- [ ] `Button` `Redo` (line 425): none
- [ ] `Button` `Add` (line 435): none
- [ ] `Button` `Delete` (line 447): none
- [ ] `Button` `Save` (line 456): none
- [ ] `Button` `Load` (line 467): none
- [ ] `Button` `Discard and load` (line 479): none
- [ ] `Button` `Cancel` (line 486): none
- [ ] `Button` `Discard edits and show the model` (line 495): none
- [ ] `Button` `Replace file` (line 503): none
- [ ] `Button` `Cancel##save` (line 509): none
- [ ] `InputText` `##path` (line 516): none
- [ ] `Begin` `Outliner` (line 840): none
- [ ] `InvisibleButton` `##root-drop` (line 875): none

### Shortcuts.cpp

- [x] `Begin` `Keyboard shortcuts` (line 289): `F1OpensTheKeyboardShortcutsWindow`

### StressPanel.cpp

- [ ] `Begin` `Renderer Stress` (line 212): none
- [ ] `Combo` `Instances` (line 219): none
- [ ] `Checkbox` `Orbit` (line 226): none
- [ ] `Checkbox` `Run` (line 229): none
- [ ] `RadioButton` `Map` (line 231): none
- [ ] `RadioButton` `3D` (line 234): none
- [ ] `Checkbox` `Viewport` (line 237): none

### Workspace.cpp

- [ ] `BeginMenu` `Autosave` (line 715): none
- [ ] `BeginMenu` `Open recent` (line 738): none
- [ ] `BeginMenu` `File` (line 783): none
- [ ] `MenuItem` `Quit` (line 800): none
- [ ] `BeginMenu` `Edit` (line 814): none
- [ ] `BeginMenu` `View` (line 858): none
- [ ] `MenuItem` `Minimap` (line 863): none
- [ ] `MenuItem` `Grid` (line 865): none
- [ ] `MenuItem` `Zoom controls and status` (line 867): none
- [ ] `MenuItem` `Tooltips` (line 869): none
- [ ] `BeginMenu` `Node` (line 880): none
- [ ] `BeginMenu` `Help` (line 891): none
- [ ] `MenuItem` `Command palette...` (line 893): none
- [ ] `BeginMenu` `Tours` (line 901): none
- [ ] `Begin` `Library` (line 1018): none
- [ ] `Selectable` `##kind` (line 1105): none
- [ ] `DragFloat` `##v` (line 1179): none
- [ ] `MenuItem` `Reset to default` (line 1199): none
- [ ] `ColorEdit3` `##c` (line 1255): none
- [ ] `Checkbox` `##b` (line 1266): none
- [ ] `DragInt` `##i` (line 1276): none
- [ ] `DragFloat` `##f` (line 1295): none
- [ ] `Begin` `Inspector` (line 1317): none
- [ ] `Checkbox` `Thumbnail` (line 1411): none
- [ ] `Checkbox` `Bypass` (line 1417): none
- [ ] `Checkbox` `Preview this` (line 1423): none
- [x] `Button` `Reset all inputs` (line 1457): `Reset all inputs restores every changed input as one undo step` (SelfTest.cpp)
- [ ] `Begin` `Viewport` (line 1495): none
- [ ] `Begin` `Log` (line 1658): none
- [ ] `SmallButton` `Clear` (line 1663): none
- [x] `MenuItem` `Reset to default` (line 1845): `right-click on a field resets it from the menu` (SelfTest.cpp)
- [ ] `MenuItem` `Reset all inputs` (line 1855): none
- [ ] `MenuItem` `Add node...` (line 1935): none
- [ ] `MenuItem` `Bypass` (line 1941): none
- [ ] `MenuItem` `Frame selection` (line 1946): none
- [ ] `MenuItem` `Preview this node` (line 1951): none
- [ ] `MenuItem` `Cut` (line 1957): none
- [ ] `MenuItem` `Copy` (line 1962): none
- [ ] `MenuItem` `Paste` (line 1967): none
- [ ] `MenuItem` `Duplicate` (line 1972): none
- [ ] `MenuItem` `Delete` (line 1977): none
- [ ] `MenuItem` `Delete and reconnect` (line 1982): none
- [ ] `Begin` `##add_node_search` (line 2054): none
- [ ] `Begin` `##command_palette` (line 2210): none
- [ ] `Begin` `History` (line 2540): none
- [ ] `Button` `Save first` (line 2707): none
- [ ] `Button` `Discard and start` (line 2719): none
- [ ] `Button` `Cancel` (line 2727): none
- [ ] `Begin` `Tour` (line 2756): none
- [ ] `Button` `Cancel the tour` (line 2764): none
- [ ] `Button` `Return to the tour` (line 2807): none
- [ ] `Button` `Back` (line 2817): none
- [ ] `Button` `Save` (line 2985): none
- [ ] `Button` `Discard` (line 2992): none
- [ ] `Button` `Cancel` (line 2998): none
- [ ] `Button` `Recover` (line 3040): none
- [ ] `Button` `Discard` (line 3043): none
- [ ] `Selectable` `##path` (line 3239): none

## Listed gestures and shortcuts

These are the gesture rows in `Shortcuts.cpp`; command-defined shortcuts also require an audit.

- [x] General: Ctrl+P ? Command palette: `ControlPOpensAndEscapeClosesTheCommandPalette`
- [x] General: Ctrl+Y ? Redo: `ControlYRedoesAGraphEdit`
- [ ] General: Alt+F4 ? Quit: none
- [ ] General: Up, Down, Enter ? Choose and run in a search popup: none
- [ ] General: Escape ? Close a popup: none
- [x] General: Shift+drag a number ? Change it in ten times finer steps: `Shift drags a field ten times finer and a field drag starts no box select` (SelfTest.cpp)
- [x] General: Double-click a number ? Type its value: `double-click on a number types a value, Enter commits it` (SelfTest.cpp)
- [x] Graph: Ctrl+A ? Select all: `A and Ctrl+A select every node` (SelfTest.cpp)
- [x] Graph: Alt+A ? Clear the selection: `graph: Alt+A clears selection` (SelfTest.cpp)
- [ ] Graph: Delete ? Delete the selected link, frames or nodes: node covered by `graph: Delete removes the selected node` (SelfTest.cpp); links and frames remain uncovered.
- [ ] Graph: Ctrl+Backspace ? Delete and reconnect, like Ctrl+Delete: none
- [x] Graph: Ctrl+D ? Duplicate the selected nodes: `graph: Ctrl+D duplicates the selected node` (SelfTest.cpp)
- [x] Graph: Middle drag, Space+drag, right drag ? Pan the view: `UiMouseAndSpaceDragsPanWithoutOpeningTheContextMenu`
- [x] Graph: Wheel ? Zoom: `wheel zooms at the cursor (the world point under it stays put)` (SelfTest.cpp)
- [x] Graph: Two-finger scroll ? Pan the view: `UiATouchpadScrollPansBothAxesAndKeepsTheZoom` (wheel-pan input)
- [ ] Graph: Touchpad pinch ? Zoom around the pointer: none
- [ ] Graph: Click or drag the minimap ? Move the view: none
- [ ] Graph: Click ? Select a node, a frame or a link: none
- [x] Graph: Shift+click ? Add a node to the selection: `Shift+click adds a node to the selection and never removes it` (SelfTest.cpp)
- [x] Graph: Ctrl+click ? Add or remove a node: `Ctrl+click adds a node and takes a selected one out` (SelfTest.cpp)
- [x] Graph: Ctrl+Shift+click ? Preview a node: `Ctrl+Shift+click makes a node the previewed one and keeps the selection` (SelfTest.cpp)
- [x] Graph: Drag empty space ? Box select: `box select selects the nodes it touches` (SelfTest.cpp)
- [x] Graph: Shift, Ctrl or Alt+box ? Add to, invert or remove from the selection: `Shift+drag adds the box to the selection; Ctrl+drag inverts the selection of what the box covers; Alt+drag removes the box from the selection` (SelfTest.cpp)
- [ ] Graph: Drag a node ? Move; onto a link to put it in: none
- [ ] Graph: Ctrl while moving ? Snap to the grid: none
- [x] Graph: Alt while moving ? Do not put the node into a link: `UiAltHeldDuringANodeDragOnlyMovesTheNode`, `UiAltLetGoDuringANodeDragBringsTheInsertBack`
- [x] Graph: Drag a socket ? Make a link: `dragging output to input connects compatible sockets` (SelfTest.cpp)
- [x] Graph: Alt+click a link or socket ? Remove its links: `UiAnAltClickOnALinkRemovesIt`, `UiAnAltClickOnASocketRemovesAllItsLinksInOneFrame`
- [x] Graph: Escape or right click ? Cancel a left drag: `UiEscapeCancelsANodeDrag`, `UiRightClickCancelsANodeDragAndOpensNoMenu`
- [ ] Graph: Right click ? Context menu; on a value field, reset it: empty canvas request covered by `UiRightClickOnEmptyCanvasOpensAContextMenuWithoutPanning`; value-field reset covered by `right-click on a field resets it from the menu` (SelfTest.cpp).
- [ ] Graph: Double-click empty space ? Add a node: none
- [x] Graph: Click a switch or colour ? Switch it, or open the colour picker: `clicking a bool field toggles it, undo restores; clicking a colour field opens the picker that changes the colour` (SelfTest.cpp)
- [x] Outliner: Ctrl+click ? Add or remove a node: `outliner: ctrl-click adds a row to the selection` (SelfTest.cpp)
- [ ] Outliner: Double-click, F2 ? Rename: none
- [x] Outliner: Drag onto a node ? Make it a child: `outliner: dragging a row onto another reparents it (second undo step)` (SelfTest.cpp)
- [ ] Outliner: Right click ? Context menu: none
- [ ] Outliner: Delete ? Delete the selected nodes: none
- [x] Outliner: Ctrl+Z ? Undo a scene edit: `outliner: Ctrl+Z with the outliner focused undoes the scene only, not the material graph` (SelfTest.cpp)
- [x] Outliner: Ctrl+Shift+Z, Ctrl+Y ? Redo a scene edit: `outliner: Ctrl+Y redoes the scene rename`; `outliner: Ctrl+Shift+Z redoes the scene rename` (SelfTest.cpp)
- [x] Viewer: Left drag ? Orbit the model: ModelViewerPictureDragOrbitsAndKeepsTheWindow
- [x] Viewer: Wheel ? Zoom: ModelViewerPictureWheelZoomsWithoutScrolling
- [x] Viewer: Double-click ? Return to the first view: ModelViewerPictureDoubleClickGoesBackToTheFirstView

## Other existing interaction coverage

- [x] Graph zoom, pan, selection, links and node fields: individually named above where the full gesture is covered by `Source/Editor/SelfTest.cpp`.
- [x] Outliner visibility: `OutlinerVisibilityCheckboxTakesTheClick`.
- [x] Keyboard shortcuts window: `F1OpensTheKeyboardShortcutsWindow`.
- [ ] Flow graph controls: none mapped.
- [ ] Frame graph controls: none mapped.
- [ ] Complete dynamic menus and reflected property controls: none mapped.

## Command-driven menu items and palette commands

A command's menu item and palette entry are separate interaction paths. Unless a named test says otherwise, neither is covered. Shortcuts listed here are the command table's advertised shortcuts, not evidence that pressing them works.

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
- [ ] Menu `Add node...` (Shift+A): none
- [ ] Menu `Bypass` (M): none
- [ ] Menu `Frame selection` (Ctrl+J): none
- [ ] Menu `Keyboard shortcuts` (F1): none
- [ ] Menu `Node editor basics`: none

- [x] Palette `Edit: Undo` (Ctrl+Z): `palette: Edit: Undo` (SelfTest.cpp)
- [x] Palette `Edit: Redo` (Ctrl+Shift+Z): `palette: Edit: Redo` (SelfTest.cpp)
- [ ] Palette `Edit: Earlier state (any branch)` (Ctrl+Alt+Z): none
- [ ] Palette `Edit: Later state (any branch)` (Ctrl+Alt+Shift+Z): none
- [ ] Palette `View: History (undo tree)`: none
- [ ] Palette `Help: Tour - node editor basics`: none
- [x] Palette `Help: Keyboard shortcuts` (F1): `palette: Help: Keyboard shortcuts` (SelfTest.cpp)
- [x] Palette `Node: Add node...` (Shift+A): `palette: Node: Add node...` (SelfTest.cpp)
- [x] Palette `Node: Delete selection` (X): `palette: Node: Delete selection` (SelfTest.cpp)
- [ ] Palette `Node: Delete and reconnect` (Ctrl+Delete): none
- [ ] Palette `Edit: Cut nodes` (Ctrl+X): none
- [ ] Palette `Edit: Copy nodes` (Ctrl+C): none
- [ ] Palette `Edit: Paste nodes` (Ctrl+V): none
- [x] Palette `Node: Duplicate selection` (Shift+D): `palette: Node: Duplicate selection` (SelfTest.cpp)
- [x] Palette `Node: Bypass selection` (M): `palette: Node: Bypass selection` (SelfTest.cpp)
- [x] Palette `Node: Frame selection` (Ctrl+J): `palette: Node: Frame selection` (SelfTest.cpp)
- [x] Palette `Select: All` (A): `palette: Select: All` (SelfTest.cpp)
- [ ] Palette `View: Fit all` (Home): none
- [ ] Palette `View: Fit selection` (.): none
- [x] Palette `View: Toggle minimap`: `palette: View: Toggle minimap` (SelfTest.cpp)
- [x] Palette `View: Toggle grid`: `palette: type Toggle grid and press Enter to change the grid` (SelfTest.cpp)
- [ ] Palette `View: Reset panel layout`: none
- [ ] Palette `Scene: Material (copper)`: none
- [ ] Palette `Scene: Stress (200 nodes)`: none
- [ ] Palette `Scene: Showcase (card states)`: none
- [ ] Palette `Scene: Empty`: none
- [ ] Palette `File: Import MaterialX...`: none
- [ ] Palette `File: Export MaterialX...`: none
- [ ] Palette `File: New document` (Ctrl+N): none
- [ ] Palette `File: Open document...` (Ctrl+O): none
- [ ] Palette `File: Save document` (Ctrl+S): none
- [ ] Palette `File: Save document as...` (Ctrl+Shift+S): none

## Runtime-generated menus and inspector controls

- [ ] File > Autosave: Off, Every minute, Every 2 minutes, Every 5 minutes, Every 10 minutes: none
- [x] File > Open recent, each path: `ARecentPathWithTwoHashSignsIsShownWholeAndCanBeChosen` (path menu item interaction).
- [ ] Model Viewer > Model and Environment: built-in choice and each scanned file: none
- [ ] Model Viewer > Lights: expand section and each light; per-light controls appear according to light type: none
- [ ] Library: search field, category selectors, each node type and drag-to-canvas: none
- [ ] Inspector: expand Node, Inputs and Outputs; reflected `NodeSettings` fields Show Thumbnail, Is Bypassed, Is Collapsed, Is Active and Width: none
- [ ] Inspector: each node-type input (scalar, vector components, colour, boolean, integer and enum), and linked-input disabled state: none
- [x] Inspector: reset one input and reset all inputs: `the Inspector's reset button restores the default, undo brings the value back`; `Reset all inputs restores every changed input as one undo step` (SelfTest.cpp).
- [ ] Outliner: row selection, collapse/expand, rename field, drag-to-root and reflected scene properties: none as a group; individual row and drag cases are listed under gestures above.
- [ ] History toolbar: Undo, Redo, Earlier, Later; click each history row to jump: none
- [ ] Graph canvas toolbar/overlays, minimap navigation, frame controls and socket controls: none as a complete group; individual gestures are listed above.
- [ ] Frame Graph: read-only canvas pan/zoom/selection and resource table scrolling: none
- [ ] Tour: title-bar close, next, back, return, cancel and discard/save choices: none as a complete group; tour state is tested by named cases in `HistoryTourTests.cpp`.
- [ ] Search and command palette: text entry, result selection, Up/Down and Enter: none
- [ ] Native file dialogs and their open/save/import/export answers: none
- [ ] Flow graph-specific controls: none; no flow-graph-specific panel was identified in `Source/Editor` during this pass.

The `none` entries remain unproven: they need interaction tests for the individual UI paths, including conditional controls and dynamic items. Some underlying document and tour operations have unit coverage, but those tests do not establish that their controls route input correctly. This inventory still needs a manual audit of custom canvas widgets and reflected scene fields; it is not an exhaustive proof.

## Additional literal controls

- [ ] Frame Graph: Buffers and barriers section: none
- [ ] Model Viewer: Lights section: none
- [ ] Outliner: inline rename (`##name`): none
- [ ] Library: filter (`##library_filter`): none
- [ ] Inspector: Inputs and Outputs sections: none
- [ ] Add-node search: query (`##q`) and each result (`##hit`): query and Enter covered by `search: type a query and press Enter to add a node` (SelfTest.cpp); clicking results is not covered.
- [ ] Command palette: query (`##pq`) and each result (`##cmd`): query and Enter covered by `palette: type Toggle grid and press Enter to change the grid` (SelfTest.cpp); clicking results is not covered.
