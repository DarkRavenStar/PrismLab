// Source/Material/CompileSystem.h
// CompileMaterials: lower, optimise, validate and emit HLSL for several material graphs, one job per material.
//
// How it works:
//   - Requests and results are plain records in two caller-owned spans; the system keeps no state.
//   - Each material is independent (its own graph, its own IR), so the jobs share only the read-only catalogue.
//   - The result of a material is the same for any worker count and steal seed.
//   - Tests/MaterialTests.cpp compares it with the serial pipeline.
//
// Who calls it: the tests (Tests/MaterialTests.cpp); `InterpretImage` below also draws the editor's thumbnails.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/MemoryContext.h"
#include "Graph/Graph.h"
#include "Jobs/JobSystem.h"
#include "Material/Compiler.h"
#include "Material/IR.h"
#include "Material/InterpretPacket.h"
#include "Material/NodeCatalog.h"

namespace material
{
	// What the material systems need from the application. Non-owning.
	struct MaterialContext
	{
		jobs::JobSystem* m_Jobs = nullptr;
		// Scratch memory for the temporaries of one job (Core/MemoryContext.h): each compile job opens a core::ScratchScope on
		// the arena of its own worker thread, Lower and Optimize take their working tables from it, and the scope rewinds when
		// the job ends. Null: the temporaries come from the heap. The results (IR, HLSL, diagnostics) always use the heap.
		const core::MemoryContext* m_Memory = nullptr;
	};

	struct CompileRequest
	{
		// Lower may refresh the graph's cached order, so it is not const; one graph per request
		graph::Graph* m_Graph = nullptr;
		const SocketDefaults* m_Defaults = nullptr;
		LowerOptions m_Options;
	};

	struct CompileResult
	{
		bool m_IsOk = false;
		IR m_IR; // optimised
		std::string m_Hlsl; // EmitHLSL(m_IR), empty when not ok
		std::vector<Diagnostic> m_Diagnostics;
	};

	// The calling thread's scratch scope and the compile of one request with it (what each CompileMaterials job runs).
	// `threadIndex` is jobs::CurrentScratchSlot() for the thread running the request.
	void CompileMaterial
	(
		const MaterialContext& context,
		u32 threadIndex,
		const NodeCatalog& catalogue,
		const CompileRequest& request,
		CompileResult& result
	);

	// results.size() must be requests.size(). One ParallelFor item per request; a null job system runs them inline.
	// Zone material::CompileMaterials.
	void CompileMaterials
	(
		const MaterialContext& context,
		const NodeCatalog& catalogue,
		std::span<const CompileRequest> requests,
		std::span<CompileResult> results
	);

	// Evaluates `ir` at every pixel centre of a width x height image over the unit square.
	//
	// Inputs:
	//   - uv = position.xy = pixel centre / size.
	//   - Normal and view direction +z, no textures.
	//
	// Output:
	//   - Stores the values of the instructions in `valueIds` per pixel.
	//   - colors[(y * width + x) * valueIds.size() + k] = value valueIds[k] at pixel (x, y).
	//   - `colors` is resized.
	//
	// How it works:
	//   - Four pixels of a row at a time go through the SIMD packet evaluator (InterpretPacket.h).
	//   - The 1 .. 3 pixels left at a row end go through Interpret.
	//   - Results are bitwise equal to Interpret when core::simd::IS_BITWISE_EXACT is true.
	//   - Otherwise floating-point rounding may differ.
	//
	// Threads:
	//   - It runs ImageSlotCount ParallelFor items.
	//   - Each owns one scratch, allocated before the dispatch (no allocation inside a job).
	//   - Each evaluates the rows slot, slot + count, ...; the result is the same for any worker count.
	//   - Without a job system (null) the items run inline.
	//
	// Errors: a value id that is not below ir.Count() leaves every color zero.
	//
	// Zone material::InterpretImage.
	void InterpretImage
	(
		const MaterialContext& context,
		const IR& ir,
		const std::vector<Vec4>& parameters,
		u32 width,
		u32 height,
		std::span<const u32> valueIds,
		std::vector<Vec4>& colors
	);

	// The same with the scratch of the ParallelFor items passed in: `slots` is resized to ImageSlotCount and each item's
	// buffers are refilled, so a caller that keeps `slots` between calls (one call per recompile of a value drag) takes nothing
	// from the heap once the capacities have settled.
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
	);

	// The ParallelFor items (logical scratch slots) InterpretImage uses for an image `height` rows high: a small multiple of the
	// job system's thread count, at most one per row.
	u32 ImageSlotCount(const MaterialContext& context, u32 height);

	// The inputs InterpretImage gives pixel (x, y) of a width x height image (exposed so a reference loop can use the same ones).
	MaterialInputs ImagePixelInputs(u32 x, u32 y, u32 width, u32 height);
} // namespace material
