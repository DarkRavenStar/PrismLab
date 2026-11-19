// source/material/CompileSystem.cpp
#include "CompileSystem.h"

#include <core/MemoryContext.h>
#include <material/HlslBackend.h>
#include <profile/Profile.h>

namespace material
{
void CompileMaterial
(
    const MaterialContext& context,
    u32 threadIndex,
    const NodeCatalog& catalogue,
    const CompileRequest& request,
    CompileResult& result
)
{
    static const core::MemoryContext HEAP_ONLY{ .m_Persistent = core::HeapAllocator() };  // no scratch arenas: ScratchScope falls back to the persistent heap
    // Scratch memory of this thread for the lowering tables; rewound when the material is done.
    core::ScratchScope scratch(context.m_Memory != nullptr ? *context.m_Memory : HEAP_ONLY, threadIndex);
    result = CompileResult{};
    result.m_IsOk = Lower
    (
        *request.m_Graph,
        catalogue,
        *request.m_Defaults,
        request.m_Options,
        result.m_Ir,
        result.m_Diagnostics,
        scratch.m_Allocator
    );
    if (!result.m_IsOk)
    {
        return;
    }
    Optimize(result.m_Ir, scratch.m_Allocator);
    std::string error;
    if (!ValidateIr(result.m_Ir, &error))
    {
        result.m_IsOk = false;
        result.m_Diagnostics.push_back({ .m_Code = DiagnosticCode::INVALID_IR, .m_Message = error });
        return;
    }
    if (!CheckFiniteConstants(result.m_Ir, result.m_Diagnostics))
    {
        result.m_IsOk = false;
        return;
    }
    result.m_Hlsl = EmitHlsl(result.m_Ir);
}

void CompileMaterials
(
    const MaterialContext& context,
    const NodeCatalog& catalogue,
    std::span<const CompileRequest> requests,
    std::span<CompileResult> results
)
{
    PROFILE_ZONE("material::CompileMaterials");
    jobs::JobSystem& jobSystem = *context.m_Jobs;
    const u32 count = static_cast<u32>(requests.size() < results.size() ? requests.size() : results.size());
    jobSystem.ParallelFor
    (
        "material.compile",
        count,
        1,
        [&](u32 begin, u32 end, u32)
        {
            // The scratch slot, not CurrentThreadIndex: that is 0 for blocking and foreign threads too, so a chunk they
            // run would share the main thread's arena.
            const u32 threadIndex = jobSystem.CurrentScratchSlot();
            for (u32 i = begin; i < end; ++i)
            {
                CompileMaterial(context, threadIndex, catalogue, requests[i], results[i]);
            }
        }
    );
}

MaterialInputs ImagePixelInputs(u32 x, u32 y, u32 width, u32 height)
{
    const f32 u = (static_cast<f32>(x) + 0.5f) / static_cast<f32>(width);
    const f32 v = (static_cast<f32>(y) + 0.5f) / static_cast<f32>(height);
    MaterialInputs inputs;
    inputs.m_Uv = { u, v, 0.0f, 0.0f };
    inputs.m_Normal = { 0.0f, 0.0f, 1.0f, 0.0f };
    inputs.m_Position = { u, v, 0.0f, 0.0f };
    inputs.m_ViewDirection = { 0.0f, 0.0f, 1.0f, 0.0f };
    return inputs;
}

void InterpretImage
(
    const MaterialContext& context,
    const Ir& ir,
    const std::vector<Vec4>& parameters,
    u32 width,
    u32 height,
    std::span<const u32> valueIds,
    std::vector<Vec4>& colors
)
{
    PROFILE_ZONE("material::InterpretImage");
    const size_t perPixel = valueIds.size();
    colors.assign(static_cast<size_t>(width) * height * perPixel, Vec4{});
    const auto interpretRows = [&](u32 begin, u32 end, u32)
    {
        std::vector<Vec4> values;  // scratch of this chunk
        MaterialSurface surface;
        for (u32 y = begin; y < end; ++y)
        {
            for (u32 x = 0; x < width; ++x)
            {
                Interpret(ir, ImagePixelInputs(x, y, width, height), parameters, values, &surface);
                Vec4* out = &colors[(static_cast<size_t>(y) * width + x) * perPixel];
                for (size_t k = 0; k < perPixel; ++k)
                {
                    out[k] = values[valueIds[k]];
                }
            }
        }
    };
    if (context.m_Jobs != nullptr)
    {
        context.m_Jobs->ParallelFor("material.interpret", height, 1, interpretRows);
    }
    else
    {
        interpretRows(0, height, 0);
    }
}
}  // namespace material
