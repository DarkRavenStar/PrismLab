// source/material/MaterialXBatch.cpp
// Batch import and export on the caller's job system (see MaterialX.h).
#include <material/MaterialX.h>

namespace material
{
namespace
{
constexpr u32 BATCH_GRAIN = 1;  // one file per chunk: parsing a file is far more work than scheduling it
}  // namespace

void ImportMaterialXBatch(std::span<ImportBatchItem> items, const NodeCatalog& catalogue, jobs::JobSystem* jobs)
{
    auto importRange = [&](u32 begin, u32 end, u32)
    {
        for (u32 i = begin; i < end; ++i)
        {
            ImportBatchItem& item = items[i];
            item.m_IsOk = ImportMaterialX(item.m_Text, catalogue, item.m_Options, item.m_Description, item.m_Report);
        }
    };
    if (jobs)
    {
        jobs->ParallelFor("MaterialX import", static_cast<u32>(items.size()), BATCH_GRAIN, importRange);
    }
    else
    {
        importRange(0, static_cast<u32>(items.size()), 0);
    }
}

void ExportMaterialXBatch(std::span<ExportBatchItem> items, const NodeCatalog& catalogue, jobs::JobSystem* jobs)
{
    auto exportRange = [&](u32 begin, u32 end, u32)
    {
        for (u32 i = begin; i < end; ++i)
        {
            ExportBatchItem& item = items[i];
            item.m_IsOk =
                item.m_Description && ExportMaterialX(*item.m_Description, catalogue, item.m_Text, item.m_Report);
        }
    };
    if (jobs)
    {
        jobs->ParallelFor("MaterialX export", static_cast<u32>(items.size()), BATCH_GRAIN, exportRange);
    }
    else
    {
        exportRange(0, static_cast<u32>(items.size()), 0);
    }
}
}  // namespace material
