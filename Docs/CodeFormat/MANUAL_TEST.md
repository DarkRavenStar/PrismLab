# Manual test: codeformat opt-in

This page is for anyone checking the formatter and its VS Code extension by hand, for example before a release.
Run the steps in order from `Tools/CodeFormat`.
Steps 1 to 4 are the automated suites; steps 5 to 12 are the opt-in behaviour, formatting on save and the editor features.
Each step names the result to expect.

1. Run `CodeFormat.bat build`.
   Expect: it prints `built: ...codeformat.exe and ...codeformat-cpp.vsix`.
2. Run `Formatter\build\msvc\Release\codeformat_tests.exe`.
   The golden folder is compiled into the program.
   Expect: `0 failures`.
3. Run `python -I Formatter\Tests\test_cli.py Formatter\build\msvc\Release\codeformat.exe`.
   Expect: no line starts with `FAIL`.
4. Run `cd vscode; npm run test:unit`.
   Expect: `fail 0`.
5. Copy a folder with a `.cpp` to a scratch place, then run `CodeFormat.bat init <scratch>` and `CodeFormat.bat format <scratch>\a.cpp`.
   Expect: the file changes (`(` on its own line, trailing commas).
6. Repeat step 5's `format`, then run `CodeFormat.bat check <scratch>\a.cpp`.
   Expect: exit code 0 and nothing listed (a second run changes nothing).
7. Delete `<scratch>\.codeformat`, then `check` a file with unaligned code.
   Expect: it is listed as a plain clang-format difference, and no codeformat passes are applied.
8. In VS Code, run `CodeFormat.bat install`, reload, open the scratch folder, break the indentation and press Ctrl+S.
   Expect: the file is formatted; with the marker deleted only clang-format applies.
9. In VS Code with better-cpp-syntax, open `vscode/test/fixtures/layout_colours.cpp`.
   Expect: lines 12 to 20 and 22 to 28 have the colours of lines 8 and 9 (function yellow, types teal); see the [picture](Examples/layout_colours_before_after.png).
10. Open the settings and search `codeformat.parts`.
    Expect: four switches (Format, Initializers, Syntax, Lint).
    Turn Lint off and reload: the `codeformat` marks in Problems go away.
11. Open `vscode/test/fixtures/guide_links.cpp` and Ctrl+click the path in its comment.
    Expect: the guide opens.
12. In an opted-in file, break the indentation of a line.
    Expect: after about a second an information mark (source `codeformat`) appears on it; Format Document removes it.
