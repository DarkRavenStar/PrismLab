// Source/Render/Cull.cpp
// Frustum cull, sort keys, radix sort and draw-stream encoding.
//
// This is the data-oriented CPU path of the renderer: one struct of arrays (InstanceTable, RenderTables.h) walked by plain
// functions, no objects per instance. The table is cheap to build and simple to hand to the GPU (Docs/Benchmarks/Render.md).
// A frame runs these steps, in order, each in its own function so it can be timed (PROFILE_ZONE) and tested alone:
//   CullInstances -> BuildDrawItems -> SortDrawItems -> BuildDrawStream   (PrepareDrawStream chains them and fills FrameStats)
// The GPU-driven tier (GPUCuller.cpp, Shaders/Cull.hlsl) replaces the first three with compute kernels and gives the same set.

#include "Cull.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

#include "Profile/Profile.h"

namespace
{

	// A "backend" for RunDrawList that draws nothing and only adds up triangles: proves the stream is replayable without a
	// GPU and gives the tests an independent triangle count to compare with the statistics.
	struct TriangleCounter
	{
		const render::MeshTable* m_Meshes = nullptr;
		u32 m_Mesh = 0;
		u32 m_Lod = 0;
		u64 m_Triangles = 0;

		void SetPipeline(u32) {}

		void SetMesh(u32 argument)
		{
			m_Mesh = render::MeshOfDrawArgument(argument);
			m_Lod = render::LODOfDrawArgument(argument);
		}

		void Draw(u32, u32 instanceCount)
		{
			m_Triangles +=
				static_cast<u64>(render::MeshLODIndexCount(m_Meshes->m_Pool.m_Items[m_Mesh], m_Lod) / 3) * instanceCount;
		}
	};
} // namespace

namespace render
{
	f64 GetTimeInSeconds()
	{
		using Clock = std::chrono::steady_clock;

		return std::chrono::duration<f64>(Clock::now().time_since_epoch()).count();
	}

	CullView MakeCullView(const core::Mat4& viewProjection, core::Vec3 cameraPosition, f32 farDistance, PassType pass)
	{
		return
		{
			.m_Frustum = ExtractFrustum(viewProjection),
			.m_ViewProjection = viewProjection,
			.m_CameraPosition = cameraPosition,
			.m_FarDistance = farDistance,
			.m_Pass = pass,
		};
	}

	f32 InverseFarDistance(f32 farDistance)
	{
		const bool isFinite = std::isfinite(farDistance);
		const bool isUsable = farDistance > 0.0f && isFinite;

		return isUsable ? 1.0f / farDistance : 0.0f;
	}

	// What: packs pass | pipeline | mesh | level of detail | material | depth into one 64-bit integer (field widths: KEY_BITS_* and KEY_SHIFT_* in Cull.h).
	// Why: sorting one integer with a radix sort is cheaper than a comparison sort with a multi-field comparator, and the order of
	// the fields is the order of significance (high to low: pass, pipeline, mesh, material, depth), most expensive state change
	// first, so a sorted list changes pipeline least often. Depth sits in the lowest bits, so inside one material the items come
	// out near-to-far (early-z).
	u64 MakeSortKey(const SortKeyParts& parts)
	{
		constexpr u32 DEPTH_MAX = (1u << KEY_BITS_DEPTH) - 1u;
		const f32 depth = std::isnan(parts.m_NormalizedDepth) ? 0.0f : std::clamp(parts.m_NormalizedDepth, 0.0f, 1.0f);
		const u64 depthBits = static_cast<u64>(depth * static_cast<f32>(DEPTH_MAX));

		// every field is masked to its width, so an oversized index wraps inside its own field instead of corrupting the
		// neighbouring fields (and the draw order)
		constexpr u64 PASS_MASK = (1ull << KEY_BITS_PASS) - 1ull;
		constexpr u64 PIPELINE_MASK = (1ull << KEY_BITS_PIPELINE) - 1ull;
		constexpr u64 MESH_MASK = (1ull << KEY_BITS_MESH) - 1ull;
		constexpr u64 LOD_MASK = (1ull << KEY_BITS_LOD) - 1ull;
		constexpr u64 MATERIAL_MASK = (1ull << KEY_BITS_MATERIAL) - 1ull;

		return ((static_cast<u64>(parts.m_Pass) & PASS_MASK) << KEY_SHIFT_PASS) |
			((static_cast<u64>(parts.m_Pipeline) & PIPELINE_MASK) << KEY_SHIFT_PIPELINE) |
			((static_cast<u64>(parts.m_Mesh) & MESH_MASK) << KEY_SHIFT_MESH) |
			((static_cast<u64>(parts.m_Lod) & LOD_MASK) << KEY_SHIFT_LOD) |
			((static_cast<u64>(parts.m_Material) & MATERIAL_MASK) << KEY_SHIFT_MATERIAL) |
			(depthBits << KEY_SHIFT_DEPTH);
	}

	u32 SelectInstanceLOD(const InstanceTable& table, const CullView& view, u32 row)
	{
		// Shaders/Cull.hlsl LOD_MIN_NEAR_DEPTH: a nearer sphere keeps the full mesh
		constexpr f32 LOD_MIN_NEAR_DEPTH = 1e-3f;
		u32 level = 0;

		if (view.m_Meshes == nullptr || !(view.m_LodMaxErrorPixels > 0.0f))
		{
			return level;
		}

		const u32 meshIndex = table.m_Mesh[row];

		if (meshIndex >= view.m_Meshes->m_Pool.m_Slots.m_Capacity)
		{
			return level;
		}

		const MeshRecord& mesh = view.m_Meshes->m_Pool.m_Items[meshIndex];

		if (mesh.m_LodCount == 0)
		{
			return level;
		}

		// The w of the clip position (the fourth row of the view-projection) is the depth along the view axis.
		const f32* depthRow = view.m_ViewProjection.m_Values + 12;
		const f32 radius = table.m_BoundsRadius[row];
		const f32 viewDepth = depthRow[0] * table.m_BoundsX[row] + depthRow[1] * table.m_BoundsY[row] +
			depthRow[2] * table.m_BoundsZ[row] + depthRow[3];

		const f32 nearestDepth = viewDepth - radius;

		if (nearestDepth <= LOD_MIN_NEAR_DEPTH)
		{
			return level;
		}

		// pixels of error per unit of relative error: world radius over the nearest depth, in pixels
		const f32 pixelsPerError = radius / nearestDepth * view.m_PixelsPerWorldUnit;

		for (u32 k = 1; k < MAX_GPU_LOD_COUNT && k <= mesh.m_LodCount; ++k)
		{
			if (mesh.m_Lods[k - 1].m_RelativeError * pixelsPerError > view.m_LodMaxErrorPixels)
			{
				break; // coarser levels have larger errors
			}

			level = k;
		}

		return level;
	}

	// What: writes the table rows whose bounding sphere is inside all six frustum planes and whose pass mask has this pass.
	// Where: called once per pass by PrepareDrawStream; reads only the five arrays it needs (x, y, z, radius, mask).
	// The struct-of-arrays layout lets the loop read 20 bytes per row instead of whole instances.
	// The result is in row order (stable), which the CPU/GPU equality test (GPUCullTest.cpp) relies on.
	void CullInstances(const InstanceTable& table, const CullView& view, std::vector<u32>& visibleRows)
	{
		PROFILE_ZONE("render::CullInstances");
		const u32 count = InstanceRowCount(table);
		visibleRows.resize(count);
		// The test itself lives in core::CullSpheres (SIMD, 4 or 8 spheres per step; Core/Math.h): same formula and the same
		// row order as a scalar loop, which the CPU/GPU equality test relies on.
		const u32 visibleCount = core::CullSpheres
		(
			view.m_Frustum,
			table.m_BoundsX.data(),
			table.m_BoundsY.data(),
			table.m_BoundsZ.data(),
			table.m_BoundsRadius.data(),
			table.m_PassMask.data(),
			PassBit(view.m_Pass),
			count,
			visibleRows.data()
		);

		visibleRows.resize(visibleCount);
	}

	DrawItem MakeDrawItem(
		const InstanceTable& table,
		const MaterialTable& materials,
		const CullView& view,
		u32 pass,
		f32 inverseFar,
		u32 row
	)
	{
		const core::Vec3 delta =
		{
			.x = table.m_BoundsX[row] - view.m_CameraPosition.x,
			.y = table.m_BoundsY[row] - view.m_CameraPosition.y,
			.z = table.m_BoundsZ[row] - view.m_CameraPosition.z,
		};

		const bool isMaterialInPool = table.m_Material[row] < materials.m_Pool.m_Slots.m_Capacity;
		const u32 materialIndex = isMaterialInPool ? table.m_Material[row] : 0;

		return
		{
			.m_Key = MakeSortKey(
			{
				.m_Pass = pass,
				.m_Pipeline = materials.m_Pool.m_Items[materialIndex].m_Pipeline,
				.m_Mesh = table.m_Mesh[row],
				.m_Lod = SelectInstanceLOD(table, view, row),
				.m_Material = materialIndex,
				.m_NormalizedDepth = Length(delta) * inverseFar,
			}),
			.m_InstanceRow = row,
		};
	}

	// What: one (sort key, row) pair per visible row. Why a separate step: the key needs the camera distance and the material's
	// pipeline, which are not part of the cull test, and building it as its own loop keeps the cull loop branch-free and the keys
	// contiguous for the radix sort. The distance is normalised by the far distance so it fits KEY_BITS_DEPTH bits.
	void BuildDrawItems(
		const InstanceTable& table,
		const MaterialTable& materials,
		const CullView& view,
		const std::vector<u32>& visibleRows,
		std::vector<DrawItem>& items
	)
	{
		PROFILE_ZONE("render::BuildDrawItems");
		items.resize(visibleRows.size());
		const f32 inverseFar = InverseFarDistance(view.m_FarDistance);
		const u32 pass = static_cast<u32>(view.m_Pass);

		for (size_t i = 0; i < visibleRows.size(); ++i)
		{
			items[i] = MakeDrawItem(table, materials, view, pass, inverseFar, visibleRows[i]);
		}
	}

	// What: a stable LSD radix sort of the 64-bit keys, 11 bits per pass (6 passes), all histograms built in one scan.
	// Why not std::sort: O(n) with sequential writes, and stability keeps equal keys in row order, so the output is deterministic.
	// A pass whose digit is the same for every key is skipped (typical for the high bits: one pass kind, a few pipelines).
	// `scratch` is the ping-pong buffer, owned by the caller (FrameScratch) so a frame allocates nothing once warm.
	void SortDrawItems(std::vector<DrawItem>& items, std::vector<DrawItem>& scratch, std::vector<u32>& histogram)
	{
		PROFILE_ZONE("render::SortDrawItems");
		constexpr u32 DIGIT_BITS = 11;
		constexpr u32 DIGIT_COUNT = 1u << DIGIT_BITS;
		constexpr u32 RADIX_PASS_COUNT = (64 + DIGIT_BITS - 1) / DIGIT_BITS;
		const size_t n = items.size();

		if (n < 2)
		{
			return;
		}

		scratch.resize(n);
		// All histograms in one scan.
		histogram.assign(static_cast<size_t>(RADIX_PASS_COUNT) * DIGIT_COUNT, 0);

		for (const DrawItem& item : items)
		{
			for (u32 radixPass = 0; radixPass < RADIX_PASS_COUNT; ++radixPass)
			{
				++histogram
					[radixPass * DIGIT_COUNT +
						static_cast<u32>((item.m_Key >> (radixPass * DIGIT_BITS)) & (DIGIT_COUNT - 1))];
			}
		}

		std::vector<DrawItem>* from = &items;
		std::vector<DrawItem>* to = &scratch;

		for (u32 radixPass = 0; radixPass < RADIX_PASS_COUNT; ++radixPass)
		{
			u32* counts = &histogram[radixPass * DIGIT_COUNT];
			const u32 firstDigit = static_cast<u32>(((*from)[0].m_Key >> (radixPass * DIGIT_BITS)) & (DIGIT_COUNT - 1));

			if (counts[firstDigit] == n)
			{
				continue; // every key has the same digit here: the pass would not move anything
			}

			u32 sum = 0;

			for (u32 d = 0; d < DIGIT_COUNT; ++d)
			{
				const u32 c = counts[d];
				counts[d] = sum;
				sum += c;
			}

			for (const DrawItem& item : *from)
			{
				const u32 digit = static_cast<u32>((item.m_Key >> (radixPass * DIGIT_BITS)) & (DIGIT_COUNT - 1));

				(*to)[counts[digit]++] = item;
			}

			std::swap(from, to);
		}

		if (from != &items)
		{
			items.swap(scratch);
		}
	}

	// What: turns the sorted items into the draw stream: one 32-bit word per command (SET_PIPELINE, SET_MESH, DRAW run), with a
	// state word emitted only when the pipeline or mesh actually changes, and runs of equal (pass, pipeline, mesh) merged into one
	// instanced draw (SortKeyGroup drops the material and depth bits, so materials of one mesh share a draw). m_InstanceRows holds the rows in draw order; the renderer uploads them as the per-instance index buffer.
	// Why a stream and not a list of draw structs: it is 4 bytes per command, replayable by any backend through
	// RunDrawList (Cull.h), and countable in tests without a GPU (CountStreamTriangles below).
	void BuildDrawStream(const std::vector<DrawItem>& sortedItems, DrawList& stream)
	{
		PROFILE_ZONE("render::BuildDrawStream");
		stream.m_Words.clear();
		stream.m_InstanceRows.clear();
		stream.m_InstanceRows.reserve(sortedItems.size());
		stream.m_DrawCount = 0;
		stream.m_PipelineChanges = 0;
		stream.m_MeshChanges = 0;
		u32 pipeline = INVALID_ROW;
		u32 mesh = INVALID_ROW;
		u32 runCount = 0;
		u64 runGroup = 0;
		const auto flushRun = [&]()
		{
			if (runCount != 0)
			{
				stream.m_Words.push_back(EncodeDrawListEntry(DrawOp::DRAW, runCount));
				++stream.m_DrawCount;
				runCount = 0;
			}
		};

		for (const DrawItem& item : sortedItems)
		{
			const u64 group = SortKeyGroup(item.m_Key);

			if (runCount != 0 && group != runGroup)
			{
				flushRun();
			}

			if (runCount != 0)
			{
				++runCount;
				stream.m_InstanceRows.push_back(item.m_InstanceRow);

				continue;
			}

			runGroup = group;
			const u32 itemPipeline = SortKeyPipeline(item.m_Key);
			const u32 itemMesh = EncodeMeshLOD(SortKeyMesh(item.m_Key), SortKeyLOD(item.m_Key));

			if (itemPipeline != pipeline)
			{
				stream.m_Words.push_back(EncodeDrawListEntry(DrawOp::SET_PIPELINE, itemPipeline));

				pipeline = itemPipeline;
				++stream.m_PipelineChanges;
			}

			if (itemMesh != mesh)
			{
				stream.m_Words.push_back(EncodeDrawListEntry(DrawOp::SET_MESH, itemMesh));
				mesh = itemMesh;
				++stream.m_MeshChanges;
			}

			++runCount;
			stream.m_InstanceRows.push_back(item.m_InstanceRow);
		}

		flushRun();
	}

	void FillDrawStreamStats(
		const InstanceTable& table,
		const FrameScratch& scratch,
		const DrawList& stream,
		const DrawStreamTimes& times,
		FrameStats& stats
	)
	{
		stats.m_InstancesTotal = LiveInstanceCount(table);
		stats.m_InstancesVisible = static_cast<u32>(scratch.m_VisibleRows.size());
		stats.m_DrawCalls = stream.m_DrawCount;
		stats.m_PipelineChanges = stream.m_PipelineChanges;
		stats.m_MeshChanges = stream.m_MeshChanges;
		stats.m_StreamWords = static_cast<u32>(stream.m_Words.size());
		stats.m_CullMs = static_cast<f32>((times.m_Culled - times.m_Start) * 1000.0);
		stats.m_SortMs = static_cast<f32>((times.m_Sorted - times.m_Culled) * 1000.0);
		stats.m_StreamMs = static_cast<f32>((times.m_Streamed - times.m_Sorted) * 1000.0);
		stats.m_CpuMs = static_cast<f32>((times.m_Streamed - times.m_Start) * 1000.0);
	}

	// What: the whole CPU-side frame preparation for one pass (cull, keys, sort, stream) plus the timings the stats panel shows.
	// Where: the render tool's CPU benchmark and the tests call it; the renderer uses PrepareDrawStreamSystem (RenderSystems.h).
	void PrepareDrawStream(
		const InstanceTable& table,
		const MaterialTable& materials,
		const CullView& view,
		FrameScratch& scratch,
		DrawList& stream,
		FrameStats& stats
	)
	{
		PROFILE_ZONE("render::PrepareDrawStream");
		const f64 t0 = GetTimeInSeconds();
		CullInstances(table, view, scratch.m_VisibleRows);
		const f64 t1 = GetTimeInSeconds();
		BuildDrawItems(table, materials, view, scratch.m_VisibleRows, scratch.m_Items);
		SortDrawItems(scratch.m_Items, scratch.m_SortScratch, scratch.m_SortHistogram);
		const f64 t2 = GetTimeInSeconds();
		BuildDrawStream(scratch.m_Items, stream);
		const DrawStreamTimes times
		{
			.m_Start = t0,
			.m_Culled = t1,
			.m_Sorted = t2,
			.m_Streamed = GetTimeInSeconds(),
		};

		FillDrawStreamStats(table, scratch, stream, times, stats);
	}

	u64 CountStreamTriangles(const DrawList& stream, const render::MeshTable& meshes)
	{
		TriangleCounter counter{ .m_Meshes = &meshes };
		RunDrawList(stream, counter);

		return counter.m_Triangles;
	}
} // namespace render
