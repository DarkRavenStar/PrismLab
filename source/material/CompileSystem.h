// source/material/CompileSystem.h
// CompileMaterials: lower, optimise, validate and emit HLSL for several material graphs, one job per material.
// Paradigm: DOD. Requests and results are plain records in two caller-owned spans; the system keeps no state.
// Each material is independent (its own graph, its own IR), so the jobs share only the read-only catalogue. The result of
// a material is the same for any worker count and steal seed (tests/MaterialTests.cpp compares with the serial pipeline).
// Who calls it: the editor's material document (several open materials), the MaterialX batch import and the benchmarks.
#pragma once

#include <span>
#include <string>
#include <vector>

#include <core/MemoryContext.h>
#include <graph/Graph.h>
#include <jobs/JobSystem.h>
#include <material/Compiler.h>
#include <material/Ir.h>
#include <material/NodeCatalog.h>

namespace material
{
// What the material systems need from the application. Non-owning.
struct MaterialContext
{
    jobs::JobSystem* m_Jobs = nullptr;
    // Scratch memory for the temporaries of one job (core/MemoryContext.h): each compile job opens a core::ScratchScope on
    // the arena of its own worker thread, Lower and Optimize take their working tables from it, and the scope rewinds when
    // the job ends. Null: the temporaries come from the heap. The results (Ir, HLSL, diagnostics) always use the heap.
    const core::MemoryContext* m_Memory = nullptr;
};

struct CompileRequest
{
    graph::Graph* m_Graph = nullptr;  // Lower may refresh the graph's cached order, so it is not const; one graph per request
    const SocketDefaults* m_Defaults = nullptr;
    LowerOptions m_Options;
};

struct CompileResult
{
    bool m_IsOk = false;
    Ir m_Ir;  // optimised
    std::string m_Hlsl;  // EmitHlsl(m_Ir), empty when not ok
    std::vector<Diagnostic> m_Diagnostics;
};

// The calling thread's scratch scope and the compile of one request with it (what each CompileMaterials job runs, also used by
// the editor for its one live material). `threadIndex` is jobs::JobSystem::CurrentScratchSlot() of the calling thread.
void CompileMaterial
(
    const MaterialContext& context,
    u32 threadIndex,
    const NodeCatalog& catalogue,
    const CompileRequest& request,
    CompileResult& result
);

// results.size() must be requests.size(). One ParallelFor item per request; zone material::CompileMaterials.
void CompileMaterials
(
    const MaterialContext& context,
    const NodeCatalog& catalogue,
    std::span<const CompileRequest> requests,
    std::span<CompileResult> results
);

// Evaluates `ir` at every pixel centre of a width x height image over the unit square (uv = position.xy = pixel centre / size,
// normal and view direction +z, no textures) and stores the values of the instructions in `valueIds` per pixel:
// colors[(y * width + x) * valueIds.size() + k] = value valueIds[k] at pixel (x, y). `colors` is resized. One ParallelFor item per
// image row, each chunk with its own scratch; the result is the same for any worker count. Without a job system (null) the
// rows run inline. Zone material::InterpretImage.
void InterpretImage
(
    const MaterialContext& context,
    const Ir& ir,
    const std::vector<Vec4>& parameters,
    u32 width,
    u32 height,
    std::span<const u32> valueIds,
    std::vector<Vec4>& colors
);

// The inputs InterpretImage gives pixel (x, y) of a width x height image (exposed so a reference loop can use the same ones).
MaterialInputs ImagePixelInputs(u32 x, u32 y, u32 width, u32 height);
}  // namespace material
