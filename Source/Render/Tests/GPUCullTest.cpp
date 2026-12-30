// Source/Render/Tests/GPUCullTest.cpp
// The GPU-driven tier against the CPU path.
//
// For the stress scene, the compute culling must produce:
//   - The same visible set as render::CullInstances.
//   - The same per-mesh counts.
//   - Offsets that are the prefix sum of those counts.
//   - One indirect draw per mesh slot that points at its bucket.
//   - The same per mesh for the rows of both occlusion phases (with a depth test that hides nothing).
//
// Also checked:
//   - A pass-mask filter and an empty view.
//   - GPU particles: with the wave-ops tier, the wave simulate kernel keeps the same live list as the per-particle one.
//   - Devices limited to one draw per indirect call, and to three, draw the CPU path's picture.
//   - They draw it with only the buckets that exist.
//   - They also do so after meshes with simplified levels are added and removed.
//   - One draw per call is the Mali-G78 path, DeviceDesc::m_MaxDrawIndirectCount 1.
//
// Usage:
//   PrismLabRenderGPUCullGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan] [--instances N] [--max-draw-indirect N]
//   exit 0 = pass, 1 = fail, 77 = skipped

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <vector>

#include "GPUTestSupport.h"

#include "Render/Cull.h"
#include "Render/Device.h"
#include "Render/GPUCuller.h"
#include "Render/ParticleSystem.h"
#include "Render/Renderer.h"
#include "Render/StressScene.h"

namespace r = render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt): missing shaders then fail the run, not skip it.
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	u32 g_FailureCount = 0;
	constexpr u32 DEFAULT_INSTANCE_COUNT = 20000; // scene size without --instances
	constexpr u32 MAXIMUM_INSTANCE_COUNT = std::numeric_limits<u32>::max(); // --instances: what a u32 row count holds
	// CTest entries (CMakeLists.txt) that run the cull test with a tier off
	constexpr const char* TIER_OFF_TEST_BINDLESS = "prismlab_render_gpu_cull_vulkan_without_bindless";
	constexpr const char* TIER_OFF_TEST_ALL = "prismlab_render_gpu_cull_vulkan_without_all";
	// the output set occlusion phase 2 writes (GPUCuller::m_Outputs)
	constexpr u32 PHASE_2_OUTPUT_SET = 1;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	// Runs the GPU cull for `view` over the scene and returns the decoded result.
	bool RunGPUCull
	(
		r::Device& device,
		r::GPUCuller& culler,
		const r::StressScene& scene,
		const r::CullView& view,
		r::GPUCullReadback& out
	)
	{
		if (!render::BeginFrame(device))
		{
			return false;
		}

		std::vector<render::RowRange> noDirtyRanges;
		render::UploadCullTables(culler, scene.m_Meshes, scene.m_Instances, true, noDirtyRanges);
		render::GPUCullReadbackBytes rawReadback;
		const bool recorded = render::RecordGPUCull(culler, view);
		render::QueueGPUCullReadback(culler, rawReadback);
		const bool done = render::EndFrame(device, {}, nullptr);
		out = render::DecodeGPUCull(culler, rawReadback);

		return recorded && done;
	}

	// The occlusion phases here run with a depth bias no stored depth can exceed, so the Hi-Z test hides nothing and every set
	// is known from the frustum and the history alone. What the pyramid hides is OcclusionGPUTest.cpp's subject.
	constexpr f32 HIDES_NOTHING_DEPTH_BIAS = 1e9f;
	// depth buffer size the phases are told; no level texture is bound
	constexpr u32 UNREAD_DEPTH_SIZE = 64;
	constexpr u32 LEFT_PLANE = 0; // core::Frustum: left, right, bottom, top, near, far
	// A sphere this close to just touching a plane may be decided differently by the CPU's and the GPU's float rounding. Far
	// above the rounding of a distance in this scene, far below the distance between instances.
	constexpr f32 PLANE_ROUNDING_MARGIN = 1e-4f;
	constexpr f32 PLANE_SHIFT = 4.0f * PLANE_ROUNDING_MARGIN;
	constexpr u32 PLANE_SHIFT_TRIES = 64;

	constexpr u32 FRUSTUM_PLANE_COUNT = 6;
	constexpr u32 NO_TOUCHING_ROW = ~0u;

	// The first live row whose sphere is within the margin of just touching `plane` (normal x, y, z and distance), else
	// NO_TOUCHING_ROW.
	u32 FindSphereTouchingPlane(const render::InstanceTable& instances, const f32 (&plane)[4])
	{
		for (u32 row = 0; row < render::InstanceRowCount(instances); ++row)
		{
			const f32 distance = plane[0] * instances.m_BoundsX[row] + plane[1] * instances.m_BoundsY[row] +
				plane[2] * instances.m_BoundsZ[row] + plane[3];

			if (instances.m_PassMask[row] != 0 &&
				std::abs(distance + instances.m_BoundsRadius[row]) < PLANE_ROUNDING_MARGIN)
			{
				return row;
			}
		}

		return NO_TOUCHING_ROW;
	}

	// Steps each plane of `frustum` outwards until no sphere just touches it: float rounding must not decide a row of an
	// exact comparison. A plane that is still touched after PLANE_SHIFT_TRIES steps fails the test, naming plane and row.
	void MovePlanesOffTouchingSpheres(const render::InstanceTable& instances, core::Frustum& frustum)
	{
		bool isClear = true;

		for (u32 plane = 0; plane < FRUSTUM_PLANE_COUNT; ++plane)
		{
			f32(&values)[4] = frustum.m_Planes[plane];
			u32 row = FindSphereTouchingPlane(instances, values);

			for (u32 attempt = 0; attempt < PLANE_SHIFT_TRIES && row != NO_TOUCHING_ROW; ++attempt)
			{
				values[3] += PLANE_SHIFT;
				row = FindSphereTouchingPlane(instances, values);
			}

			if (row != NO_TOUCHING_ROW)
			{
				std::printf("    the sphere of row %u still just touches plane %u\n", row, plane);
				isClear = false;
			}
		}

		Check(isClear, "no sphere just touches a frustum plane");
	}

	// One occlusion frame without drawing: phase 1, phase 2, then the history kernel; `out` holds the two output sets.
	bool RunOcclusionCull
	(
		render::Device& device,
		render::GPUCuller& culler,
		const render::StressScene& scene,
		const render::CullView& view,
		render::GPUCullReadback (&out)[render::CULL_OUTPUT_SET_COUNT]
	)
	{
		if (!render::BeginFrame(device))
		{
			return false;
		}

		render::GPUCullPyramid pyramid;
		pyramid.m_LevelCount = 1;
		pyramid.m_DepthWidth = UNREAD_DEPTH_SIZE;
		pyramid.m_DepthHeight = UNREAD_DEPTH_SIZE;
		pyramid.m_DepthBias = HIDES_NOTHING_DEPTH_BIAS;
		const std::vector<render::RowRange> noDirtyRanges;
		bool isRecorded = render::UploadCullTables(culler, scene.m_Meshes, scene.m_Instances, true, noDirtyRanges, true);

		render::FlushUploads(device);
		isRecorded = isRecorded &&
			render::RecordGPUCullPhase(culler, view, render::GPUCullPhase::OCCLUSION_PHASE_1, nullptr) &&
			render::RecordGPUCullPhase(culler, view, render::GPUCullPhase::OCCLUSION_PHASE_2, &pyramid) &&
			render::RecordGPUCullHistory(culler, view, pyramid);

		render::GPUCullReadbackBytes rawReadbacks[render::CULL_OUTPUT_SET_COUNT];

		for (u32 set = 0; set < render::CULL_OUTPUT_SET_COUNT && isRecorded; ++set)
		{
			render::QueueGPUCullReadback(culler, rawReadbacks[set], set);
		}

		const bool isDone = render::EndFrame(device, {}, nullptr);

		for (u32 set = 0; set < render::CULL_OUTPUT_SET_COUNT && isRecorded; ++set)
		{
			out[set] = render::DecodeGPUCull(culler, rawReadbacks[set]);
		}

		return isRecorded && isDone;
	}

	// Occlusion phase 2 alone, with no pyramid; `out` holds its output set.
	bool RunPhase2WithoutPyramid
	(
		render::Device& device,
		render::GPUCuller& culler,
		const render::StressScene& scene,
		const render::CullView& view,
		render::GPUCullReadback& out
	)
	{
		if (!render::BeginFrame(device))
		{
			return false;
		}

		const std::vector<render::RowRange> noDirtyRanges;
		bool isRecorded = render::UploadCullTables(culler, scene.m_Meshes, scene.m_Instances, true, noDirtyRanges, true);

		render::FlushUploads(device);
		isRecorded = isRecorded &&
			render::RecordGPUCullPhase(culler, view, render::GPUCullPhase::OCCLUSION_PHASE_2, nullptr);

		render::GPUCullReadbackBytes rawReadback;

		if (isRecorded)
		{
			render::QueueGPUCullReadback(culler, rawReadback, PHASE_2_OUTPUT_SET);
		}

		const bool isDone = render::EndFrame(device, {}, nullptr);

		if (isRecorded)
		{
			out = render::DecodeGPUCull(culler, rawReadback);
		}

		return isRecorded && isDone;
	}

	// True when the result holds exactly `expectedRows` (ascending), each in the bucket of its mesh, with the draw arguments of
	// that bucket.
	bool IsSameVisibleSet
	(
		const r::GPUCullReadback& result,
		const r::InstanceTable& instances,
		const std::vector<u32>& expectedRows
	)
	{
		const size_t meshSlotCount = result.m_Counts.size();

		if (result.m_Total != expectedRows.size() ||
			result.m_Visible.size() != expectedRows.size() ||
			result.m_Offsets.size() != meshSlotCount ||
			result.m_DrawInstanceCounts.size() != meshSlotCount)
		{
			return false;
		}

		std::vector<std::vector<u32>> expectedPerMesh(meshSlotCount);

		for (const u32 row : expectedRows)
		{
			if (instances.m_Mesh[row] >= meshSlotCount)
			{
				return false;
			}

			expectedPerMesh[instances.m_Mesh[row]].push_back(row);
		}

		u32 running = 0;

		for (size_t meshSlot = 0; meshSlot < meshSlotCount; ++meshSlot)
		{
			const u32 count = static_cast<u32>(expectedPerMesh[meshSlot].size());

			if (result.m_Counts[meshSlot] != count ||
				result.m_Offsets[meshSlot] != running ||
				result.m_DrawInstanceCounts[meshSlot] != count ||
				result.m_DrawFirstInstances[meshSlot] != running)
			{
				return false;
			}

			std::vector<u32> bucket(result.m_Visible.begin() + running, result.m_Visible.begin() + running + count);

			// the order inside a bucket is not deterministic; the set is
			std::sort(bucket.begin(), bucket.end());

			if (bucket != expectedPerMesh[meshSlot])
			{
				return false;
			}

			running += count;
		}

		return true;
	}

	// The sets of both occlusion phases against the CPU cull. A first frame sees a narrower view and writes its history, so in
	// the second frame the full view's buckets are split between phase 1 (the narrow view's rows) and phase 2 (the others).
	void CheckOcclusionPhaseSets
	(
		r::Device& device,
		const char* shaderDirectory,
		const r::StressScene& scene,
		const r::CullView& view
	)
	{
		render::CullView narrowView = view;
		// the left plane moved from the eye to the lattice's centre
		narrowView.m_Frustum.m_Planes[LEFT_PLANE][3] = 0.0f;
		MovePlanesOffTouchingSpheres(scene.m_Instances, narrowView.m_Frustum);
		std::vector<u32> allRows;
		std::vector<u32> narrowRows;
		render::CullInstances(scene.m_Instances, view, allRows);
		render::CullInstances(scene.m_Instances, narrowView, narrowRows);
		std::vector<u32> otherRows;
		std::set_difference
		(
			allRows.begin(),
			allRows.end(),
			narrowRows.begin(),
			narrowRows.end(),
			std::back_inserter(otherRows)
		);

		Check(narrowRows.size() + otherRows.size() == allRows.size(), "the narrower view keeps only rows of the full view");

		// A handful of instances can all fall on one side of the moved plane, and then one phase has no rows to prove anything
		// with. The default scene has enough of them, so there an empty side is a failure.
		const bool isSplit = !narrowRows.empty() && !otherRows.empty();

		if (isSplit || render::InstanceRowCount(scene.m_Instances) >= DEFAULT_INSTANCE_COUNT)
		{
			Check(isSplit, "the narrower view keeps a part of the full view's rows");
		}
		else
		{
			std::printf("    split check skipped: the two views give no non-empty split of these instances\n");
		}

		render::GPUCuller culler; // its own: the history starts empty

		if (!render::CreateGPUCuller(culler, device, shaderDirectory))
		{
			Check(false, "culler for the occlusion phases created");

			return;
		}

		// First, while the history is still empty (this phase does not write it): without a pyramid every row of the view
		// passes.
		render::GPUCullReadback withoutPyramid;
		Check(RunPhase2WithoutPyramid(device, culler, scene, view, withoutPyramid), "occlusion phase 2 without a pyramid");

		Check(IsSameVisibleSet(withoutPyramid, scene.m_Instances, allRows), "phase 2 without a pyramid hides nothing");

		render::GPUCullReadback first[render::CULL_OUTPUT_SET_COUNT];
		Check(RunOcclusionCull(device, culler, scene, narrowView, first), "occlusion frame with an empty history");

		Check(IsSameVisibleSet(first[0], scene.m_Instances, {}), "phase 1 with an empty history draws nothing");

		Check(IsSameVisibleSet(first[1], scene.m_Instances, narrowRows), "phase 2 draws the CPU's visible rows, mesh by mesh");

		render::GPUCullReadback second[render::CULL_OUTPUT_SET_COUNT];
		Check(RunOcclusionCull(device, culler, scene, view, second), "occlusion frame with a partial history");

		Check
		(
			IsSameVisibleSet(second[0], scene.m_Instances, narrowRows),
			"phase 1 draws the rows of the history, mesh by mesh"
		);

		Check(IsSameVisibleSet(second[1], scene.m_Instances, otherRows), "phase 2 draws the other visible rows, mesh by mesh");

		render::DestroyGPUCuller(culler);
	}

	// Per-instance materials through both paths: the 32 material variants of the stress scene are chosen per instance by the
	// shader (material id in the instance record, parameters in a storage buffer), so the CPU path (sorted by material) and
	// the GPU path (unsorted buckets) must draw the same picture up to rare depth ties.
	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system

	void CompareRenderedPaths(render::Device& device, const char* shaderDirectory, u32 instances)
	{
		std::printf("CPU path versus GPU path picture, %u instances with 32 material variants\n", instances);

		render::ShaderBlobs blobs;
		constexpr u32 SIZE = 192;
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::Renderer renderer;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs) ||
			!render::CreateRenderer(renderer, device, SIZE, SIZE, blobs, renderContext) ||
			!render::EnableGPUCulling(renderer, shaderDirectory))
		{
			Check(false, "renderer with GPU culling created");

			return;
		}

		render::StressScene scene;
		render::CreateStressScene(scene, { .m_InstanceCount = instances, .m_MaterialVariantCount = 32 }, 1.0f);

		const render::CullView cullView =
			r::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, r::PassType::FORWARD);

		render::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		std::vector<u8> cpuImage;
		std::vector<u8> gpuImage;
		render::FrameStats stats;
		renderer.m_CullMode = render::CullMode::CPU;
		Check
		(
			r::RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, &cpuImage),
			"CPU path renders"
		);

		Check(stats.m_StreamWords > 0, "the CPU path counts the words of its draw stream");
		renderer.m_CullMode = render::CullMode::GPU;
		Check
		(
			r::RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, &gpuImage),
			"GPU path renders"
		);

		// the same FrameStats as the frame before: the panel shows them as this frame's
		const u32 streamCounts = stats.m_PipelineChanges + stats.m_MeshChanges + stats.m_StreamWords;
		Check(streamCounts == 0, "the GPU path builds no draw stream and keeps no counts of an older one");
		Check(cpuImage.size() == gpuImage.size() && !cpuImage.empty(), "both pictures have the same size");

		u64 sum = 0;
		u32 offPixelCount = 0;
		u32 coloredPixelCount = 0;

		for (size_t p = 0; p + 3 < cpuImage.size() && p < gpuImage.size(); p += 4)
		{
			u32 worst = 0;

			for (u32 c = 0; c < 3; ++c)
			{
				const u32 d = static_cast<u32>(std::abs(static_cast<int>(cpuImage[p + c]) - static_cast<int>(gpuImage[p + c])));

				sum += d;
				worst = std::max(worst, d);
			}

			offPixelCount += worst > 24 ? 1u : 0u;
			coloredPixelCount += (cpuImage[p] != cpuImage[p + 1] || cpuImage[p + 1] != cpuImage[p + 2]) ? 1u : 0u;
		}

		const f64 pixels = static_cast<f64>(SIZE) * SIZE;
		const f64 mean = static_cast<f64>(sum) / (pixels * 3.0);
		std::printf
		(
			"    mean channel difference %.3f, pixels off by more than 24: %.3f %%, coloured pixels %u\n",
			mean,
			offPixelCount / pixels * 100.0,
			coloredPixelCount
		);

		Check(mean < 1.5 && offPixelCount / pixels < 0.01, "the two paths draw the same picture");
		Check(coloredPixelCount > 1000, "and the picture shows the colour variants (not a flat image)");

		render::DestroyStressScene(scene);
		render::DestroyRenderer(renderer);
	}

	// Mali-G78 (Pixel 6 Pro) reports maxDrawIndirectCount 1, no multiDrawIndirect and no drawIndirectCount (vulkan.gpuinfo.org
	// report 40725): every indirect draw is its own call.
	constexpr u32 ONE_DRAW_PER_INDIRECT_CALL = 1;
	// a multi-draw limit below the scene's bucket count: the draws need several calls
	constexpr u32 THREE_DRAWS_PER_INDIRECT_CALL = 3;
	// mesh slots of the many-mesh stress scene: what a bigger scene pays per indirect call on that device
	constexpr u32 MANY_MESH_COUNT = 1000;
	// picture tolerance between the CPU path and the GPU path (the order inside a bucket is not deterministic: rare depth ties)
	constexpr f64 MAX_MEAN_CHANNEL_DIFFERENCE = 1.5;
	constexpr f64 MAX_OFF_PIXEL_FRACTION = 0.01;
	constexpr u32 LIMITED_OFF_PIXEL_THRESHOLD = 24;
	constexpr u32 LIMITED_PICTURE_SIZE = 192;
	// Simplified levels of the level-of-detail copies, as errors relative to the bounding radius (finest first). They reuse the
	// full mesh's indices, so every level draws the same picture while near and far instances pick different levels.
	constexpr f32 LOD_RELATIVE_ERRORS[r::MAX_GPU_LOD_COUNT - 1] = { 0.02f, 0.05f, 0.15f };

	// The stress scene on a device with a lowered draw limit, drawn by one renderer over several frames.
	struct LimitedDrawScene
	{
		render::Device* m_Device = nullptr;
		render::Renderer m_Renderer;
		render::StressScene m_Scene;
		render::CullView m_CullView;
		render::ViewParameters m_View;
		u32 m_DrawsPerCall = 0;
	};

	// Draws the scene on the CPU path (the reference) and on the GPU path, compares the pictures and checks that the GPU path
	// issued its existing buckets in calls of the device's limit. Returns the GPU path's statistics.
	render::FrameStats DrawAndCompareLimited(LimitedDrawScene& limited, const char* what)
	{
		render::Renderer& renderer = limited.m_Renderer;
		render::StressScene& scene = limited.m_Scene;
		std::vector<u8> cpuPicture;
		std::vector<u8> gpuPicture;
		render::FrameStats stats;
		renderer.m_CullMode = render::CullMode::CPU;
		const bool isCpuDrawn = r::RenderScene
		(
			renderer,
			scene.m_Meshes,
			scene.m_Materials,
			scene.m_Instances,
			limited.m_CullView,
			limited.m_View,
			stats,
			&cpuPicture
		);

		renderer.m_CullMode = render::CullMode::GPU;
		const bool isGpuDrawn = r::RenderScene
		(
			renderer,
			scene.m_Meshes,
			scene.m_Materials,
			scene.m_Instances,
			limited.m_CullView,
			limited.m_View,
			stats,
			&gpuPicture
		);

		Check(isCpuDrawn && isGpuDrawn, what);
		const render::gputest::PictureDifference difference =
			render::gputest::ComparePictures(cpuPicture, gpuPicture, LIMITED_OFF_PIXEL_THRESHOLD);

		const f64 offPercent = difference.m_BadFraction * 100.0;
		std::printf("    %s: mean difference %.3f, off pixels %.3f %%\n", what, difference.m_Mean, offPercent);

		Check
		(
			difference.m_Mean < MAX_MEAN_CHANNEL_DIFFERENCE && difference.m_BadFraction < MAX_OFF_PIXEL_FRACTION,
			"the limited GPU path draws the CPU path's picture"
		);

		const u32 drawable = renderer.m_GpuCuller.m_DrawableBucketCount;
		const u32 particleCalls = renderer.m_Particles != nullptr ? 1u : 0u;
		const u32 sceneCalls = (drawable + limited.m_DrawsPerCall - 1) / limited.m_DrawsPerCall;
		const u32 calls = limited.m_Device->m_IndirectDrawCallsThisFrame;
		const u32 buckets = renderer.m_GpuCuller.m_BucketCount;
		std::printf("    indirect draw calls per frame: %u (buckets %u, %u exist)\n", calls, buckets, drawable);

		Check(calls == sceneCalls + particleCalls, "the existing buckets are issued in calls of the device's limit");

		return stats;
	}

	// Copies of the five shapes with three simplified levels, and one more instance of each even placement on them (same
	// transform and material, so the picture does not change). Returns the added rows.
	std::vector<u32> AddLevelOfDetailCopies(render::StressScene& scene, std::vector<render::MeshHandle>& copies)
	{
		for (u32 shape = 0; shape < render::MESH_SHAPE_COUNT; ++shape)
		{
			const render::MeshGeometry geometry = render::MakeMesh(static_cast<render::MeshShape>(shape));
			std::vector<render::MeshLODSource> lods;

			for (const f32 relativeError : LOD_RELATIVE_ERRORS)
			{
				lods.push_back
				(
					{
						.m_Indices = geometry.m_Indices.data(),
						.m_IndexCount = static_cast<u32>(geometry.m_Indices.size()),
						.m_Error = relativeError * geometry.m_BoundingSphere.m_Radius,
					}
				);
			}

			copies.push_back(render::AddMesh(scene.m_Meshes, geometry, lods));
		}

		std::vector<u32> rows;

		for (u32 placement = 0; placement < scene.m_SourceInstances.size(); placement += 2)
		{
			const render::StressInstance& source = scene.m_SourceInstances[placement];
			rows.push_back(render::AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{
					.m_Mesh = copies[source.m_Shape],
					.m_Material = scene.m_MaterialHandles[source.m_Material],
					.m_WorldFromLocal = source.m_WorldFromLocal,
				}
			));
		}

		return rows;
	}

	// The Mali-G78 draw path on this GPU (DeviceDesc::m_MaxDrawIndirectCount 1: one draw per indirect call, no draw count), and
	// a limit of 3 (several draws per call, several calls): the GPU path draws the CPU path's picture and issues only the buckets
	// that exist. With `changesMeshes` the same renderer then draws the scene after meshes with simplified levels were added
	// (several levels visible at once) and after they were removed again, so the cached bucket count follows the mesh table.
	void CheckLimitedDrawPath
	(
		const render::gputest::CommonOptions& options,
		const char* shaderDirectory,
		u32 instances,
		u32 meshCount,
		u32 drawsPerCall,
		bool changesMeshes
	)
	{
		std::printf("draw limit %u: %u instances, %u meshes\n", drawsPerCall, instances, meshCount);
		render::gputest::CommonOptions limitedOptions = options;
		limitedOptions.m_MaxDrawIndirectCount = drawsPerCall;
		render::Device device;

		if (!render::gputest::CreateTestDevice(device, limitedOptions))
		{
			Check(false, "a second device with a lowered draw limit created");

			return;
		}

		const bool hasCountTier = render::HasTier(device.m_Capabilities, render::DEVICE_TIER_INDIRECT_COUNT);
		Check
		(
			device.m_Capabilities.m_MaxDrawIndirectCount == drawsPerCall && (drawsPerCall > 1 || !hasCountTier),
			"the override sets the draw limit (and at 1 takes the draw-count draws away)"
		);

		render::ShaderBlobs blobs;
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		LimitedDrawScene limited;
		limited.m_Device = &device;
		limited.m_DrawsPerCall = drawsPerCall;
		render::Renderer& renderer = limited.m_Renderer;
		constexpr u32 SIZE = LIMITED_PICTURE_SIZE;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs) ||
			!render::CreateRenderer(renderer, device, SIZE, SIZE, blobs, renderContext) ||
			!render::EnableGPUCulling(renderer, shaderDirectory))
		{
			Check(false, "renderer with GPU culling created on the limited device");
			render::DestroyDevice(device);

			return;
		}

		render::CreateStressScene
		(
			limited.m_Scene,
			{
				.m_InstanceCount = instances,
				.m_MeshCount = meshCount,
				.m_MaterialVariantCount = 32,
			},
			1.0f
		);

		limited.m_CullView = r::MakeCullView
		(
			limited.m_Scene.m_ViewProjection,
			limited.m_Scene.m_CameraPosition,
			limited.m_Scene.m_FarDistance,
			r::PassType::FORWARD
		);

		limited.m_View.m_ViewProjection = limited.m_Scene.m_ViewProjection;
		limited.m_View.m_CameraPosition = limited.m_Scene.m_CameraPosition;
		DrawAndCompareLimited(limited, "stress scene");
		const u32 stressBuckets = renderer.m_GpuCuller.m_DrawableBucketCount;
		// The stress meshes have no simplified levels: one bucket per mesh exists, not MAX_GPU_LOD_COUNT.
		const bool hasOneBucketPerMesh = stressBuckets * r::MAX_GPU_LOD_COUNT == renderer.m_GpuCuller.m_BucketCount;
		Check(hasOneBucketPerMesh, "one drawable bucket per stress mesh");

		if (changesMeshes)
		{
			std::vector<render::MeshHandle> copies;
			const std::vector<u32> addedRows = AddLevelOfDetailCopies(limited.m_Scene, copies);
			const render::FrameStats withLevels = DrawAndCompareLimited(limited, "with level-of-detail copies");
			Check
			(
				renderer.m_GpuCuller.m_DrawableBucketCount == stressBuckets + render::MESH_SHAPE_COUNT * r::MAX_GPU_LOD_COUNT,
				"the bucket count follows the added meshes and their levels"
			);

			// at most one bucket per mesh slot in use without several levels of one mesh on screen
			std::printf("    non-empty buckets with the copies: %u\n", withLevels.m_DrawCalls);
			Check
			(
				withLevels.m_DrawCalls > stressBuckets + render::MESH_SHAPE_COUNT,
				"several levels of a mesh are drawn in one frame"
			);

			for (const u32 row : addedRows)
			{
				render::RemoveInstance(limited.m_Scene.m_Instances, row);
			}

			for (const render::MeshHandle copy : copies)
			{
				render::RemoveMesh(limited.m_Scene.m_Meshes, copy);
			}

			DrawAndCompareLimited(limited, "copies removed");
			Check(renderer.m_GpuCuller.m_DrawableBucketCount == stressBuckets, "the bucket count follows the removed meshes");
		}

		render::DestroyStressScene(limited.m_Scene);
		render::DestroyRenderer(renderer);
		render::DestroyDevice(device);
	}

	// Two renderers mirror one instance table (two views of one scene): rows moved after both have drawn must reach both GPU
	// copies, whichever renders first, so each GPU copy tracks its own dirty bits.
	void CheckTwoRenderersShareOneTable(render::Device& device, const char* shaderDirectory, u32 instances)
	{
		std::printf("two renderers share one instance table, %u instances\n", instances);
		constexpr u32 SIZE = 128;
		constexpr f32 MOVE_X = 0.7f; // world units: well over a pixel at this size and distance
		constexpr f32 MOVE_Y = 0.4f;
		render::ShaderBlobs blobs;
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::Renderer first;
		render::Renderer second;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs) ||
			!render::CreateRenderer(first, device, SIZE, SIZE, blobs, renderContext) ||
			!render::CreateRenderer(second, device, SIZE, SIZE, blobs, renderContext))
		{
			Check(false, "two renderers created");
			render::DestroyRenderer(first);

			return;
		}

		first.m_CullMode = render::CullMode::CPU;
		second.m_CullMode = render::CullMode::CPU;
		render::StressScene scene;
		render::CreateStressScene(scene, { .m_InstanceCount = instances }, 1.0f);
		const render::CullView cullView =
			r::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, r::PassType::FORWARD);

		render::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		render::FrameStats stats;
		std::vector<u8> before;
		std::vector<u8> firstImage;
		std::vector<u8> secondImage;
		const auto draw = [&](render::Renderer& renderer, std::vector<u8>& image)
		{
			return r::RenderScene
			(
				renderer,
				scene.m_Meshes,
				scene.m_Materials,
				scene.m_Instances,
				cullView,
				view,
				stats,
				&image
			);
		};

		Check(draw(first, before) && draw(second, secondImage), "both renderers draw the scene");
		Check(before == secondImage, "before the move both draw the same picture");

		// Move every row, then let the first renderer copy the change before the second one reads the table.
		const u32 rowCount = render::InstanceRowCount(scene.m_Instances);
		std::vector<u32> rows(rowCount);
		std::vector<core::Affine> transforms(rowCount);

		for (u32 row = 0; row < rowCount; ++row)
		{
			rows[row] = row;
			transforms[row] = scene.m_Instances.m_WorldFromLocal[row];
			transforms[row].m_Values[3] += MOVE_X;
			transforms[row].m_Values[7] += MOVE_Y;
		}

		render::SetTransforms(scene.m_Instances, scene.m_Meshes, rows.data(), transforms.data(), rowCount);
		Check(draw(first, firstImage), "the first renderer draws the moved scene");
		Check(draw(second, secondImage), "the second renderer draws the moved scene");
		Check(stats.m_DirtyRowsUploaded == rowCount, "the second renderer uploads every moved row too");

		Check(firstImage != before, "the move changes the picture");
		Check(firstImage == secondImage, "both renderers draw the moved rows where they are now");
		render::DestroyStressScene(scene);
		render::DestroyRenderer(second);
		render::DestroyRenderer(first);
	}

	// The 32-byte packed instance record (Renderer::m_UsesPackedInstances) against the 64-byte one: the same picture up to half
	// precision in the linear part, and a switch of record in either direction uploads every row again.
	void ComparePackedInstances(render::Device& device, const char* shaderDirectory, u32 instances)
	{
		std::printf("packed versus 64-byte instance record picture, %u instances\n", instances);
		constexpr u32 SIZE = 192;
		// channel difference that counts a pixel as off, as in CompareRenderedPaths
		constexpr u32 OFF_PIXEL_THRESHOLD = 24;
		render::ShaderBlobs blobs;
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::Renderer renderer;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs) ||
			!render::CreateRenderer(renderer, device, SIZE, SIZE, blobs, renderContext))
		{
			Check(false, "renderer created");

			return;
		}

		Check(!core::IsNullHandle(renderer.m_PackedPipeline), "the packed-record pipeline exists");

		if (!core::IsNullHandle(renderer.m_BindlessPipeline))
		{
			// The bindless pipeline reads InstanceGPU, so the switch has no effect on this backend.
			// The comparison runs where the tier is off: the CTest entries of the bindless and all tiers.
			std::printf("    skipped: the bindless pipeline draws this backend's frames\n");
			std::printf("    the comparison runs in the CTest entries %s and %s\n", TIER_OFF_TEST_BINDLESS, TIER_OFF_TEST_ALL);
			render::DestroyRenderer(renderer);

			return;
		}

		renderer.m_CullMode = render::CullMode::CPU;
		render::StressScene scene;
		render::CreateStressScene(scene, { .m_InstanceCount = instances, .m_MaterialVariantCount = 32 }, 1.0f);

		const render::CullView cullView =
			r::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, r::PassType::FORWARD);

		render::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		const u32 rowCount = render::InstanceRowCount(scene.m_Instances);
		render::FrameStats stats;
		std::vector<u8> fullImage;
		std::vector<u8> packedImage;
		std::vector<u8> fullAgainImage;
		const auto draw = [&](bool usesPackedInstances, std::vector<u8>& image)
		{
			renderer.m_UsesPackedInstances = usesPackedInstances;

			return r::RenderScene
			(
				renderer,
				scene.m_Meshes,
				scene.m_Materials,
				scene.m_Instances,
				cullView,
				view,
				stats,
				&image
			);
		};

		Check(draw(false, fullImage), "the 64-byte record renders");
		Check(draw(true, packedImage), "the packed record renders");
		Check(stats.m_DirtyRowsUploaded == rowCount, "the switch to the packed record uploads every row");

		Check(renderer.m_AreInstancesPacked, "the instance buffer holds the packed record");
		Check(draw(false, fullAgainImage), "the 64-byte record renders again");
		Check(stats.m_DirtyRowsUploaded == rowCount, "the switch back uploads every row");
		Check(fullAgainImage == fullImage, "and draws the first picture again");
		Check(fullImage.size() == packedImage.size() && !fullImage.empty(), "both pictures have the same size");

		u64 sum = 0;
		u32 offPixelCount = 0;

		for (size_t p = 0; p + 3 < fullImage.size() && p < packedImage.size(); p += 4)
		{
			u32 worst = 0;

			for (u32 c = 0; c < 3; ++c)
			{
				const u32 d =
					static_cast<u32>(std::abs(static_cast<int>(fullImage[p + c]) - static_cast<int>(packedImage[p + c])));

				sum += d;
				worst = std::max(worst, d);
			}

			offPixelCount += worst > OFF_PIXEL_THRESHOLD ? 1u : 0u;
		}

		const f64 pixels = static_cast<f64>(SIZE) * SIZE;
		const f64 mean = static_cast<f64>(sum) / (pixels * 3.0);
		std::printf
		(
			"    mean channel difference %.3f, pixels off by more than %u: %.3f %%, instance bytes %u -> %u\n",
			mean,
			OFF_PIXEL_THRESHOLD,
			offPixelCount / pixels * 100.0,
			static_cast<u32>(rowCount * sizeof(render::InstanceGPU)),
			static_cast<u32>(rowCount * sizeof(render::InstancePackedGPU))
		);

		Check(mean < 1.5 && offPixelCount / pixels < 0.01, "the packed record draws the same picture");

		render::DestroyStressScene(scene);
		render::DestroyRenderer(renderer);
	}

	// The tangent-less bindless pipeline against the full one on a scene without normal maps: the same picture, and the frame
	// binds the tangent-less one on its own. Where the bindless tier is off both pipelines are null and nothing is compared.
	void CompareTangentlessPicture(render::Device& device, const char* shaderDirectory, u32 instances)
	{
		std::printf("tangent-less versus full bindless picture, %u instances\n", instances);
		constexpr u32 SIZE = 192;
		// channel difference that counts a pixel as off, as in CompareRenderedPaths
		constexpr u32 OFF_PIXEL_THRESHOLD = 2;
		render::ShaderBlobs blobs;
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::Renderer renderer;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs) ||
			!render::CreateRenderer(renderer, device, SIZE, SIZE, blobs, renderContext))
		{
			Check(false, "renderer created");

			return;
		}

		if (core::IsNullHandle(renderer.m_BindlessPipeline))
		{
			std::printf("    skipped: no bindless pipeline on this backend\n");
			render::DestroyRenderer(renderer);

			return;
		}

		Check(!core::IsNullHandle(renderer.m_BindlessNoTangentPipeline), "the tangent-less pipeline exists");
		renderer.m_CullMode = render::CullMode::CPU;
		render::StressScene scene;
		render::CreateStressScene(scene, { .m_InstanceCount = instances, .m_MaterialVariantCount = 32 }, 1.0f);

		const render::CullView cullView =
			r::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, r::PassType::FORWARD);

		render::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		render::FrameStats stats;
		std::vector<u8> plainImage;
		std::vector<u8> fullImage;
		const auto draw = [&](std::vector<u8>& image)
		{
			return r::RenderScene
			(
				renderer,
				scene.m_Meshes,
				scene.m_Materials,
				scene.m_Instances,
				cullView,
				view,
				stats,
				&image
			);
		};

		// the first frame syncs the material table: the stress scene has no normal map, so the tangent-less pipeline draws it
		Check(draw(plainImage), "the tangent-less pipeline renders");
		Check(!renderer.m_HasNormalMaps, "the stress scene has no normal map");

		// a material with a normal map joins the table that was already synced: the next frame's sync turns the flag on and the
		// frame binds the full pipeline (no instance uses the new material, so the picture stays the same)
		render::MaterialRecord mapped;
		mapped.m_NormalTexture = 0;
		const render::MaterialHandle mappedHandle = render::AddMaterial(scene.m_Materials, mapped);
		Check(draw(fullImage), "the full pipeline renders");
		Check(renderer.m_HasNormalMaps, "a normal map added after the first frame turns the flag on");
		Check
		(
			render::ChooseBindlessForwardPipeline(renderer, false) == renderer.m_BindlessPipeline,
			"the frame chooses the full pipeline"
		);

		Check(plainImage.size() == fullImage.size() && !plainImage.empty(), "both pictures have the same size");

		u32 offPixelCount = 0;

		for (size_t p = 0; p + 3 < plainImage.size() && p < fullImage.size(); p += 4)
		{
			u32 worst = 0;

			for (u32 c = 0; c < 3; ++c)
			{
				const u32 d =
					static_cast<u32>(std::abs(static_cast<int>(plainImage[p + c]) - static_cast<int>(fullImage[p + c])));

				worst = std::max(worst, d);
			}

			offPixelCount += worst > OFF_PIXEL_THRESHOLD ? 1u : 0u;
		}

		std::printf("    pixels off by more than %u: %u\n", OFF_PIXEL_THRESHOLD, offPixelCount);
		Check(offPixelCount == 0, "the tangent-less pipeline draws the same picture");

		// the same slot without its normal map: the sync turns the flag off and the tangent-less pipeline draws again
		render::SetMaterial(scene.m_Materials, mappedHandle, render::MaterialRecord{});
		Check(draw(plainImage), "the tangent-less pipeline renders again");
		Check(!renderer.m_HasNormalMaps, "removing the normal map turns the flag off");
		Check
		(
			render::ChooseBindlessForwardPipeline(renderer, false) == renderer.m_BindlessNoTangentPipeline,
			"the frame chooses the tangent-less pipeline"
		);

		render::DestroyStressScene(scene);
		render::DestroyRenderer(renderer);
	}

	// GPU particles: the simulation, the live list and the indirect draw arguments come out of compute kernels. After a number
	// of steps some particles are alive but not all; the instance count of the draw command equals the live counter; the
	// run is deterministic (a second system gives the same count); a respawn probability of zero keeps everything dead.
	void CheckParticles(render::Device& device, const char* shaderDirectory)
	{
		std::printf("GPU particles\n");
		constexpr u32 CAPACITY = 20000;
		constexpr u32 SPHERE_DISC_COUNT = 40;
		constexpr u32 SILENT_STEP_COUNT = 5; // steps of the system that never respawns
		u32 liveCounts[2] = {};
		u32 indirectInstanceCount = 0;

		for (u32 run = 0; run < 2; ++run)
		{
			render::ParticleSystem particles;

			if (!r::CreateParticles
			(
				particles,
				device,
				{ .m_Capacity = CAPACITY, .m_RespawnProbability = 0.2f },
				shaderDirectory
			))
			{
				Check(false, "particle system created");

				return;
			}

			std::vector<u8> drawArguments;
			bool ok = true;

			for (u32 step = 0; step < SPHERE_DISC_COUNT && ok; ++step)
			{
				ok = render::BeginFrame(device) && render::RecordParticles(particles, 1.0f / 60.0f, true);

				if (step + 1 == SPHERE_DISC_COUNT)
				{
					r::QueueBufferReadback(device, particles.m_DrawArguments, sizeof(r::DrawIndexedArguments), &drawArguments);
				}

				ok = render::EndFrame(device, {}, nullptr) && ok;
			}

			Check(ok, "forty steps recorded and submitted");
			liveCounts[run] = render::ParticleLiveCount(particles);

			if (run == 0 && drawArguments.size() >= sizeof(render::DrawIndexedArguments))
			{
				render::DrawIndexedArguments command;
				std::memcpy(&command, drawArguments.data(), sizeof command);
				indirectInstanceCount = command.m_InstanceCount;
				Check(command.m_IndexCount == 6, "the draw command draws quads (6 indices)");
			}

			render::DestroyParticles(particles);
		}

		std::printf("    live after %u steps: %u of %u\n", SPHERE_DISC_COUNT, liveCounts[0], CAPACITY);

		Check(liveCounts[0] > 100 && liveCounts[0] < CAPACITY, "some, but not all, particles are alive");

		Check(indirectInstanceCount == liveCounts[0], "the draw command instance count equals the live counter");

		Check(liveCounts[0] == liveCounts[1], "two runs give the same live count (deterministic)");
		render::ParticleSystem silent;

		// a failed creation or frame is a failure of its own, not a silent skip of the check below
		if (render::CreateParticles(silent, device, { .m_Capacity = CAPACITY, .m_RespawnProbability = 0.0f }, shaderDirectory))
		{
			bool isRecorded = true;

			for (u32 step = 0; step < SILENT_STEP_COUNT && isRecorded; ++step)
			{
				const bool isFrameOpen = render::BeginFrame(device);
				isRecorded = isFrameOpen && render::RecordParticles(silent, 1.0f / 60.0f, true);
				// only an open frame ends
				isRecorded = (!isFrameOpen || render::EndFrame(device, {}, nullptr)) && isRecorded;
			}

			Check(isRecorded, "the steps of the system without respawn recorded and submitted");
			Check(render::ParticleLiveCount(silent) == 0, "a respawn probability of zero keeps every particle dead");

			render::DestroyParticles(silent);
		}
		else
		{
			Check(false, "particle system without respawn created");
		}
	}

	// The live particles of the last step in ascending order: the first live-count entries of the list read back. False when
	// fewer bytes than that came back. The list's own order depends on which atomic add ran first.
	bool ReadSortedLiveList(const render::ParticleSystem& system, const std::vector<u8>& listBytes, std::vector<u32>& liveRows)
	{
		const u32 count = render::ParticleLiveCount(system);

		if (static_cast<size_t>(count) * sizeof(u32) > listBytes.size())
		{
			return false;
		}

		liveRows.resize(count);
		std::memcpy(liveRows.data(), listBytes.data(), count * sizeof(u32));
		std::sort(liveRows.begin(), liveRows.end());

		return true;
	}

	// The wave simulate kernel against the per-particle one: of two systems with the same description, one created with the
	// wave-ops tier and one with it switched off, both hold the same live particles after every step. The capacity is no
	// multiple of the thread group size, so the last group has threads past the particle count.
	void CheckWaveSimulation(render::Device& device, const char* shaderDirectory)
	{
		if (!render::HasTier(device.m_Capabilities, render::DEVICE_TIER_WAVE_OPS))
		{
			std::printf("    wave simulation comparison skipped: the wave-ops tier is off\n");

			return;
		}

		constexpr u32 CAPACITY = 20011;
		constexpr u32 LIST_BYTES = CAPACITY * static_cast<u32>(sizeof(u32));
		constexpr u32 STEP_COUNT = 100;
		const render::ParticleDesc desc = { .m_Capacity = CAPACITY, .m_RespawnProbability = 0.2f };
		render::ParticleSystem withWaves;
		render::ParticleSystem perParticle;
		const u32 tiers = device.m_Capabilities.m_Tiers;
		bool isEqual = render::CreateParticles(withWaves, device, desc, shaderDirectory);
		// the kernel is chosen at creation
		device.m_Capabilities.m_Tiers = tiers & ~render::DEVICE_TIER_WAVE_OPS;
		isEqual = render::CreateParticles(perParticle, device, desc, shaderDirectory) && isEqual;
		device.m_Capabilities.m_Tiers = tiers;
		std::vector<u32> withWavesRows;
		std::vector<u32> perParticleRows;

		for (u32 step = 0; step < STEP_COUNT && isEqual; ++step)
		{
			std::vector<u8> withWavesBytes;
			std::vector<u8> perParticleBytes;
			isEqual = render::BeginFrame(device) &&
				render::RecordParticles(withWaves, 1.0f / 60.0f, true) &&
				render::RecordParticles(perParticle, 1.0f / 60.0f, true);

			if (isEqual)
			{
				render::QueueBufferReadback(device, withWaves.m_LiveIndices, LIST_BYTES, &withWavesBytes);
				render::QueueBufferReadback(device, perParticle.m_LiveIndices, LIST_BYTES, &perParticleBytes);
			}

			isEqual = render::EndFrame(device, {}, nullptr) && isEqual;
			isEqual = isEqual &&
				ReadSortedLiveList(withWaves, withWavesBytes, withWavesRows) &&
				ReadSortedLiveList(perParticle, perParticleBytes, perParticleRows) &&
				withWavesRows == perParticleRows;

			if (!isEqual)
			{
				std::printf
				(
					"    step %u: %u live with waves, %u without\n",
					step,
					render::ParticleLiveCount(withWaves),
					render::ParticleLiveCount(perParticle)
				);
			}
		}

		Check
		(
			isEqual && withWavesRows.size() > 100,
			"the wave kernel keeps the live count and live list of the per-particle kernel over 100 steps"
		);

		render::DestroyParticles(withWaves);
		render::DestroyParticles(perParticle);
	}

	// A table of one row more than a dispatch covers is refused before anything is grown or uploaded.
	void CheckTooManyRowsAreRefused(render::Device& device, render::GPUCuller& culler, const render::MeshTable& meshes)
	{
		constexpr u32 ROW_COUNT = render::MAX_CULL_ROWS + 1;
		render::InstanceTable instances;
		instances.m_BoundsX.resize(ROW_COUNT);
		instances.m_BoundsY.resize(ROW_COUNT);
		instances.m_BoundsZ.resize(ROW_COUNT);
		instances.m_BoundsRadius.resize(ROW_COUNT);
		instances.m_PassMask.resize(ROW_COUNT);
		instances.m_Mesh.resize(ROW_COUNT);
		instances.m_MeshGeneration.resize(ROW_COUNT);
		instances.m_Material.resize(ROW_COUNT);

		if (!render::BeginFrame(device))
		{
			Check(false, "frame begun");

			return;
		}

		const u32 uploadedRows = culler.m_RowCount;
		const std::vector<render::RowRange> noDirtyRanges;
		Check
		(
			!render::UploadCullTables(culler, meshes, instances, true, noDirtyRanges) &&
			culler.m_RowCount == uploadedRows,
			"more instance rows than one dispatch covers are refused"
		);

		Check(render::EndFrame(device, {}, nullptr), "the frame completes");
	}

	// Digits only (no sign, no text after them), 1 to the largest u32; the count is left alone when false.
	bool ParseInstanceCount(const char* text, u32& count)
	{
		if (text[0] < '0' || text[0] > '9')
		{
			return false;
		}

		char* end = nullptr;
		errno = 0;
		const unsigned long long value = std::strtoull(text, &end, 10);

		if (*end != '\0' || errno != 0 || value == 0 || value > MAXIMUM_INSTANCE_COUNT)
		{
			return false;
		}

		count = static_cast<u32>(value);

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;
	u32 instanceCount = DEFAULT_INSTANCE_COUNT;

	for (int i = 1; i < argc; ++i)
	{
		if (render::gputest::ParseCommonOption(argc, argv, i, options))
		{
			continue;
		}

		if (std::strcmp(argv[i], "--instances") == 0 && i + 1 < argc)
		{
			// a count of at least one, digits only: text and negative numbers are refused, not read as 0 or as a huge count
			if (!ParseInstanceCount(argv[++i], instanceCount))
			{
				std::printf("FAIL: --instances needs a whole number of at least 1, got '%s'\n", argv[i]);

				return 1;
			}
		}
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	char shaderDirectory[512];
	render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	render::GPUCuller culler;

	if (!render::CreateGPUCuller(culler, device, shaderDirectory))
	{
		std::printf
		(
			"%s: compute culling shaders missing or compute pipelines not available\n",
			ARE_SHADER_BLOBS_REQUIRED ? "FAIL" : "SKIP"
		);

		render::DestroyDevice(device);

		return ARE_SHADER_BLOBS_REQUIRED ? 1 : EXIT_SKIPPED;
	}

	std::printf("GPU culling on %s, %u instances\n", render::GetBackendName(device), instanceCount);
	render::StressScene scene;
	render::CreateStressScene(scene, { .m_InstanceCount = instanceCount }, 16.0f / 9.0f);
	r::CullView view =
		r::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, r::PassType::FORWARD);

	// before every comparison that uses this view
	MovePlanesOffTouchingSpheres(scene.m_Instances, view.m_Frustum);

	// CPU reference: visible rows in row order, grouped by mesh.
	std::vector<u32> cpuRows;
	render::CullInstances(scene.m_Instances, view, cpuRows);
	u32 meshSlotCount = 0;

	for (u32 i = 0; i < scene.m_Meshes.m_Pool.m_Slots.m_Capacity; ++i)
	{
		meshSlotCount = core::IsSlotInUse(scene.m_Meshes.m_Pool.m_Slots, i) ? i + 1 : meshSlotCount;
	}

	std::vector<std::vector<u32>> cpuPerMesh(meshSlotCount);

	for (const u32 row : cpuRows)
	{
		cpuPerMesh[scene.m_Instances.m_Mesh[row]].push_back(row);
	}

	render::GPUCullReadback gpuReadback;
	Check(RunGPUCull(device, culler, scene, view, gpuReadback), "four compute passes recorded, submitted and read back");

	Check(gpuReadback.m_Total == cpuRows.size(), "the visible count equals the CPU's");
	std::printf("    visible %zu of %u\n", cpuRows.size(), instanceCount);
	Check(gpuReadback.m_Counts.size() == meshSlotCount, "one counter per mesh slot");
	bool countsEqual = gpuReadback.m_Counts.size() == meshSlotCount;
	bool setsEqual = gpuReadback.m_Counts.size() == meshSlotCount;
	bool offsetsEqual = gpuReadback.m_Offsets.size() == meshSlotCount;
	bool argsEqual = gpuReadback.m_DrawInstanceCounts.size() == meshSlotCount;
	u32 running = 0;

	for (u32 meshSlot = 0; meshSlot < meshSlotCount && countsEqual && offsetsEqual && argsEqual; ++meshSlot)
	{
		countsEqual &= gpuReadback.m_Counts[meshSlot] == cpuPerMesh[meshSlot].size();
		offsetsEqual &= gpuReadback.m_Offsets[meshSlot] == running;
		argsEqual &= gpuReadback.m_DrawInstanceCounts[meshSlot] == cpuPerMesh[meshSlot].size() &&
			gpuReadback.m_DrawFirstInstances[meshSlot] == running;

		if (countsEqual && running + gpuReadback.m_Counts[meshSlot] <= gpuReadback.m_Visible.size())
		{
			std::vector<u32> bucket
			(
				gpuReadback.m_Visible.begin() + running,
				gpuReadback.m_Visible.begin() + running + gpuReadback.m_Counts[meshSlot]
			);

			// the order inside a bucket is not deterministic; the set is
			std::sort(bucket.begin(), bucket.end());

			setsEqual &= bucket == cpuPerMesh[meshSlot];
		}
		else
		{
			setsEqual = false;
		}

		running += gpuReadback.m_Counts[meshSlot];
	}

	Check(countsEqual, "per-mesh counts equal the CPU's");
	Check(offsetsEqual, "offsets are the prefix sum of the counts");
	Check(setsEqual, "the set of visible rows of every mesh equals the CPU's (all instances, not just the count)");

	Check(argsEqual, "indirect draw arguments: instance count and first instance per mesh");
	u32 nonEmptySlots = 0;

	for (const std::vector<u32>& rows : cpuPerMesh)
	{
		nonEmptySlots += rows.empty() ? 0u : 1u;
	}

	Check(gpuReadback.m_DrawCount == nonEmptySlots, "the GPU-written draw count equals the non-empty mesh slots");

	Check(gpuReadback.m_AreTrailingDrawsEmpty, "draws after the count have zero instances (the no-count fallback)");

	// A pass nobody draws in: everything is culled.
	const render::CullView depthView =
		render::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, render::PassType::DEPTH);

	render::GPUCullReadback emptyReadback;
	Check
	(
		RunGPUCull(device, culler, scene, depthView, emptyReadback) && emptyReadback.m_Total == 0,
		"a pass mask nobody has draws nothing"
	);

	// Nothing inside the frustum.
	render::CullView emptyView = view;

	for (u32 p = 0; p < 6; ++p)
	{
		emptyView.m_Frustum.m_Planes[p][3] = -1e9f;
	}

	Check
	(
		RunGPUCull(device, culler, scene, emptyView, emptyReadback) && emptyReadback.m_Total == 0,
		"an empty frustum draws nothing"
	);

	CheckOcclusionPhaseSets(device, shaderDirectory, scene, view);

	// Rows removed on the CPU leave the GPU result too (mask 0).
	for (u32 row = 0; row < instanceCount; row += 3)
	{
		render::RemoveInstance(scene.m_Instances, row);
	}

	std::vector<u32> cpuAfter;
	render::CullInstances(scene.m_Instances, view, cpuAfter);
	render::GPUCullReadback after;
	Check
	(
		RunGPUCull(device, culler, scene, view, after) && after.m_Total == cpuAfter.size(),
		"after removing a third of the rows the counts still agree"
	);

	CompareRenderedPaths(device, shaderDirectory, instanceCount);
	CheckLimitedDrawPath(options, shaderDirectory, instanceCount, 0, ONE_DRAW_PER_INDIRECT_CALL, true);
	CheckLimitedDrawPath(options, shaderDirectory, instanceCount, 0, THREE_DRAWS_PER_INDIRECT_CALL, true);
	CheckLimitedDrawPath(options, shaderDirectory, instanceCount, MANY_MESH_COUNT, ONE_DRAW_PER_INDIRECT_CALL, false);
	CheckTwoRenderersShareOneTable(device, shaderDirectory, instanceCount);
	ComparePackedInstances(device, shaderDirectory, instanceCount);
	CompareTangentlessPicture(device, shaderDirectory, instanceCount);
	CheckParticles(device, shaderDirectory);
	CheckWaveSimulation(device, shaderDirectory);
	CheckTooManyRowsAreRefused(device, culler, scene.m_Meshes);
	// Planned barriers (default): every planned layout agreed with the backend's own tracking.
	Check(device.m_PlannedLayoutMismatchCount == 0, "planned transitions agree with the backend's texture layouts");

	render::DestroyStressScene(scene);
	render::DestroyGPUCuller(culler);
	render::DestroyDevice(device);

	return render::gputest::FinishTest(g_FailureCount);
}
