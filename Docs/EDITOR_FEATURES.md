# Editor feature coverage (working inventory)

This is a source-based starting inventory, not proof that every editor feature works. Unchecked entries have no verified UI test mapping. Dynamic labels, custom widgets, commands and controls implemented outside `Source/Editor` need a manual audit. Backend tests alone do not prove a UI control. A named test denotes existing coverage, not a passing result in this run.

## Controls found in editor source

This section lists 142 ImGui calls in `Source/Editor` and `Source/UI` (124 with a literal label in `Source/Editor`, plus 18 more: Library, Inspector, Graph, viewport, tour and modal controls, the canvas hit area and colour picker, and the reflected Inspector fields), at the line numbers of this commit; the numbers drift when the files change, so search for the label. A label of `(dynamic)` is built at run time. Not counted: the status bar, the self-test caption bar and `render::DrawStatsWindow` (no caller), which draw text only.

### FrameGraphPanel.cpp

- [ ] `CollapsingHeader` `Buffers and barriers` (line 787): none
- [ ] `Begin` `Frame Graph` (line 826): none

### ModelViewerPanel.cpp

- [x] `InvisibleButton` `##picture_camera` (line 127): `ModelViewerPictureDragOrbitsAndKeepsTheWindow`, `ModelViewerPictureWheelZoomsWithoutScrolling`, `ModelViewerPictureDoubleClickGoesBackToTheFirstView`
- [ ] `BeginCombo` `Type` (line 162): none
- [ ] `ColorEdit4` `Colour` (line 189): none
- [ ] `DragFloat` `Intensity` (line 194): none
- [ ] `SliderFloat` `Azimuth` (line 198): none
- [ ] `SliderFloat` `Elevation` (line 201): none
- [ ] `SliderFloat` `Distance` (line 207): none
- [ ] `SliderFloat` `Cone` (line 214): none
- [ ] `Checkbox` `Casts shadows` (line 220): none
- [ ] `CollapsingHeader` `Lights` (line 228): none
- [ ] `Checkbox` `Use the model's lights` (line 236): none
- [ ] `Checkbox` `##enabled` (line 245): none
- [ ] `Checkbox` `Shadows` (line 261): none
- [ ] `SliderFloat` `Depth bias (texels)` (line 264): none
- [ ] `SliderFloat` `Normal bias (texels)` (line 268): none
- [ ] `SliderInt` `Filter radius (texels)` (line 272): none
- [ ] `InputText` `Model folder` (line 396): none
- [ ] `InputText` `Environment folder` (line 412): none
- [ ] `RadioButton` `Model materials` (line 430): none
- [ ] `RadioButton` `Open material graph` (line 433): none
- [ ] `SliderFloat` `Exposure` (line 438): none
- [ ] `SliderFloat` `Environment rotation` (line 442): none
- [ ] `Checkbox` `Orbit` (line 446): none
- [ ] `Begin` `Model Viewer` (line 460): none

### OutlinerPanel.cpp

- [ ] `MenuItem` `Add child` (line 311): none
- [ ] `MenuItem` `Rename` (line 318): none
- [ ] `MenuItem` `Make root` (line 325): none
- [ ] `MenuItem` `Delete` (line 332): none
- [x] `Checkbox` `##visible` (line 398): `OutlinerVisibilityCheckboxTakesTheClick`
- [ ] `Button` `Undo` (line 545): none
- [ ] `Button` `Redo` (line 557): none
- [ ] `Button` `Add` (line 571): none
- [ ] `Button` `Delete` (line 587): none
- [ ] `Button` `Save` (line 600): none
- [ ] `Button` `Load` (line 614): none
- [ ] `Button` `Discard and load` (line 624): none
- [ ] `Button` `Cancel` (line 633): none
- [ ] `Button` `Discard edits and show the model` (line 651): none
- [ ] `Button` `Replace file` (line 661): none
- [ ] `Button` `Cancel##save` (line 669): none
- [ ] `InputText` `##path` (line 679): none
- [ ] `Begin` `Outliner` (line 1079): none
- [ ] `InvisibleButton` `##root-drop` (line 1119): none

### PerformancePanel.cpp

- [ ] `Begin` `Performance` (line 250): none
- [ ] `Begin` `Performance HUD` (line 330): none

### Shortcuts.cpp

- [x] `Begin` `Keyboard shortcuts` (line 302): `F1OpensTheKeyboardShortcutsWindow`

### StressPanel.cpp

- [ ] `BeginCombo` `Instances` (line 297): none
- [ ] `Checkbox` `Orbit` (line 317): none
- [ ] `Checkbox` `Run` (line 320): none
- [ ] `RadioButton` `Map` (line 323): none
- [ ] `RadioButton` `3D` (line 326): none
- [ ] `Checkbox` `Viewport` (line 329): none
- [ ] `Begin` `Renderer Stress` (line 385): none

### Workspace.cpp

- [ ] `MenuItem` `Tooltips` (line 782): none
- [ ] `MenuItem` `Performance` (line 797): none
- [ ] `MenuItem` `Performance HUD` (line 804): none
- [ ] `BeginMenu` `Autosave` (line 924): none
- [ ] `BeginMenu` `Open recent` (line 952): none
- [ ] `BeginMenu` `Bundled Examples` (line 1039): none
- [ ] `BeginMenu` `File` (line 1060): none
- [ ] `MenuItem` `Quit` (line 1079): none
- [ ] `BeginMenu` `Edit` (line 1098): none
- [ ] `BeginMenu` `View` (line 1177): none
- [ ] `MenuItem` `Minimap` (line 1193): none
- [ ] `MenuItem` `Grid` (line 1205): none
- [ ] `MenuItem` `Zoom controls and status` (line 1217): none
- [ ] `BeginMenu` `Node` (line 1244): none
- [ ] `BeginMenu` `Help` (line 1271): none
- [ ] `MenuItem` `Command palette...` (line 1273): none
- [ ] `BeginMenu` `Tours` (line 1283): none
- [ ] `TreeNodeEx` `(dynamic)` (line 1520): Library category header, collapsible; none
- [ ] `Selectable` `##kind` (line 1548): none
- [ ] `Begin` `Library` (line 1587): none
- [ ] `DragFloat` `##v` (line 1702): none
- [ ] `BeginPopupContextItem` `(dynamic)` (line 1715): Inspector field context menu; none
- [ ] `MenuItem` `(dynamic)` (line 1720): Inspector field context menu, reset one component; none
- [ ] `MenuItem` `Reset to default` (line 1727): none
- [ ] `ColorEdit3` `##c` (line 1747): none
- [ ] `Checkbox` `##b` (line 1772): none
- [ ] `DragInt` `##i` (line 1787): none
- [ ] `DragFloat` `##f` (line 1803): none
- [ ] `CollapsingHeader` `Node` (line 1948): none
- [ ] `Checkbox` `Thumbnail` (line 1965): none
- [ ] `Checkbox` `Bypass` (line 1973): none
- [ ] `Checkbox` `Preview this` (line 1981): none
- [ ] `CollapsingHeader` `Inputs` (line 2002): none
- [x] `Button` `Reset all inputs` (line 2035): `Reset all inputs restores every changed input as one undo step` (SelfTest.cpp)
- [ ] `CollapsingHeader` `Outputs` (line 2056): none
- [ ] `Begin` `Inspector` (line 2094): none
- [ ] `Begin` `Viewport` (line 2337): none
- [ ] `InvisibleButton` `##viewport_input` (line 2380): Viewport panel mouse input; none
- [ ] `Begin` `Log` (line 2394): none
- [ ] `SmallButton` `Clear` (line 2401): none
- [ ] `MenuItem` `(dynamic)` (line 2638): graph value-field context menu, reset one component (tooltip "Put this component back to the default of its node type."); none
- [x] `MenuItem` `Reset to default` (line 2643): `right-click on a field resets it from the menu` (SelfTest.cpp)
- [ ] `MenuItem` `Reset all inputs` (line 2655): none
- [ ] `MenuItem` `Add node...` (line 2723): none
- [ ] `MenuItem` `Bypass` (line 2740): none
- [ ] `MenuItem` `Frame selection` (line 2748): none
- [ ] `MenuItem` `Preview this node` (line 2756): none
- [ ] `MenuItem` `Cut` (line 2768): none
- [ ] `MenuItem` `Copy` (line 2776): none
- [ ] `MenuItem` `Paste` (line 2784): none
- [ ] `MenuItem` `Duplicate` (line 2792): none
- [ ] `MenuItem` `Delete` (line 2800): none
- [ ] `MenuItem` `Delete and reconnect` (line 2808): none
- [ ] `Begin` `Graph` (line 2822): the node canvas window; none
- [ ] `Begin` `##add_node_search` (line 3122): none
- [ ] `Begin` `Preferences` (line 3185): none
- [ ] `Checkbox` `Idle power-save (15 FPS when idle)` (line 3192): none
- [ ] `Checkbox` `Performance HUD` (line 3199): none
- [ ] `SliderFloat` `##ui_scale` (line 3212): none
- [ ] `Button` `Reset` (line 3223): none
- [ ] `InputInt` `Autosave (seconds, 0 = off)` (line 3233): Preferences, typed or +/- step; none
- [ ] `Begin` `##command_palette` (line 3386): none
- [ ] `Begin` `History` (line 3706): none
- [ ] `BeginPopupModal` `Start the tour?` (line 3896): modal frame, its three buttons have rows above; none
- [ ] `Button` `Save first` (line 3903): none
- [ ] `Button` `Discard and start` (line 3915): none
- [ ] `Button` `Cancel` (line 3925): none
- [ ] `Button` `Return to the tour` (line 3982): none
- [ ] `Button` `Back` (line 3995): none
- [ ] `Button` `Start` (line 4007): tour player, one call: the label switches between Start and Next; none
- [ ] `Begin` `Tour` (line 4078): none
- [ ] `Button` `Cancel the tour` (line 4088): none
- [ ] `Button` `Close` (line 4109): tour player, one call: the label switches between Stop and Close; none
- [ ] `BeginPopupModal` `Unsaved changes` (line 4203): modal frame (title is a constant), its Save, Discard and Cancel buttons have rows above; none
- [ ] `Button` `Save` (line 4244): none
- [ ] `Button` `Discard` (line 4253): none
- [ ] `Button` `Cancel` (line 4260): none
- [ ] `BeginPopupModal` `Recover last session` (line 4294): modal frame (title is a constant), its Recover and Discard buttons have rows above; none
- [ ] `Button` `Recover` (line 4306): none
- [ ] `Button` `Discard` (line 4310): none
- [ ] `Selectable` `##path` (line 4623): none

### CanvasDraw.cpp (Source/UI)

- [ ] `ColorPicker3` `##color` (line 3042): colour picker popup of a card swatch: none
- [ ] `InvisibleButton` `##node_canvas` (line 3205): canvas hit area, every canvas gesture starts here: none

### Inspector.cpp (Source/UI)

- [ ] `DragScalar` `##v` (line 278): reflected integer field (Outliner record: Model Instance, Source Node): none
- [ ] `DragFloat` `##v` (line 1702): reflected float field (`NodeSettings` Width): none
- [ ] `DragScalarN` `##v` (line 389): reflected float array (Outliner Position, Rotation, Scale): none
- [ ] `TreeNodeEx` `(dynamic)` (line 586): reflected group header (Local transform of the Outliner record): none

## Listed gestures and shortcuts

These are the gesture rows in `Shortcuts.cpp`; command-defined shortcuts also require an audit.

- [x] General: Ctrl+P - Command palette: `ControlPOpensAndEscapeClosesTheCommandPalette`
- [x] General: Ctrl+Y - Redo: `ControlYRedoesAGraphEdit`
- [ ] General: Alt+F4 - Quit: none
- [ ] General: Up, Down, Enter - Choose and run in a search popup: none
- [ ] General: Escape - Close a popup: none
- [x] General: Shift+drag a number - Change it in ten times finer steps: `Shift drags a field ten times finer and a field drag starts no box select` (SelfTest.cpp)
- [x] General: Double-click a number - Type its value: `double-click on a number types a value, Enter commits it` (SelfTest.cpp)
- [x] Graph: Ctrl+A - Select all: `A and Ctrl+A select every node` (SelfTest.cpp)
- [x] Graph: Alt+A - Clear the selection: `graph: Alt+A clears selection` (SelfTest.cpp)
- [ ] Graph: Delete - Delete the selected link, frames or nodes: node covered by `graph: Delete removes the selected node` (SelfTest.cpp); links and frames remain uncovered.
- [ ] Graph: Ctrl+Backspace - Delete and reconnect, like Ctrl+Delete: none
- [x] Graph: Ctrl+D - Duplicate the selected nodes: `graph: Ctrl+D duplicates the selected node` (SelfTest.cpp)
- [x] Graph: Middle drag, Space+drag, right drag - Pan the view: `UiMouseAndSpaceDragsPanWithoutOpeningTheContextMenu`
- [x] Graph: Wheel - Zoom: `wheel zooms at the cursor (the world point under it stays put)` (SelfTest.cpp)
- [x] Graph: Two-finger scroll - Pan the view: `UiATouchpadScrollPansBothAxesAndKeepsTheZoom` (wheel-pan input)
- [ ] Graph: Touchpad pinch - Zoom around the pointer: none
- [ ] Graph: Click or drag the minimap - Move the view: none
- [ ] Graph: Click - Select a node, a frame or a link: none
- [x] Graph: Shift+click - Add a node to the selection: `Shift+click adds a node to the selection and never removes it` (SelfTest.cpp)
- [x] Graph: Ctrl+click - Add or remove a node: `Ctrl+click adds a node and takes a selected one out` (SelfTest.cpp)
- [x] Graph: Ctrl+Shift+click - Preview a node: `Ctrl+Shift+click makes a node the previewed one and keeps the selection` (SelfTest.cpp)
- [x] Graph: Drag empty space - Box select: `box select selects the nodes it touches` (SelfTest.cpp)
- [x] Graph: Shift, Ctrl or Alt+box - Add to, invert or remove from the selection: `Shift+drag adds the box to the selection; Ctrl+drag inverts the selection of what the box covers; Alt+drag removes the box from the selection` (SelfTest.cpp)
- [ ] Graph: Drag a node - Move; onto a link to put it in: none
- [ ] Graph: Ctrl while moving - Snap to the grid: none
- [x] Graph: Alt while moving - Do not put the node into a link: `UiAltHeldDuringANodeDragOnlyMovesTheNode`, `UiAltLetGoDuringANodeDragBringsTheInsertBack`
- [x] Graph: Drag a socket - Make a link: `dragging output to input connects compatible sockets` (SelfTest.cpp)
- [x] Graph: Alt+click a link or socket - Remove its links: `UiAnAltClickOnALinkRemovesIt`, `UiAnAltClickOnASocketRemovesAllItsLinksInOneFrame`
- [x] Graph: Escape or right click - Cancel a left drag: `UiEscapeCancelsANodeDrag`, `UiRightClickCancelsANodeDragAndOpensNoMenu`
- [ ] Graph: Right click - Context menu; on a value field, reset it: empty canvas request covered by `UiRightClickOnEmptyCanvasOpensAContextMenuWithoutPanning`; value-field reset covered by `right-click on a field resets it from the menu` (SelfTest.cpp).
- [ ] Graph: Double-click empty space - Add a node: none
- [x] Graph: Click a switch or colour - Switch it, or open the colour picker: `clicking a bool field toggles it, undo restores; clicking a colour field opens the picker that changes the colour` (SelfTest.cpp)
- [x] Outliner: Ctrl+click - Add or remove a node: `outliner: ctrl-click adds a row to the selection` (SelfTest.cpp)
- [ ] Outliner: Double-click, F2 - Rename: none
- [x] Outliner: Drag onto a node - Make it a child: `outliner: dragging a row onto another reparents it (second undo step)` (SelfTest.cpp)
- [ ] Outliner: Right click - Context menu: none
- [ ] Outliner: Delete - Delete the selected nodes: none
- [x] Outliner: Ctrl+Z - Undo a scene edit: `outliner: Ctrl+Z with the outliner focused undoes the scene only, not the material graph` (SelfTest.cpp)
- [x] Outliner: Ctrl+Shift+Z, Ctrl+Y - Redo a scene edit: `outliner: Ctrl+Y redoes the scene rename`; `outliner: Ctrl+Shift+Z redoes the scene rename` (SelfTest.cpp)
- [x] Viewer: Left drag - Orbit the model: ModelViewerPictureDragOrbitsAndKeepsTheWindow
- [x] Viewer: Wheel - Zoom: ModelViewerPictureWheelZoomsWithoutScrolling
- [x] Viewer: Double-click - Return to the first view: ModelViewerPictureDoubleClickGoesBackToTheFirstView

## Keys and gestures outside the shortcuts table

The rows above come from `Shortcuts.cpp`. These exist in the code and are not in that table.

- [ ] Key: Android and OHOS back key - closes the top popup, else asks to quit (`HandleBackKey`, `EditorHost.cpp`): none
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

## Other existing interaction coverage

- [x] Graph zoom, pan, selection, links and node fields: individually named above where the full gesture is covered by `Source/Editor/SelfTest.cpp`.
- [x] Outliner visibility: `OutlinerVisibilityCheckboxTakesTheClick`.
- [x] Keyboard shortcuts window: `F1OpensTheKeyboardShortcutsWindow`.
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
- [ ] Menu `Clearcoat car paint PBR material` (Help > Tours): none
- [ ] Menu `Emissive energy core PBR material` (Help > Tours): none
- [ ] Menu `Matte ceramic PBR material` (Help > Tours): none
- [ ] Menu `Procedural anodized metal PBR material` (Help > Tours): none
- [ ] Menu `Model Viewer, Outliner and lights` (Help > Tours): none
- [ ] Menu `Renderer stress and Frame Graph` (Help > Tours): none
- [ ] Menu `Complete Feature Showcase` (Help > Tours): none
- [ ] Menu `Editor graph features` (Help > Tours, the tenth bundled tour, `all_features.tour.json`): none; it has no palette command
- [ ] Menu `Bundled Examples`, each of the five `.mtlx` files (File menu): none

- [x] Palette `Edit: Undo` (Ctrl+Z): `palette: Edit: Undo` (SelfTest.cpp)
- [x] Palette `Edit: Redo` (Ctrl+Shift+Z): `palette: Edit: Redo` (SelfTest.cpp)
- [ ] Palette `Edit: Earlier state (any branch)` (Ctrl+Alt+Z): none
- [ ] Palette `Edit: Later state (any branch)` (Ctrl+Alt+Shift+Z): none
- [ ] Palette `View: History (undo tree)`: none
- [ ] Palette `Help: Tour - node editor basics`: none
- [ ] Palette `Help: Tour - brushed copper PBR material`: none
- [ ] Palette `Help: Tour - clearcoat car paint PBR material`: none
- [ ] Palette `Help: Tour - emissive energy core PBR material`: none
- [ ] Palette `Help: Tour - matte ceramic PBR material`: none
- [ ] Palette `Help: Tour - procedural anodized metal PBR material`: none
- [ ] Palette `Help: Tour - model viewer, outliner and lights`: none
- [ ] Palette `Help: Tour - renderer stress and Frame Graph`: none
- [ ] Palette `Help: Tour - complete feature showcase`: none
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
- [ ] Palette `View: Reset Dock Layout`: none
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
- [ ] Palette `Edit: Preferences`: none
- [ ] Palette `View: Toggle Idle Power-Save`: none
- [ ] Palette `View: Toggle Performance HUD`: none
- [ ] Palette `View: Performance`: none
- [ ] Palette `View: UI Scale Increase`: none
- [ ] Palette `View: UI Scale Decrease`: none
- [ ] Palette `View: UI Scale Reset`: none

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

The `none` entries remain unproven: they need interaction tests for the individual UI paths, including conditional controls and dynamic items. Some underlying document and tour operations have unit coverage, but those tests do not establish that their controls route input correctly. This inventory still needs a manual audit of custom canvas widgets and reflected scene fields; it is not an exhaustive proof.

## Command-line options

The editor's options are the reflected struct `AppOptions` (`Source/Editor/AppOptions.h`); each field is the flag `--app.<name>`, and the older spelling in brackets, `(alias ...)`, is an alias. `--help` lists them with their tooltips, and an unknown flag is an error. A packaged app also reads extra arguments from `arguments.txt` (`EditorHost.cpp`). None of these is exercised by a tour; `tour-path`, `tour-step-count` and `tour-frame-prefix` play tours, and `open-panel` and `scene` share names with the tour fields.

- [ ] `--app.is-smoke-run` (alias `--smoke`)
- [ ] `--app.is-self-test` (alias `--selftest`)
- [ ] `--app.self-test-frame-prefix` (alias `--selftest-frames`)
- [ ] `--app.should-start-profiler` (alias `--profile`)
- [ ] `--app.zone-summary-path` (alias `--zone-summary`)
- [ ] `--app.screenshot-path` (alias `--screenshot`)
- [ ] `--app.tour-frame-prefix` (alias `--tour-frames`)
- [ ] `--app.screenshot-after-frames` (alias `--after`)
- [ ] `--app.size` (alias `--size`)
- [ ] `--app.ui-scale` (alias `--ui-scale`)
- [ ] `--app.is-fullscreen` (alias `--fullscreen`)
- [ ] `--app.should-report-timing` (alias `--report-timing`)
- [ ] `--app.should-show-performance-hud` (alias `--perf-hud`)
- [ ] `--app.should-disable-frame-limit` (alias `--no-frame-limit`)
- [ ] `--app.scene` (alias `--scene`)
- [ ] `--app.renderer-name` (alias `--renderer`)
- [ ] `--app.demo-name` (alias `--demo`)
- [ ] `--app.select-nodes` (alias `--select`)
- [ ] `--app.open-panel` (alias `--open`)
- [ ] `--app.zoom` (alias `--zoom`)
- [ ] `--app.focus-node` (alias `--focus`)
- [ ] `--app.should-reset-layout` (alias `--reset-layout`)
- [ ] `--app.worker-thread-count` (alias `--jobs`)
- [ ] `--app.tour-path` (alias `--tour`)
- [ ] `--app.import-path` (alias `--import`)
- [ ] `--app.tour-step-count` (alias `--tour-steps`)
- [ ] `--help` and the errors for unknown flags (`reflect::CommandLine`)
- [ ] Environment variables: `PRISMLAB_MODELS` and `PRISMLAB_ENVIRONMENTS` (start folders of the Model Viewer, `ModelViewerPanel.cpp`), `PRISMLAB_CPU_CANVAS` (draw the canvas on the CPU, `EditorHost.cpp`), `PRISMLAB_PLANNED_BARRIERS` (`0` disables planned barriers, `Source/Render/Device.cpp`)
- [ ] The separate `prismlab_cli` tool (`Source/Cli/CLIOptions.h`): `--cli.import-mtlx`, `--cli.export-mtlx`, `--cli.hlsl`, `--cli.material`, `--cli.sample`, `--cli.cache-lines`, `--cli.cache-line-bytes`, `--version`, `--help`

## Tour model

A tour is a `.tour.json` file ([Docs/WRITING_TOURS.md](WRITING_TOURS.md) has the format; the types are in `Source/Editor/Tour.h`). A tour step edits the document through `IDocument` or a panel setup; no step drives a widget, so a tour does not prove that a control works. One test, `EveryBundledTourPlaysToItsEndAndBackInTheEditor` (`HistoryTourTests.cpp`), plays every bundled tour in a headless workspace.

- [ ] `TourCommand`: `NONE`, `ADD_NODE`, `CONNECT`, `SET_VALUE`, `MOVE_NODE`, `SET_ACTIVE`, `UNDO`, `REDO`, `JUMP_TO_STEP`
- [ ] `TourValueType`: `FLOAT`, `INT`, `BOOL`, `VECTOR2`, `VECTOR3`, `COLOR3` (no bundled tour sets an `INT`, `BOOL`, `VECTOR2` or `VECTOR3` value)
- [ ] Panel targets (`m_Highlight`, `TOUR_PANEL_TARGETS`): `library`, `inspector`, `history`, `canvas`, `viewport`, `log`, `outliner`, `model_viewer`, `frame_graph`, `stress`, `menu`, or `node:N`
- [ ] Panel setups (`m_OpenPanel`, `TOUR_PANEL_SETUPS`): `framegraph`, `history`, `model-viewer`, `model-viewer-graph`, `stress`, `stress-3d`, `stress-viewport`
- [ ] Bundled tours (`BUNDLED_TOURS`, Help > Tours, 10): node editor basics, brushed copper, clearcoat car paint, emissive energy core, matte ceramic, procedural anodized metal, Model Viewer and Outliner, renderer stress and Frame Graph, Complete Feature Showcase, Editor graph features

## Additional literal controls

- [ ] Outliner: inline rename (`##name`, OutlinerPanel.cpp): none
- [ ] Library: filter (`##library_filter`): none
- [ ] Add-node search: query (`##q`) and each result (`##hit`): query and Enter covered by `search: type a query and press Enter to add a node` (SelfTest.cpp); clicking results is not covered.
- [ ] Command palette: query (`##pq`) and each result (`##cmd`): query and Enter covered by `palette: type Toggle grid and press Enter to change the grid` (SelfTest.cpp); clicking results is not covered.
- [ ] Inspector (`Source/UI/Inspector.cpp`): enum combo `##v` (line 314) and boolean checkbox `##v` (line 349): none
- [x] Canvas value field (`Source/UI/CanvasDraw.cpp`): text entry `##value` (line 3024): `double-click on a number types a value, Enter commits it` (SelfTest.cpp)
