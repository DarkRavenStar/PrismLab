# Learning guides

Short guides that teach one part of the code, from the problem to the real code.
Each guide links to the code it explains, and the code points back at its guide.

## How the two point at each other

- A guide links to code with an ordinary Markdown link and a line fragment: `[the buffer](../../engine/entities/CommandBuffer.h#L40)`.
- A source file points at its guide in a comment, in two lines at most:

  ```cpp
  // Guide: docs/learn/command-buffer.md
  // Code:  ../../engine/entities/CommandBuffer.h#L40
  ```

  Paths are relative to the file, or to the repository root.

## Opening the links

With the PrismLab C++ extension (`tools/vscode/prismlab-cpp`), the paths in comments are underlined: Ctrl+click opens the file, at the line when the path ends in `#L40`.
Links in a guide open the same way.

Without the extension:

- On GitHub, a guide's links open the file at the line (`#L40` is GitHub's own syntax).
  A path in a code comment is plain text there; copy it into the address bar after the branch name, or use the file finder (press `t` on a repository page).
- In VS Code, press Ctrl+P, paste the path, and press Enter; then Ctrl+G and the line number jumps to the line.
  Any editor with a "go to file" command works the same way.
- The widely used alternative for code comments is a full link to the file on GitHub, for example `// https://github.com/<owner>/<repo>/blob/<commit>/docs/learn/command-buffer.md`.
  It works in every editor and in a browser, but it breaks when the file moves and it is long, which is why the short relative form is the default here.
