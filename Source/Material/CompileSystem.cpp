// Source/Material/CompileSystem.cpp

#include "CompileSystem.h"

#include "Core/MemoryContext.h"
#include "Material/HLSLBackend.h"
#include "Material/InterpretPacket.h"
#include "Profile/Profile.h"

namespace
{
	// Logical scratch slots (ParallelFor items) per thread of the job system: enough to balance uneven rows.
	constexpr u32 IMAGE_SLOTS_PER_THREAD = 4;

	// What every row of one InterpretImage call shares.
	struct ImageRowRequest
	{
		const material::IR* m_IR = nullptr;
		const std::vector<material::Vec4>* m_Parameters = nullptr;
		u32 m_Width = 0;
		u32 m_Height = 0;
		std::span<const u32> m_ValueIds;
	};

	// Copies the requested values of one packet lane into the pixel (x + lane, y) of `colors`.
	void StorePacketLane
	(
		const ImageRowRequest& request,
		const material::PacketScratch& scratch,
		u32 x,
		u32 y,
		u32 lane,
		std::vector<material::Vec4>& colors
	)
	{
		const size_t perPixel = request.m_ValueIds.size();
		material::Vec4* out = &colors[(static_cast<size_t>(y) * request.m_Width + x + lane) * perPixel];

		for (size_t k = 0; k < perPixel; ++k)
		{
			out[k] = material::PacketValueAt(scratch, request.m_ValueIds[k], lane);
		}
	}

	// Evaluates row `y`: whole packets of material::PACKET_WIDTH pixels, then the 1 .. material::PACKET_WIDTH - 1 pixels left at the row end
	// through the scalar Interpret in the scratch's value buffer. Writes only inside the row's output range.
	void InterpretRow
	(
		const ImageRowRequest& request,
		u32 y,
		material::PacketScratch& scratch,
		std::vector<material::Vec4>& colors
	)
	{
		const size_t perPixel = request.m_ValueIds.size();
		u32 x = 0;

		for (; request.m_Width - x >= material::PACKET_WIDTH; x += material::PACKET_WIDTH)
		{
			material::MaterialInputs inputs[material::PACKET_WIDTH];

			for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
			{
				inputs[lane] = material::ImagePixelInputs(x + lane, y, request.m_Width, request.m_Height);
			}

			material::InterpretPacket(*request.m_IR, inputs, *request.m_Parameters, scratch);

			for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
			{
				StorePacketLane(request, scratch, x, y, lane, colors);
			}
		}

		for (; x < request.m_Width; ++x)
		{
			material::Interpret
			(
				*request.m_IR,
				material::ImagePixelInputs(x, y, request.m_Width, request.m_Height),
				*request.m_Parameters,
				scratch.m_ScalarValues,
				nullptr
			);

			material::Vec4* out = &colors[(static_cast<size_t>(y) * request.m_Width + x) * perPixel];

			for (size_t k = 0; k < perPixel; ++k)
			{
				out[k] = scratch.m_ScalarValues[request.m_ValueIds[k]];
			}
		}
	}
} // namespace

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
		static const core::MemoryContext HEAP_ONLY
		{
			.m_Persistent = core::HeapAllocator(),
		}; // no scratch arenas: ScratchScope falls back to the persistent heap

		// Scratch memory of this thread for the lowering tables; rewound when the material is done.
		core::ScratchScope scratch(context.m_Memory != nullptr ? *context.m_Memory : HEAP_ONLY, threadIndex);

		result = CompileResult{};
		result.m_IsOk = Lower
		(
			*request.m_Graph,
			catalogue,
			*request.m_Defaults,
			request.m_Options,
			result.m_IR,
			result.m_Diagnostics,
			scratch.m_Allocator
		);

		if (!result.m_IsOk)
		{
			return;
		}

		Optimize(result.m_IR, scratch.m_Allocator);
		std::string error;

		if (!ValidateIR(result.m_IR, &error))
		{
			result.m_IsOk = false;
			result.m_Diagnostics.push_back
			(
				{
					.m_Code = DiagnosticCode::INVALID_IR,
					.m_Message = error,
				}
			);

			return;
		}

		if (!CheckFiniteConstants(result.m_IR, result.m_Diagnostics))
		{
			result.m_IsOk = false;

			return;
		}

		result.m_Hlsl = EmitHLSL(result.m_IR);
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
		const u32 count = static_cast<u32>(requests.size() < results.size() ? requests.size() : results.size());

		jobs::ParallelFor
		(
			context.m_Jobs,
			"material.compile",
			count,
			1,
			[&](u32 begin, u32 end, u32)
			{
				// The scratch slot (CurrentScratchSlot) is used because CurrentThreadIndex is 0 for blocking and foreign
				// threads too, so a chunk they run would share the main thread's arena.
				const u32 threadIndex =
					context.m_Jobs != nullptr ? jobs::CurrentScratchSlot(*context.m_Jobs) : core::NO_SCRATCH_SLOT;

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
		inputs.m_Uv =
		{
			.x = u,
			.y = v,
			.z = 0.0f,
			.w = 0.0f,
		};

		inputs.m_Normal =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		inputs.m_Position =
		{
			.x = u,
			.y = v,
			.z = 0.0f,
			.w = 0.0f,
		};

		inputs.m_ViewDirection =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		return inputs;
	}

	u32 ImageSlotCount(const MaterialContext& context, u32 height)
	{
		const u32 workerCount = context.m_Jobs != nullptr ? jobs::WorkerCount(*context.m_Jobs) : 0;
		const u32 slotCount = (workerCount + 1) * IMAGE_SLOTS_PER_THREAD;

		return slotCount < height ? slotCount : height;
	}

	void InterpretImage
	(
		const MaterialContext& context,
		const IR& ir,
		const std::vector<Vec4>& parameters,
		u32 width,
		u32 height,
		std::span<const u32> valueIds,
		std::vector<Vec4>& colors
	)
	{
		std::vector<PacketScratch> slots;
		InterpretImage(context, ir, parameters, width, height, valueIds, colors, slots);
	}

	void InterpretImage
	(
		const MaterialContext& context,
		const IR& ir,
		const std::vector<Vec4>& parameters,
		u32 width,
		u32 height,
		std::span<const u32> valueIds,
		std::vector<Vec4>& colors,
		std::vector<PacketScratch>& slots
	)
	{
		PROFILE_ZONE("material::InterpretImage");
		const size_t perPixel = valueIds.size();
		colors.assign(static_cast<size_t>(width) * height * perPixel, Vec4{});

		if (colors.empty())
		{
			return; // no pixels or no requested values: nothing to evaluate (and no output element to address)
		}

		for (const u32 valueId : valueIds)
		{
			if (valueId >= ir.Count())
			{
				// a value id outside the IR names no instruction: every pixel stays zero instead of reading past the values
				return;
			}
		}

		const ImageRowRequest request
		{
			.m_IR = &ir,
			.m_Parameters = &parameters,
			.m_Width = width,
			.m_Height = height,
			.m_ValueIds = valueIds,
		};

		// All scratch exists before the dispatch; a slot is owned by exactly one ParallelFor item, so no job allocates and
		// no thread index is needed.
		const u32 slotCount = ImageSlotCount(context, height);
		slots.resize(slotCount);

		for (PacketScratch& slot : slots)
		{
			ReservePacketScratch(slot, ir);
		}

		const auto interpretSlots = [&](u32 begin, u32 end, u32)
		{
			for (u32 slot = begin; slot < end; ++slot)
			{
				// rows slot, slot + slotCount, ...: the same pixels for any worker count
				for (u32 y = slot; y < height; y += slotCount)
				{
					InterpretRow(request, y, slots[slot], colors);
				}
			}
		};

		jobs::ParallelFor(context.m_Jobs, "material.interpret", slotCount, 1, interpretSlots);
	}
} // namespace material
