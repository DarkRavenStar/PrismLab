# Learning guides

Short guides that teach one part of the code, from the problem to the real code.
They are written the way you would explain the code to yourself a month from now: what is the problem, what is the smallest example, what does the picture look like, and then where exactly is it in the source.
Each guide links to the code it explains, and the code points back at its guide.

## The guides, in reading order

| Guide | Question it answers | Main header |
|---|---|---|
| [1. Data-oriented tables and handles](01-dod-tables-and-handles.md) | How are rows stored, and how does a name for a row survive reuse? | [HandlePool.h](../../engine/core/HandlePool.h) |
| [2. The entity store](02-entities.md) | How do entities with different components, queries, and deferred changes work? | [Entity.h](../../engine/entities/Entity.h) |
| [3. Metagen and reflection](03-metagen-and-reflection.md) | How does the engine know the fields of a struct without a runtime parser? | [Registry.h](../../engine/reflect/Registry.h) |
| [4. The job system](04-job-system.md) | How does work move between threads, and why can a job wait without deadlock? | [JobSystem.h](../../engine/jobs/JobSystem.h) |
| [5. The frame graph and the render backends](05-frame-graph-and-backends.md) | How is a frame planned, and how does one plan run on two GPU APIs? | [FrameGraph.h](../../source/render/framegraph/FrameGraph.h) |
| [6. The undo tree](06-undo-tree.md) | How can undo keep every branch, for every kind of data? | [UndoHistory.h](../../engine/undo/UndoHistory.h) |
| [7. Importing assets](07-asset-import.md) | How do glTF and MaterialX files become plain tables safely? | [GltfImport.h](../../source/render/GltfImport.h) |

Guides 1 to 4 are the foundation; 5 to 7 use them.
Read them in order the first time, then jump to the one you need.

## The pattern of every guide

1. **The problem**: what goes wrong without it.
2. **The idea**: the few rules the design follows, with a Mermaid diagram.
3. **A small example**: a few lines that run or are taken from a test.
4. **The real code**: links to the files and lines, in the order you would read them.
5. **Try it**: things to run, read or break.
6. **Without the VS Code extension**: how to open every link by hand.

## How the guides and the code point at each other

- A guide links to code with an ordinary Markdown link and a line fragment, for example [`CommandOp`](../../engine/entities/CommandBuffer.h#L40).
- The main header of a subsystem points at its guide in the second line of the file:

  ```cpp
  // engine/entities/Entity.h
  // Guide: docs/learn/02-entities.md
  ```

  Paths are relative to the repository root (or to the file).

## Opening the links

With the PrismLab C++ extension (`tools/vscode/prismlab-cpp`), the paths in comments are underlined: Ctrl+click opens the file, at the line when the path ends in `#L40`.
Links in a guide open the same way.

Without the extension:

- On GitHub, a guide's links open the file at the line (`#L40` is GitHub's own syntax).
  A path in a code comment is plain text there; copy it into the address bar after the branch name, or use the file finder (press `t` on a repository page).
- In VS Code, press Ctrl+P, paste the path, and press Enter; then Ctrl+G and the line number jumps to the line.
  Any editor with a "go to file" command works the same way.
- From a terminal, `code -g engine/entities/CommandBuffer.h:40` opens the file at the line (run it from the repository root).
- The widely used alternative for code comments is a full link to the file on GitHub, for example `// https://github.com/<owner>/<repo>/blob/<commit>/docs/learn/02-entities.md`.
  It works in every editor and in a browser, but it breaks when the file moves and it is long, which is why the short relative form is the default here.

## Keeping the links true

Line numbers drift when code is edited.
`python -I tools/check_doc_links.py` (run from the repository root) fails when:

- a link target does not exist, or its line is past the end of the file;
- a link whose text is a code span, such as the one on `Handle` in guide 1, no longer finds that name at the linked line;
- a `// Guide:` comment names a guide that does not exist, or a guide has no such comment in the code;
- a guide has no Mermaid diagram or no "Without the VS Code extension" section.

After moving code, run it and fix the lines it lists.

## Writing a new guide

1. Copy the section layout above.
2. Link every claim to the line that proves it; use a code span as the link text so the checker can verify it.
3. Add `// Guide: docs/learn/<file>.md` as the second line of the subsystem's main header (the header's own line numbers move down by one, so run the checker).
4. Add the guide to the table at the top of this page.
