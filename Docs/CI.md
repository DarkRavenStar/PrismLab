# CI, releases and editor setup

This page is for contributors and maintainers.
It says what the continuous integration (CI) builds and checks, how a release is cut and packaged, how to run the workflows offline, how to attach a GPU runner, and how to set up VS Code and Zed.
GitHub Actions builds, tests and packages PrismLab, and the same commands run on your machine.
Public repositories use GitHub-hosted runners at no cost; a private repository spends its free minutes.

Contents: [workflows](#workflows), [release archives](#release-archives), [running CI offline](#run-the-ci-offline-with-act), [a self-hosted GPU runner](#self-hosted-windows-runner-rtx-gpu-tests), [VS Code and Zed](#vs-code-and-zed).

## Workflows

Both workflows are in `.github/workflows/`.

- [ci.yml](../.github/workflows/ci.yml) runs on a push to `main`, on pull requests and by hand.
  Its jobs:
  - `linux-gcc`: configure, build and test the `linux-gcc` preset, then `Tools/lint.py`, `Tools/format.py --all --check` and `Tools/check_doc_links.py`.
  - `linux-asan-ubsan`:
    the same tests under AddressSanitizer and UBSan (the `linux-clang-asan-ubsan` preset).
  - `android-arm64`:
    compile only, the native `android-arm64` build with the runner's NDK; no APK and no tests.
  - `windows-msvc`: configure, build and test the `msvc` preset (`msvc-release`), then `Tools/lint.py` and `Tools/check_doc_links.py`.
  - The test jobs run the CPU and headless `ctest` with GPU tests excluded (`-E gpu`); GPU tests exit 77 without a GPU.
- [release.yml](../.github/workflows/release.yml) runs on a tag `v*` and by hand.
  - It runs `Tools/package_release.py --smoke-test` on Windows (`windows-x64` job) and, for the tools only, on Linux (`linux-tools` job).
  - A tag attaches the archives and the checksum files to the GitHub Release (`softprops/action-gh-release@v2`); a manual run keeps them as workflow artifacts.

To cut a release, tag a commit and push the tag:

```powershell
git tag v0.1.0
git push origin v0.1.0
```

## Release archives

`Tools/package_release.py` builds and packs the archives:

```powershell
python -IB Tools/package_release.py --out dist --smoke-test     # build, pack, then run from a clean temp folder
python -IB Tools/package_release.py --out dist --skip-build     # pack what is already built
```

`dist/` is git-ignored.
The archives:

- `prismlab-tools-win-x64.zip`: `prismlab_lint.exe`, `codeformat.exe`, `metagen.exe`, `README.txt`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`.
- `prismlab-editor-win-x64.zip`: `prismlab_editor.exe`, `prismlab_cli.exe`, the DLLs built beside them, `fonts/`, `tours/`, compiled `shaders/`, `Assets/`, `Examples/`, `README.txt`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`.
- `prismlab-tools-linux-x64.tar.gz`: the three tools and the same text files (the Linux job).
- `SHA256SUMS.txt`: in `sha256sum -c` format.
  The Linux job names its file `SHA256SUMS-linux.txt` (`--sums-name`), so two machines can upload to one release.

Packaging rules:

- The Windows jobs run on `windows-2022`.
- The packager never packs a path with a `Debug` folder.
- It fails, and never falls back to raw HLSL, when the editor build has no compiled `.spv` or `.dxil` shaders in `shaders/`.
- On Linux each tool is configured directly with `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release`; no preset is needed.
- The programs link the dynamic C runtime.
  Users need the Microsoft Visual C++ Redistributable 2015-2022 (x64), <https://aka.ms/vs/17/release/vc_redist.x64.exe>, if `VCRUNTIME140.dll` or `MSVCP140.dll` is reported missing; both `README.txt` files say so.

The smoke test unpacks every archive below the system temp folder, outside the repository.
It runs the programs with a `PATH` of the Windows folders only, so a missing DLL or a path into the repository fails it.

## Run the CI offline with act

[nektos/act](https://github.com/nektos/act) runs a workflow in Docker containers.
It runs Linux jobs only: `windows-msvc` and the Windows job of `release.yml` need a real Windows machine.

1. Install it once, start Docker Desktop and wait for "Engine running":

   ```powershell
   winget install nektos.act
   docker info                                     # must print a Server section
   ```

2. List the jobs, run a dry run, then run a job:

   ```powershell
   act --list -W .github/workflows/ci.yml          # parses the file; needs no Docker
   act -n -W .github/workflows/ci.yml -j linux-gcc # dry run
   act -W .github/workflows/ci.yml -j linux-gcc -P ubuntu-latest=catthehacker/ubuntu:act-latest
   ```

act reads the Git repository of the folder it runs in.
If a linked worktree fails with `unsupported extension: worktreeconfig`, run it from the main checkout.

## Self-hosted Windows runner (RTX GPU tests)

Hosted runners have no GPU, so the Vulkan and Direct3D 12 tests skip there.
Once the repository has a GitHub remote, a runner on your own PC can run them:

1. In the repository, open **Settings > Actions > Runners > New self-hosted runner > Windows x64**.
   Follow the download and `config.cmd --url ... --token ... --labels gpu,rtx` commands it shows.
2. Run `run.cmd` in a logged-in session, or install it as a service with the user account that owns the GPU (a service in session 0 may not see the GPU).
3. Add a job that targets the labels:

   ```yaml
   windows-gpu:
       runs-on: [self-hosted, windows, gpu]
       steps:
           - uses: actions/checkout@v4
             with: { submodules: recursive }
           - run: python -IB Tools/toolchains.py run msvc -- cmake --preset msvc
           - run: python -IB Tools/toolchains.py run msvc -- cmake --build --preset msvc-release
           - run: python -IB Tools/toolchains.py run msvc -- ctest --preset msvc-release --output-on-failure
   ```

Never run pull requests from forks on a self-hosted runner: they execute code on your machine.
Use `if: github.event.pull_request.head.repo.full_name == github.repository`, or run the job on `push` and `workflow_dispatch` only.

## VS Code and Zed

Both editors run the same commands, through `Tools/toolchains.py` (which finds Visual Studio) and `Tools/lint.py` and `Tools/format.py`.
clangd is the language server in both.
Run the task *prismlab: generate compile_commands.json* once; [`.clangd`](../.clangd) reads the file it writes.

The tasks, by editor:

- VS Code ([`.vscode/tasks.json`](../.vscode/tasks.json), [`.vscode/settings.json`](../.vscode/settings.json)); run them with *Terminal > Run Task*:
  - Configure: `msvc: configure`.
  - Build: `msvc: build (release)`.
  - Test: `msvc: test (release)`.
  - Lint: `prismlab: lint`.
  - Format the current file: `prismlab: format active file`.
  - Format check: `prismlab: format all (check)`.
- Zed ([`.zed/tasks.json`](../.zed/tasks.json), [`.zed/settings.json`](../.zed/settings.json)); run them with `task: spawn`:
  - Configure: `prismlab: configure (msvc)`.
  - Build: `prismlab: build (msvc-release)`.
  - Test: `prismlab: run tests (msvc-release)`.
  - Lint: `prismlab: lint`.
  - Format the current file: `prismlab: format current file`.
  - Format check: `prismlab: format all (check)`.
  - Build and start the editor: `Run Editor`.

The commands behind them:

- Configure: `python -IB Tools/toolchains.py run msvc -- cmake --preset msvc`.
- Build: `python -IB Tools/toolchains.py run msvc -- cmake --build --preset msvc-release`.
  The VS Code task runs `python -IB Tools/run_editor.py --release` instead, which fetches missing submodules and configures when needed, then runs this build.
- Test: `python -IB Tools/toolchains.py run msvc -- ctest --preset msvc-release --output-on-failure`.
- Lint: `python -IB Tools/lint.py`.
- Format the current file: `python -IB Tools/format.py --file <file>`.
- Format check: `python -IB Tools/format.py --all --check`.

Manual checklist, for each editor:

- [ ] Open the repository folder; the clangd status shows it indexing, with no "compile_commands.json not found".
- [ ] Open `Source/UI/Theme.cpp`:
      hover shows a type, go to definition on a `core::` name opens its header, a deliberate typo shows a diagnostic.
- [ ] Run configure, build, test, lint and format check from the task list; each ends with exit code 0.
- [ ] Format the current file on a messy copy of a `.cpp` file: it changes the file; on a clean file it changes nothing.
- [ ] `.hlsl` files highlight (Zed installs the `hlsl` extension on first open).
