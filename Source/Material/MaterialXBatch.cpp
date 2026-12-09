// Source/Material/MaterialXBatch.cpp
// Batch import and export on the caller's job system (see MaterialX.h).
#include "Material/MaterialX.h"

namespace material
{
	namespace
	{
		// one file per chunk: parsing a file is far more work than scheduling it
		constexpr u32 BATCH_GRAIN = 1;
	}  // namespace

	void ImportMaterialXBatch(
		std::span<ImportBatchItem> items,
		const NodeCatalog& catalogue,
		jobs::JobSystem* jobs
	)
	{
		auto importRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end; ++i)
			{
				ImportBatchItem& item = items[i];
				item.m_IsOk = ImportMaterialX
				(
					item.m_Text,
					catalogue,
					item.m_Options,
					item.m_Description,
					item.m_Report
				);
			}
		};

		jobs::ParallelFor
		(
			jobs,
			"MaterialX import",
			static_cast<u32>(items.size()),
			BATCH_GRAIN,
			importRange
		);
	}

	void ExportMaterialXBatch(
		std::span<ExportBatchItem> items,
		const NodeCatalog& catalogue,
		jobs::JobSystem* jobs
	)
	{
		auto exportRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end; ++i)
			{
				ExportBatchItem& item = items[i];
				item.m_IsOk = item.m_Description &&
					ExportMaterialX(*item.m_Description, catalogue, item.m_Text, item.m_Report);
			}
		};

		jobs::ParallelFor
		(
			jobs,
			"MaterialX export",
			static_cast<u32>(items.size()),
			BATCH_GRAIN,
			exportRange
		);
	}
}  // namespace material
