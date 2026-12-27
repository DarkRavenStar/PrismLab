# Benchmarks

The current figures (build time, memory, frame time, draw calls, jobs) are on one page: [PERFORMANCE.md](../PERFORMANCE.md).
The pages here say how each number was measured, which design variants were compared and why the default was chosen:

- [Core.md](Core.md): allocators, SIMD math, string ids, logging, containers.
- [Jobs.md](Jobs.md): the job-system variants and the defaults that follow.
- [Material.md](Material.md): DXC child process against in-process compiles.
- [Render.md](Render.md): CPU frame preparation, GPU frames, culling, backends.
- [Scene.md](Scene.md): transform propagation.
- [UI.md](UI.md): the node canvas and its allocations per frame.

Each table names its date and its program; later changes to the code can move a figure.

## How to record a baseline

A recording can be compared with a later one only if it states:

- the commit (`git rev-parse --short HEAD`) and whether the working tree had changes;
- the compiler with its version and the build type (the first lines of the CMake configure output print the compiler, for example `MSVC 19.40.33821.0`);
- the CPU (model, cores, threads), the GPU and the operating system;
- the GPU driver version and the memory of the machine;
- for a render run, the resolution (`--size`) and the number of frames (`--frames`);
- the warm-up, the repeat count and which statistic each number is (median, best of N, 95th percentile).

No tool writes the whole record.
`git rev-parse --short HEAD` gives the commit, the CMake configure output the compiler, and `PrismLabRender --caps` the backend, the GPU name and the Vulkan version.
Each benchmark executable prints its sample count and statistic with its numbers (for example "median of 7 samples", "best of 7"), and the stress runs of `PrismLabRender` take 3 warm-up frames before the frames they count.
No tool of the repository prints the CPU model, the GPU driver version or the memory of the machine: write them by hand next to the table.

### Changing performance code

Change one candidate at a time.
Before and after each change, run the baseline of the area and the tests that guard its behaviour: the correctness tests, the determinism checks, the golden-image (visual) checks and the allocation tests.
A change that is faster but fails one of them is not kept, and a change whose gain is inside the run-to-run noise of the baseline (a few percent in the tables of these pages) is not a gain.
