# Material shader compile: DXC child process against in-process

Measured facts for `ShaderService`'s two compile paths.
What the numbers mean for the design is not recorded here.

## What was measured

- Material: 200-node chain, 451 IR instructions, 20.8 KB of HLSL (self-contained, textures declared).
- Targets: DXIL (`-T ps_6_0`) and SPIR-V (`-spirv -fspv-target-env=vulkan1.1`), both with `-HV 2021`.
- Child-process path: `dxc.exe` started per compile, source and results through temporary files.
- In-process path: `dxcompiler.dll` loaded once, `IDxcCompiler3::Compile` ([IDxcCompiler3](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872/include/dxc/dxcapi.h#L834), [DxcBuffer](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872/include/dxc/dxcapi.h#L247), result kind [DXC_OUT_OBJECT](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872/include/dxc/dxcapi.h#L726)), one compiler instance per calling thread.
  The line numbers are those of the header in the Vulkan SDK that was used; that they are identical at the pinned commit is **Unverified**.
- Concurrency: 1, 2 and 4 blocking threads of the job system (`JobSystem::SubmitBlocking`), one compile per thread at a time.
- Every compile gets a distinct text (a trailing comment), so no cache answers it.
- Cold = service creation to the end of its first compile (in-process: includes loading the library and creating the first compiler instance).
  The operating system's file cache is not dropped, so a cold child process is cold for the process, not for the disk.
- Warm = batches of 16 compiles after that: "warm 1st" is the first batch, "warm wall" the best of 5 further batches, "ms/compile" is warm wall divided by 16, "mean call" the mean time inside the compile call.

Machine and tools:

- Intel Core i7-14700KF (20 cores, 28 threads), Windows 11 Home, no other build ran during the measurement.
- MSVC 19.40 (toolset 14.40.338), release build.
- DXC 1.8.0.4973 (8f5595872) from Vulkan SDK 1.4.321.1 (`dxc.exe` and `dxcompiler.dll`).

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

- Throughput, in-process against child process: 2.10x, 2.18x and 2.30x for DXIL at 1, 2 and 4 workers; 1.91x, 1.87x and 1.94x for SPIR-V.
- Time inside the compile call: 46.5 to 22.9 ms (DXIL) and 57.7 to 31.5 ms (SPIR-V) with one worker.
- That difference (23.6 and 26.2 ms) is more than the process start-up measured alone (17.5 ms); how the rest splits between temporary-file round trips and process teardown is **Unverified**.
- Cold first compile: 49.2 to 29.2 ms (DXIL) and 63.0 to 36.4 ms (SPIR-V).
- Scaling from 1 to 4 workers: child process 3.6x (DXIL) and 3.8x (SPIR-V); in-process 4.0x and 3.8x.

These are one machine's numbers from one run of the benchmark (best-of-5 batches inside it).
Other hardware, DXC versions and materials are not covered.

## Reproduce

```
prismlab_dxc_bench [--repeat N] [--batch K]
```

Source: [bench/DxcBench.cpp](bench/DxcBench.cpp) (shared graph builder [bench/ChainMaterial.h](bench/ChainMaterial.h)), at commit 3c9d855 of this repository.
The two paths: [DxcInProcess.cpp](DxcInProcess.cpp) and `RunCompileJob` in [ShaderService.cpp](ShaderService.cpp).

## Behaviour facts that go with the numbers

- `ShaderServiceDesc::m_UseInProcessCompiler` is `true` by default; the service falls back to the child process when the DXC API header was not found at configure time, the target is not Windows, or `dxcompiler.dll` cannot be loaded next to `dxc.exe`.
- One `IDxcCompiler3` per thread that compiles, created on its first compile: DXC's `DxcCreateInstance` is thread-safe, the objects it creates are not, and the DXC documentation advises using an object on the thread that created it, and keeping the library loaded for the program's life ([Using dxc.exe and dxcompiler.dll](https://github.com/microsoft/DirectXShaderCompiler/wiki/Using-dxc.exe-and-dxcompiler.dll)).
- An in-process compile cannot be interrupted: a queued compile that is superseded or cancelled is skipped, a running one finishes and its result is discarded.
  The child-process path terminates the running process instead.
- The DXC header comes from the Vulkan SDK (`$VULKAN_SDK/Include/dxc/dxcapi.h`) and is not copied into the repository.
