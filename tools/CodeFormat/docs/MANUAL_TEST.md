# Manual test: codeformat opt-in

Run from the repository root. Expected results in the last column.

| # | Step | Expect |
|---|---|---|
| 1 | `CodeFormat.bat build` | prints `built: ...codeformat.exe and ...codeformat-cpp.vsix` |
| 2 | `formatter\build\msvc\Release\codeformat_tests.exe formatter\tests\golden` | `0 failures` |
| 3 | `python -I formatter\tests\test_cli.py formatter\build\msvc\Release\codeformat.exe` | no line starts with `FAIL` |
| 4 | `cd vscode; npm run test:unit` | `fail 0` |
| 5 | Copy a folder with a `.cpp` to a scratch place, `CodeFormat.bat init <scratch>`, `CodeFormat.bat format <scratch>\a.cpp` | the file changes (`(` on its own line, trailing commas) |
| 6 | Repeat step 5's `format`, then `CodeFormat.bat check <scratch>\a.cpp` | exit code 0, nothing listed (second run changes nothing) |
| 7 | Delete `<scratch>\.codeformat`, `check` a file with unaligned code | listed as plain clang-format difference, no codeformat passes applied |
| 8 | VS Code: `CodeFormat.bat install`, reload, open the scratch folder, break the indentation, Ctrl+S | file is formatted; with the marker deleted only clang-format applies |
| 9 | VS Code with better-cpp-syntax: open `vscode/test/fixtures/layout_colours.cpp` | lines 12 to 20 and 22 to 28 have the colours of lines 8 and 9 (function yellow, types teal); [picture](examples/layout_colours_before_after.png) |
| 10 | Settings, search `codeformat.parts` | four switches: Format, Initializers, Syntax, Lint; turn Lint off, reload: the `codeformat` marks in Problems go away |
| 11 | Open `vscode/test/fixtures/guide_links.cpp`, Ctrl+click the path in its comment | the guide opens |
| 12 | In an opted-in file, break the indentation of a line | after about a second an information mark (source `codeformat`) appears on it; Format Document removes it |
