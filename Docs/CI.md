# CI, releases and editor setup

GitHub Actions builds, tests and packages PrismLab; the same commands run on your machine.
Public repositories use GitHub-hosted runners at no cost; a private repository spends its free minutes.

## Workflows

| File | Runs on | Does |
| --- | --- | --- |
| [ci.yml](../.github/workflows/ci.yml) | push to `main`, pull requests, manual | `linux-gcc`, `linux-asan-ubsan` (the same tests under AddressSanitizer + UBSan), `android-arm64` (compile only, with the runner's NDK) and `windows-msvc` jobs: build, CPU and headless `ctest` (GPU tests excluded with `-E gpu`; they exit 77 without a GPU), `Tools/lint.py`, `Tools/check_doc_links.py`, and on Linux `Tools/format.py --all --check` |
| [release.yml](../.github/workflows/release.yml) | tag `v*`, manual | `Tools/package_release.py --smoke-test` on Windows and Linux; a tag attaches the archives and `SHA256SUMS*.txt` to the GitHub Release (`softprops/action-gh-release@v2`), a manual run keeps them as workflow artifacts |

Cut a release: `git tag v0.1.0; git push origin v0.1.0`.

## Release archives

```powershell
python -IB Tools/package_release.py --out dist --smoke-test     # build, pack, then run from a clean temp folder
python -IB Tools/package_release.py --out dist --skip-build     # pack what is already built
```

`dist/` is git-ignored.

- `prismlab-tools-win-x64.zip`: `prismlab_lint.exe`, `codeformat.exe`, `metagen.exe`, `README.txt`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`.
- `prismlab-editor-win-x64.zip`: `prismlab_editor.exe`, `prismlab_cli.exe`, the DLLs built beside them, `fonts/`, `tours/`, compiled `shaders/`, `Assets/`, `Examples/`, `README.txt`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`.
- `prismlab-tools-linux-x64.tar.gz`: the three tools and the same text files (Linux job).
- `SHA256SUMS.txt`: `sha256sum -c` format; the Linux job names its file `SHA256SUMS-linux.txt` (`--sums-name`) so two machines can upload to one release.

Packaging rules: the Windows jobs run on `windows-2022`.
The packager never packs a path with a `Debug` folder, and it fails (never falls back to raw HLSL) when the editor build has no compiled `.spv` or `.dxil` shaders in `shaders/`.
On Linux each tool is configured directly with `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release` (no preset needed).
The programs link the dynamic C runtime: users need the Microsoft Visual C++ Redistributable 2015-2022 (x64), <https://aka.ms/vs/17/release/vc_redist.x64.exe>, if `VCRUNTIME140.dll` or `MSVCP140.dll` is reported missing; both `README.txt` files say so.

The smoke test unpacks every archive below the system temp folder, outside the repository, and runs the programs with a PATH of the Windows folders only, so a missing DLL or a path into the repository fails it.

## Run the CI offline with act

[nektos/act](https://github.com/nektos/act) runs a workflow in Docker containers.
Linux jobs only: `windows-msvc` and `release.yml`'s Windows job need a real Windows machine.

```powershell
winget install nektos.act                       # once; start Docker Desktop and wait for "Engine running"
docker info                                     # must print a Server section
act --list -W .github/workflows/ci.yml          # parses the file; needs no Docker
act -n -W .github/workflows/ci.yml -j linux-gcc # dry run
act -W .github/workflows/ci.yml -j linux-gcc -P ubuntu-latest=catthehacker/ubuntu:act-latest
```

act reads the Git repository of the folder it runs in; run it from the main checkout if a linked worktree fails with `unsupported extension: worktreeconfig`.

## Self-hosted Windows runner (RTX GPU tests)

Hosted runners have no GPU, so the Vulkan and Direct3D 12 tests skip there.
Once the repository has a GitHub remote, a runner on this PC runs them:

1. Repository **Settings > Actions > Runners > New self-hosted runner > Windows x64**; follow the download and `config.cmd --url ... --token ... --labels gpu,rtx` commands it shows.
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
Use `if: github.event.pull_request.head.repo.full_name == github.repository` or run it on `push` and `workflow_dispatch` only.

## VS Code and Zed

Both editors run the same commands, through `Tools/toolchains.py` (finds Visual Studio) and `Tools/lint.py` / `Tools/format.py`.
clangd is the language server in both; run the task *generate compile_commands.json* once ([`.clangd`](../.clangd) reads it).

| Task | Command |
| --- | --- |
| Build | `python -IB Tools/toolchains.py run msvc -- cmake --build --preset msvc-release` (configure once with `--preset msvc`) |
| Test | `python -IB Tools/toolchains.py run msvc -- ctest --preset msvc-release --output-on-failure` |
| Lint | `python -IB Tools/lint.py` |
| Format current file | `python -IB Tools/format.py --file <file>` |
| Format check | `python -IB Tools/format.py --all --check` |

Files: [`.vscode/tasks.json`](../.vscode/tasks.json), [`.vscode/settings.json`](../.vscode/settings.json), [`.zed/tasks.json`](../.zed/tasks.json), [`.zed/settings.json`](../.zed/settings.json).

Manual checklist (each editor):

- [ ] Open the repository folder; the clangd status shows it indexing, no "compile_commands.json not found".
- [ ] Open `Source/UI/Theme.cpp`: hover shows a type, go to definition on a `core::` name opens its header, a deliberate typo shows a diagnostic.
- [ ] Run Build, Test, Lint, Format check from the task list (VS Code: *Terminal > Run Task*; Zed: `task: spawn`); each ends with exit code 0.
- [ ] Format current file on a messy copy of a `.cpp` file changes it; on a clean file changes nothing.
- [ ] `.hlsl` files highlight (Zed installs the `hlsl` extension on first open).
