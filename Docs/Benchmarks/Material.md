# Material shader compile: DXC child process against in-process

This page is for anyone choosing how `ShaderService` compiles HLSL: DXC as a child process or in the process.
It records the measurements behind the default, which is in-process.

## Reproduce

```
prismlab_material_dxc_bench [--repeat N] [--batch K]
```

Source: [Bench/DXCBench.cpp](../../Source/Material/Bench/DXCBench.cpp) (shared graph builder [Bench/ChainMaterial.h](../../Source/Material/Bench/ChainMaterial.h)).
The numbers below were recorded on 2026-11-08; the page does not record which build was measured.
The two paths: [DXCInProcess.cpp](../../Source/Material/DXCInProcess.cpp) and `RunCompileJob` in [ShaderService.cpp](../../Source/Material/ShaderService.cpp).

Summary of the results below (one machine, one run):

- In-process compiles give 1.87 to 2.30 times the throughput of the child process.
- A compile call takes 22.9 ms in process against 46.5 ms as a child process (DXIL, one worker); SPIR-V 31.5 against 57.7 ms.
- Both paths scale to about 4 workers (3.6x to 4.0x at 4 workers).

## What was measured

- Material:
  200-node chain, 451 IR instructions, 22.1 KB of HLSL (self-contained, textures declared).
  The 20.8 KB of the first recording predates a change of the HLSL output; the size is deterministic, and a run on 2026-12-21 printed 22.1 KB.
- Targets: DXIL with `-T ps_6_0`, and SPIR-V with `-spirv -fspv-target-env=vulkan1.1`.
  Both use `-HV 2021`.
- Child-process path:
  `dxc.exe` started per compile, source and results through temporary files.
- In-process path:
  `dxcompiler.dll` loaded once, `IDxcCompiler3::Compile` ([IDxcCompiler3](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872/include/dxc/dxcapi.h#L834), [DxcBuffer](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872/include/dxc/dxcapi.h#L247), result kind [DXC_OUT_OBJECT](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872/include/dxc/dxcapi.h#L726)), one compiler instance per calling thread.
  The line numbers are those of the header in the Vulkan SDK used for the measurement.
  They have not been compared with the pinned commit.
- Concurrency:
  1, 2 and 4 blocking threads of the job system (`jobs::SubmitBlocking`), one compile per thread at a time.
- Every compile gets a distinct text (a trailing comment), so no cache answers it.
- Cold = service creation to the end of its first compile (in-process: includes loading the library and creating the first compiler instance).
  The operating system's file cache is not dropped, so a cold child process is cold for the process, not for the disk.
- Warm = batches of 16 compiles after that.
  - "warm 1st" is the first batch.
  - "warm wall" is the best of the first batch and 5 further batches.
  - "ms/compile" is warm wall divided by 16.
  - "mean call" is the mean time inside the compile call.

Machine and tools:

- Intel Core i7-14700KF (20 cores, 28 threads), Windows 11 Home, nothing else running.
- MSVC 19.40 (toolset 14.40.338), release build.
- DXC 1.8.0.4973 (8f5595872) from Vulkan SDK 1.4.321.1.
  It supplied `dxc.exe` and `dxcompiler.dll`.

## Process start-up alone

`dxc -?` (loads `dxcompiler.dll`, prints help, exits), 15 runs after one first run, measured from the benchmark process:

| first run | warm median | warm minimum |
|---|---|---|
| 22.8 ms | 17.5 ms | 16.9 ms |

## Results (all times in ms)

| mode | target | workers | cold | warm 1st | warm wall | ms/compile | mean call |
|---|---|---|---|---|---|---|---|
| process | DXIL | 1 | 49.2 | 815.3 | 774.3 | 48.39 | 46.5 |
| process | DXIL | 2 | 48.2 | 394.8 | 394.8 | 24.67 | 47.1 |
| process | DXIL | 4 | 48.4 | 213.6 | 213.6 | 13.35 | 50.5 |
| process | SPIR-V | 1 | 63.0 | 979.8 | 966.2 | 60.39 | 57.7 |
| process | SPIR-V | 2 | 75.8 | 489.4 | 481.6 | 30.10 | 57.9 |
| process | SPIR-V | 4 | 61.1 | 259.0 | 255.5 | 15.97 | 61.4 |
| in-process | DXIL | 1 | 29.2 | 390.0 | 367.9 | 23.00 | 22.9 |
| in-process | DXIL | 2 | 26.4 | 187.0 | 181.4 | 11.34 | 22.5 |
| in-process | DXIL | 4 | 27.1 | 96.1 | 92.8 | 5.80 | 22.8 |
| in-process | SPIR-V | 1 | 36.4 | 511.3 | 506.3 | 31.64 | 31.5 |
| in-process | SPIR-V | 2 | 36.8 | 266.8 | 257.6 | 16.10 | 31.8 |
| in-process | SPIR-V | 4 | 39.5 | 138.7 | 131.8 | 8.24 | 32.5 |

Compiler instances created by the in-process runs: 1, 2 and 4 for 1, 2 and 4 workers.

Derived from the table:

- Throughput, in-process against child process:
  - DXIL at 1, 2 and 4 workers: 2.10x, 2.18x and 2.30x.
  - SPIR-V at 1, 2 and 4 workers: 1.91x, 1.87x and 1.94x.
- Time inside the compile call with one worker:
  - DXIL: 46.5 to 22.9 ms.
  - SPIR-V: 57.7 to 31.5 ms.
- That difference is 23.6 and 26.2 ms.
  It is more than the process start-up measured alone, which is 17.5 ms.
  How the rest splits between temporary-file round trips and process teardown is not known.
- Cold first compile:
  - DXIL: 49.2 to 29.2 ms.
  - SPIR-V: 63.0 to 36.4 ms.
- Scaling from 1 to 4 workers:
  - Child process: 3.6x for DXIL and 3.8x for SPIR-V.
  - In-process: 4.0x for DXIL and 3.8x for SPIR-V.

These numbers come from one machine and one run of the benchmark (best of 5 batches inside it).
Other hardware, DXC versions and materials were not measured.

## Behaviour facts that go with the numbers

- `ShaderServiceDesc::m_UseInProcessCompiler` is `true` by default.
  The service falls back to the child process in three cases:
  - The DXC API header was not found at configure time.
  - The target is not Windows.
  - `dxcompiler.dll` cannot be loaded next to `dxc.exe`.

  When no DXC is found at all there is no child process either: SPIR-V compiles then use glslang if it is built in.
- One `IDxcCompiler3` per thread that compiles, created on its first compile.
  DXC's `DxcCreateInstance` is thread-safe, but the objects it creates are not.
  The DXC documentation advises using an object on the thread that created it.
  It also advises keeping the library loaded for the program's life ([Using dxc.exe and dxcompiler.dll](https://github.com/microsoft/DirectXShaderCompiler/wiki/Using-dxc.exe-and-dxcompiler.dll)).
- An in-process compile cannot be interrupted.
  A queued compile that is superseded or cancelled is skipped.
  A running one finishes and its result is discarded.
  The child-process path terminates the running process instead.
- The DXC header comes from the Vulkan SDK (`$VULKAN_SDK/Include/dxc/dxcapi.h`) and is not copied into the repository.

## Timing run 2026-12-21

Commit `c787bc53ea`, build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
The new column is the median of the runs given for each benchmark; the old column is the value the page held before, or - when it held none.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only; the [full table of this run](Timing_2026-12-21.md) lists every number.

### `prismlab_material_blob_copy_bench` `--repeat 15`

Command: `build\msvc\bin\Release\prismlab_material_blob_copy_bench.exe --repeat 15`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| blob KiB 512: copy assign | - | 7091.4 | ns |
| blob KiB 512: copy construct | - | 8010.9 | ns |
| blob KiB 512: share handout | - | 12.2 | ns |
| blob KiB 512: publish by move | - | 38 | ns |
| blob KiB 512: publish by copy | - | 8216.4 | ns |

5 of 15 numbers shown.

### `prismlab_material_bench`

Command: `build\msvc\bin\Release\prismlab_material_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| nodes 2000: lower | - | 0.301 | ms |
| nodes 2000: opt | - | 0.172 | ms |
| nodes 2000: hlsl | - | 0.276 | ms |
| nodes 2000: total | - | 0.748 | ms |
| nodes 2000: instrs | - | 4501 | instructions |
| nodes 2000: hlsl | - | 185.7 | KB |

6 of 18 numbers shown.
