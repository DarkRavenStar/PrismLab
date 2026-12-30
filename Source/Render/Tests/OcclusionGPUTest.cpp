// Source/Render/Tests/OcclusionGPUTest.cpp
// Hi-Z occlusion culling on the GPU is conservative: it never culls an instance the picture shows.
//
// Scene:
//   - A wall of cubes hides a field of spheres that reaches far past the wall's edges.
//   - The camera turns frame by frame, so hidden spheres come into view (disocclusion) while the visibility history is stale.
//   - Two renderers draw the same frames, one with frustum culling only and one with two-phase occlusion.
//   - The pictures must match, and the statistics must add up.
//
// Statistics:
//   - Frame 0 has an empty history, so phase 1 draws nothing and there is no depth to hide anything behind.
//   - So on frame 0 everything in the frustum is drawn and nothing is reported occluded.
//   - The second frame of a static view draws what frame 0 drew (history = everything), now with a full pyramid: occluded > 0.
//   - From the third frame of a static view on, the history holds only the not-hidden instances.
//   - Then drawn + occluded = the CPU's frustum-visible count, exactly.
//   - A repeat after a turn too, as the history of the frame before is the same view.
//   - Every frame after the first: occluded > 0 (the test does cull), drawn between "frustum - occluded" and "frustum".
//
// Multisampling:
//   - All of it runs at one sample and again at 4 samples.
//   - At 4 samples the pyramid is built from the depth resolved with MAX (native Vulkan with the mode, printed at start).
//   - Without the mode the 4-sample view must cull by the frustum alone.
//   - With the mode a targeted case follows (CheckSubPixelGap).
//   - A cube seen only through a wall gap narrower than a pixel, through two of the four samples, must stay drawn.
//   - A SAMPLE_ZERO or MIN resolve would cull it.
//
// The pyramid alone, before the frames:
//   - It uses depth buffers of odd and even sizes up to full 11- and 12-level chains.
//   - Every level the compute kernel builds equals the CPU's (BuildHizPyramid) byte for byte.
//   - The kernel is Shaders/Hiz.hlsl, HIZ_LEVELS_PER_PASS levels per dispatch.
//   - The edge texels of odd sizes and of group tiles are included.
//
// Usage:
//   PrismLabRenderOcclusionGPUTests [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--disable-tier
//   bindless,...|all]     exit 0 = pass, 1 = fail, 77 = skipped

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Cull.h"
#include "Render/Device.h"
#include "Render/GPUCuller.h"
#include "Render/Mesh.h"
#include "Render/Occlusion.h"
#include "Render/RenderSystems.h"
#include "Render/RenderTables.h"
#include "Render/Renderer.h"

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt): missing shaders then fail the run, not skip it.
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system
	constexpr u32 IMAGE_SIZE = 192;
	// a pixel whose worst channel differs by more than this is "off"
	constexpr u32 CLEAR_DIFFERENCE = 24;
	constexpr f32 FIELD_OF_VIEW = 1.0f;
	constexpr f32 NEAR_PLANE = 0.1f;
	constexpr f32 FAR_PLANE = 100.0f;
	constexpr f32 WALL_DISTANCE = 10.0f;
	constexpr u32 TURN_FRAME_COUNT = 9;
	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	core::Affine MakeBox(f32 x, f32 y, f32 z, f32 sx, f32 sy, f32 sz)
	{
		core::Affine a;
		a.m_Values[0] = sx;
		a.m_Values[3] = x;
		a.m_Values[5] = sy;
		a.m_Values[7] = y;
		a.m_Values[10] = sz;
		a.m_Values[11] = z;

		return a;
	}

	struct DepthSize
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	// Depth buffer sizes the GPU pyramid is compared at.
	constexpr DepthSize PYRAMID_TEST_SIZES[] =
	{
		{ .m_Width = 1, .m_Height = 1 }, // a single texel
		{ .m_Width = 2, .m_Height = 1 }, // a single row
		{ .m_Width = 1, .m_Height = 7 }, // a single column
		{ .m_Width = 5, .m_Height = 3 }, // odd on both sides
		{ .m_Width = 65, .m_Height = 33 }, // odd on several levels
		{ .m_Width = 181, .m_Height = 113 }, // odd and even levels mixed
		{ .m_Width = 192, .m_Height = 192 }, // even for six levels
		{
			.m_Width = 33,
			.m_Height = 31,
		}, // level 0 one texel past a group tile (32) on one side, inside it on the other
		{ .m_Width = 129, .m_Height = 65 }, // the second pass starts from an odd level 3 (9 x 5)
		// Full chains: 11 levels (passes of 4, 4 and 3: the last pass binds a spare texture) and 12 levels (three full
		// passes), odd on every level of the second.
		{ .m_Width = 1920, .m_Height = 1080 },
		{ .m_Width = 2049, .m_Height = 1025 },
	};

	// Depth values in [0, 1) that differ from texel to texel and are the same in every run (xorshift): a level built from other
	// texels than its block's differs from the reference.
	std::vector<f32> MakeDepthPattern(u32 width, u32 height)
	{
		std::vector<f32> depth(static_cast<size_t>(width) * height);
		u32 state = 0x9e3779b9u;

		for (f32& value : depth)
		{
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;
			// 24 bits: every value is exact in a float
			value = static_cast<f32>(state >> 8) / 16777216.0f;
		}

		return depth;
	}

	// True when every level the compute kernel builds for a depth buffer of this size equals BuildHizPyramid's.
	bool IsGPUPyramidEqualToCPU(render::Device& device, render::GPUCuller& culler, const DepthSize& size)
	{
		const std::vector<f32> depth = MakeDepthPattern(size.m_Width, size.m_Height);
		render::HizPyramid reference;
		render::BuildHizPyramid(depth.data(), size.m_Width, size.m_Height, reference);
		// The source stands in for the depth buffer: it has the same nearest, clamping sampler and, unlike it, takes an upload.
		const render::TextureHandle source = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "HizTestDepth",
				.m_Width = size.m_Width,
				.m_Height = size.m_Height,
				.m_Format = render::TextureFormat::R32F,
				.m_IsComputeWritable = true,
			}
		);

		render::TextureHandle levels[render::HIZ_MAX_LEVELS];
		bool isOk = !core::IsNullHandle(source);

		for (u32 level = 0; level < reference.m_LevelCount; ++level)
		{
			levels[level] = render::CreateTexture
			(
				device,
				{
					.m_DebugName = "HizTestLevel",
					.m_Width = reference.m_Width[level],
					.m_Height = reference.m_Height[level],
					.m_Format = render::TextureFormat::R32F,
					.m_IsComputeWritable = true,
				}
			);

			isOk = isOk && !core::IsNullHandle(levels[level]);
		}

		if (isOk && render::BeginFrame(device))
		{
			isOk = render::UploadToTextureLevel
			(
				device,
				source,
				depth.data(),
				static_cast<u32>(depth.size() * sizeof(f32)),
				size.m_Width,
				size.m_Height,
				0,
				0
			);

			render::FlushUploads(device);
			isOk =
				isOk &&
				render::RecordHizPyramid(culler, source, size.m_Width, size.m_Height, levels, reference.m_LevelCount);

			isOk = render::EndFrame(device, {}, nullptr) && isOk;
		}
		else
		{
			isOk = false;
		}

		// One frame per level: a frame reads back one texture.
		for (u32 level = 0; level < reference.m_LevelCount && isOk; ++level)
		{
			std::vector<u8> bytes;
			isOk = render::BeginFrame(device) && render::EndFrame(device, levels[level], &bytes);
			const size_t expectedSize = reference.m_Levels[level].size() * sizeof(f32);
			isOk = isOk &&
				bytes.size() == expectedSize &&
				std::memcmp(bytes.data(), reference.m_Levels[level].data(), expectedSize) == 0;

			if (!isOk)
			{
				std::printf("    depth %u x %u: level %u differs\n", size.m_Width, size.m_Height, level);
			}
		}

		// only the levels this size has: the others were never created
		for (u32 level = 0; level < reference.m_LevelCount; ++level)
		{
			render::DestroyTexture(device, levels[level]);
		}

		render::DestroyTexture(device, source);

		return isOk;
	}

	void CheckGPUPyramids(render::Device& device, const char* shaderDirectory)
	{
		render::GPUCuller culler;

		if (!render::CreateGPUCuller(culler, device, shaderDirectory))
		{
			Check(false, "culler for the pyramid comparison created");

			return;
		}

		bool areAllEqual = true;

		for (const DepthSize& size : PYRAMID_TEST_SIZES)
		{
			areAllEqual &= IsGPUPyramidEqualToCPU(device, culler, size);
		}

		Check(areAllEqual, "every GPU pyramid level equals the CPU's, at odd and even depth sizes");
		render::DestroyGPUCuller(culler);
	}

	struct OcclusionScene
	{
		render::MeshTable m_Meshes;
		render::MaterialTable m_Materials;
		render::InstanceTable m_Instances;
		u32 m_WallCount = 0;
		u32 m_HiddenCount = 0;
	};

	void BuildScene(OcclusionScene& scene)
	{
		scene.m_Meshes = render::CreateMeshTable();
		scene.m_Materials = render::CreateMaterialTable();
		const render::MeshHandle cube = render::AddMesh(scene.m_Meshes, render::MakeMesh(render::MeshShape::CUBE));
		const render::MeshHandle sphere = render::AddMesh(scene.m_Meshes, render::MakeMesh(render::MeshShape::SPHERE));
		render::MaterialRecord wallMaterial;
		wallMaterial.m_BaseColor[0] = 0.5f;
		wallMaterial.m_BaseColor[1] = 0.5f;
		wallMaterial.m_BaseColor[2] = 0.55f;
		render::MaterialRecord redMaterial;
		redMaterial.m_BaseColor[0] = 0.9f;
		redMaterial.m_BaseColor[1] = 0.2f;
		redMaterial.m_BaseColor[2] = 0.2f;
		render::MaterialRecord greenMaterial;
		greenMaterial.m_BaseColor[0] = 0.2f;
		greenMaterial.m_BaseColor[1] = 0.8f;
		greenMaterial.m_BaseColor[2] = 0.3f;
		const render::MaterialHandle wall = render::AddMaterial(scene.m_Materials, wallMaterial);
		const render::MaterialHandle red = render::AddMaterial(scene.m_Materials, redMaterial);
		const render::MaterialHandle green = render::AddMaterial(scene.m_Materials, greenMaterial);
		scene.m_Instances = {};

		// The wall: 13 x 8 cubes of 3 units, a seamless slab from x = -19.5 to 19.5 at WALL_DISTANCE.
		for (i32 column = -6; column <= 6; ++column)
		{
			for (i32 row = -4; row < 4; ++row)
			{
				render::AddInstance
				(
					scene.m_Instances,
					scene.m_Meshes,
					{
						.m_Mesh = cube,
						.m_Material = wall,
						.m_WorldFromLocal = MakeBox(column * 3.0f, row * 3.0f + 1.5f, -WALL_DISTANCE, 3.0f, 3.0f, 1.0f),
					}
				);

				++scene.m_WallCount;
			}
		}

		// Behind the wall: two layers of a wide field of spheres. The ones past the wall's edges are visible once the
		// camera turns.
		for (i32 column = -10; column <= 10; ++column)
		{
			for (i32 row = -3; row <= 3; ++row)
			{
				for (u32 layer = 0; layer < 2; ++layer)
				{
					render::AddInstance
					(
						scene.m_Instances,
						scene.m_Meshes,
						{
							.m_Mesh = sphere,
							.m_Material = red,
							.m_WorldFromLocal = MakeBox(column * 7.0f, row * 6.0f, -22.0f - 12.0f * layer, 2.0f, 2.0f, 2.0f),
						}
					);

					++scene.m_HiddenCount;
				}
			}
		}

		// In front of the wall: always visible, and they cover part of the wall.
		for (u32 i = 0; i < 12; ++i)
		{
			const f32 angle = 0.5f * static_cast<f32>(i);
			render::AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{
					.m_Mesh = sphere,
					.m_Material = green,
					.m_WorldFromLocal = MakeBox(2.5f * std::cos(angle), 2.0f * std::sin(angle), -5.0f, 1.0f, 1.0f, 1.0f),
				}
			);
		}
	}

	core::Mat4 MakeCamera(f32 yaw)
	{
		const core::Vec3 eye =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 0.0f,
		};

		const core::Vec3 target =
		{
			.x = std::sin(yaw) * 10.0f,
			.y = 0.0f,
			.z = -std::cos(yaw) * 10.0f,
		};

		return core::Multiply
		(
			core::Perspective(FIELD_OF_VIEW, 1.0f, NEAR_PLANE, FAR_PLANE),
			core::LookAt
			(
				eye,
				target,
				{
					.x = 0.0f,
					.y = 1.0f,
					.z = 0.0f,
				}
			)
		);
	}

	bool MakeRenderer
	(
		render::Renderer& renderer,
		render::Device& device,
		const char* shaderDirectory,
		bool usesOcclusion,
		const render::RenderContext& context,
		u32 sampleCount
	)
	{
		render::ShaderBlobs blobs;

		if (!render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(device), blobs) ||
			!render::CreateRenderer(renderer, device, IMAGE_SIZE, IMAGE_SIZE, blobs, context, sampleCount) ||
			!render::EnableGPUCulling(renderer, shaderDirectory))
		{
			return false;
		}

		renderer.m_CullMode = render::CullMode::GPU;
		renderer.m_Occlusion.m_IsEnabled = usesOcclusion;

		return true;
	}

	struct FrameResult
	{
		std::vector<u8> m_Image;
		render::FrameStats m_Stats;
		u32 m_FrustumCount = 0;
		bool m_Ok = false;
	};

	FrameResult RenderFrame(render::Renderer& renderer, OcclusionScene& scene, f32 yaw)
	{
		FrameResult result;
		const core::Mat4 camera = MakeCamera(yaw);
		const render::CullView cullView = render::MakeCullView
		(
			camera,
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = 0.0f,
			},
			FAR_PLANE,
			render::PassType::FORWARD
		);

		std::vector<u32> frustumRows;
		render::CullInstances(scene.m_Instances, cullView, frustumRows);
		result.m_FrustumCount = static_cast<u32>(frustumRows.size());
		render::ViewParameters view;
		view.m_ViewProjection = camera;
		view.m_CameraPosition =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 0.0f,
		};

		result.m_Ok = render::RenderScene
		(
			renderer,
			scene.m_Meshes,
			scene.m_Materials,
			scene.m_Instances,
			cullView,
			view,
			result.m_Stats,
			&result.m_Image
		);

		return result;
	}

	struct Step
	{
		f32 m_Yaw;
		bool m_IsRepeat; // same view as the frame before
	};

	// Turn the camera: frame 0 is the empty history, frames 1 and 2 repeat frame 1's view, then the view turns on.
	std::vector<Step> MakeSteps()
	{
		std::vector<Step> steps =
		{
			{ .m_Yaw = 0.0f, .m_IsRepeat = false },
			{ .m_Yaw = 0.0f, .m_IsRepeat = true },
			{ .m_Yaw = 0.0f, .m_IsRepeat = true },
		};

		for (u32 i = 1; i <= TURN_FRAME_COUNT; ++i)
		{
			steps.push_back({ .m_Yaw = 0.14f * static_cast<f32>(i), .m_IsRepeat = false });
		}

		steps.push_back({ .m_Yaw = 0.14f * TURN_FRAME_COUNT, .m_IsRepeat = true });

		return steps;
	}

	// Renders the turning frames with a frustum-only and an occluding renderer at `sampleCount` and checks that the pictures
	// match and the statistics add up. `expectsOcclusion` false: the occluding renderer must fall back to the frustum alone
	// (a multisampled view on a device without a MAX depth resolve) and report nothing occluded.
	void CheckOcclusionAgainstFrustum
	(
		render::Device& device,
		const char* shaderDirectory,
		const render::RenderContext& renderContext,
		OcclusionScene& scene,
		u32 sampleCount,
		bool expectsOcclusion
	)
	{
		render::Renderer plain;
		render::Renderer occluding;
		const bool isPlainMade = MakeRenderer(plain, device, shaderDirectory, false, renderContext, sampleCount);
		const bool isOccludingMade = MakeRenderer(occluding, device, shaderDirectory, true, renderContext, sampleCount);
		Check(isPlainMade && isOccludingMade, "renderers with and without occlusion culling created");

		if (!isPlainMade || !isOccludingMade)
		{
			render::DestroyRenderer(occluding);
			render::DestroyRenderer(plain);

			return;
		}

		Check
		(
			plain.m_SampleCount == sampleCount && occluding.m_SampleCount == sampleCount,
			"both renderers took the sample count asked for"
		);

		const std::vector<Step> steps = MakeSteps();
		bool isEveryPictureEqual = true;
		bool isEveryFrameCulling = true;
		bool isNothingOccluded = true;
		bool areCountsConsistent = true;
		bool isIdentityExact = true;
		bool isFirstFrameDrawingAll = true;
		u32 totalOccluded = 0;
		u32 totalDrawn = 0;
		u32 totalFrustum = 0;
		f64 worstMean = 0.0;
		f64 worstOffShare = 0.0;

		for (u32 frame = 0; frame < static_cast<u32>(steps.size()); ++frame)
		{
			const FrameResult reference = RenderFrame(plain, scene, steps[frame].m_Yaw);
			const FrameResult test = RenderFrame(occluding, scene, steps[frame].m_Yaw);
			Check(reference.m_Ok && test.m_Ok, "both frames render");
			// The two paths order a mesh's instances differently (atomics), so exact depth ties may resolve differently on a
			// few edge pixels.
			const render::gputest::PictureDifference difference =
				render::gputest::ComparePictures(reference.m_Image, test.m_Image, CLEAR_DIFFERENCE);

			const f64 mean = difference.m_Mean;
			const f64 offShare = difference.m_BadFraction;
			worstMean = std::max(worstMean, mean);
			worstOffShare = std::max(worstOffShare, offShare);
			const render::FrameStats& s = test.m_Stats;
			std::printf
			(
				"    frame %u yaw %.2f: frustum %u (reference %u), drawn %u, occluded %u, compute passes %u, mean diff "
				"%.3f, off %.4f %%\n",
				frame,
				steps[frame].m_Yaw,
				test.m_FrustumCount,
				reference.m_Stats.m_InstancesVisible,
				s.m_InstancesVisible,
				s.m_InstancesOccluded,
				s.m_ComputePasses,
				mean,
				offShare * 100.0
			);

			isEveryPictureEqual &= mean < 0.5 && offShare < 0.001;
			isEveryFrameCulling &= frame == 0 || s.m_InstancesOccluded > 0;
			isNothingOccluded &= s.m_InstancesOccluded == 0;
			areCountsConsistent &= reference.m_Stats.m_InstancesVisible == test.m_FrustumCount;
			areCountsConsistent &= s.m_InstancesVisible + s.m_InstancesOccluded >= test.m_FrustumCount &&
				s.m_InstancesVisible <= test.m_FrustumCount;

			if (frame == 0)
			{
				isFirstFrameDrawingAll &= s.m_InstancesVisible == test.m_FrustumCount && s.m_InstancesOccluded == 0;
			}
			else if (steps[frame].m_IsRepeat && frame >= 2)
			{
				isIdentityExact &= s.m_InstancesVisible + s.m_InstancesOccluded == test.m_FrustumCount;
			}

			totalOccluded += s.m_InstancesOccluded;
			totalDrawn += s.m_InstancesVisible;
			totalFrustum += test.m_FrustumCount;
		}

		Check(isEveryPictureEqual, "every picture equals the frustum-only picture (nothing visible was culled)");

		std::printf
		(
			"    worst mean difference %.3f, worst share of clearly different pixels %.4f %%\n",
			worstMean,
			worstOffShare * 100.0
		);

		Check
		(
			areCountsConsistent,
			"drawn instances lie between 'frustum - occluded' and 'frustum', and match the CPU's frustum count"
		);

		Check(isFirstFrameDrawingAll, "frame 0 (no history, no depth yet) draws everything in the frustum and hides nothing");

		Check
		(
			isIdentityExact,
			"repeated frames from the third of a static view: drawn + occluded equals the frustum-visible count exactly"
		);

		std::printf("    over all frames: frustum %u, drawn %u, occluded %u\n", totalFrustum, totalDrawn, totalOccluded);

		if (expectsOcclusion)
		{
			Check(isEveryFrameCulling, "the test culls: every frame after the first has occluded instances");
			Check(totalDrawn < totalFrustum, "with occlusion fewer instances are drawn than the frustum alone passes");
		}
		else
		{
			Check(isNothingOccluded, "no MAX depth resolve here: the multisampled view falls back to the frustum alone");
		}

		render::DestroyRenderer(occluding);
		render::DestroyRenderer(plain);
	}

	// The sub-pixel gap case: a wall that fills the picture has a vertical gap narrower than a pixel.
	//
	// Setup:
	//   - The gap is placed inside one pixel column.
	//   - Two of the four standard sample positions (x 0.625 and 0.875 of the pixel) see through it.
	//   - The other two (x 0.125 and 0.375, sample 0 among them) and the pixel centre do not.
	//   - A red cube behind the wall shows only through those samples.
	//
	// Expected:
	//   - The depth the pyramid reads must keep them: with MAX the gap pixels hold the cube's depth, so it stays drawn.
	//   - SAMPLE_ZERO or MIN would hand the pyramid the wall's depth there and cull the cube.
	constexpr u32 GAP_COLUMN = 100; // the pixel column the gap crosses
	constexpr f32 GAP_START = 0.56f; // the gap in that column, as a fraction of the pixel
	constexpr f32 GAP_END = 0.94f;
	constexpr f32 GAP_WALL_DISTANCE = 5.0f;
	constexpr f32 GAP_WALL_HALF_SIZE = 10.0f; // wider and higher than the view at GAP_WALL_DISTANCE
	constexpr f32 GAP_WALL_THICKNESS = 0.002f; // thin, so the gap's edges project from one depth
	constexpr f32 GAP_CUBE_DISTANCE = 20.0f;
	constexpr f32 GAP_CUBE_SIZE = 1.5f;
	constexpr f32 GAP_HIDDEN_CUBE_X = -3.0f; // a second cube far from the gap: wholly behind the wall, so it is culled
	constexpr u32 GAP_FRAME_COUNT = 4; // the history settles in the third frame; the last is checked
	// a pixel shows the red cube when its red channel exceeds its green by more than this (the wall is grey)
	constexpr i32 RED_EXCESS = 16;
	constexpr u32 RGBA_BYTES = 4;

	// The world x at `distance` in front of the yaw-0 camera that lands on framebuffer x `pixelX` (x is linear in ndc there).
	f32 WorldXForPixel(const core::Mat4& camera, f32 distance, f32 pixelX)
	{
		const core::Vec3 zero =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = -distance,
		};

		const core::Vec3 one =
		{
			.x = 1.0f,
			.y = 0.0f,
			.z = -distance,
		};

		const f32 ndcAtZero = core::ProjectPoint(camera, zero).x;
		const f32 ndcAtOne = core::ProjectPoint(camera, one).x;
		const f32 ndc = pixelX / static_cast<f32>(IMAGE_SIZE) * 2.0f - 1.0f;

		return (ndc - ndcAtZero) / (ndcAtOne - ndcAtZero);
	}

	void BuildGapScene(OcclusionScene& scene, const core::Mat4& camera)
	{
		scene.m_Meshes = render::CreateMeshTable();
		scene.m_Materials = render::CreateMaterialTable();
		scene.m_Instances = {};
		const render::MeshHandle cube = render::AddMesh(scene.m_Meshes, render::MakeMesh(render::MeshShape::CUBE));
		render::MaterialRecord wallMaterial;
		wallMaterial.m_BaseColor[0] = 0.5f;
		wallMaterial.m_BaseColor[1] = 0.5f;
		wallMaterial.m_BaseColor[2] = 0.5f;
		render::MaterialRecord redMaterial;
		redMaterial.m_BaseColor[0] = 0.9f;
		redMaterial.m_BaseColor[1] = 0.1f;
		redMaterial.m_BaseColor[2] = 0.1f;
		const render::MaterialHandle wall = render::AddMaterial(scene.m_Materials, wallMaterial);
		const render::MaterialHandle red = render::AddMaterial(scene.m_Materials, redMaterial);
		const f32 gapLeft = WorldXForPixel(camera, GAP_WALL_DISTANCE, static_cast<f32>(GAP_COLUMN) + GAP_START);
		const f32 gapRight = WorldXForPixel(camera, GAP_WALL_DISTANCE, static_cast<f32>(GAP_COLUMN) + GAP_END);
		const f32 wallSize = 2.0f * GAP_WALL_HALF_SIZE;
		const f32 leftWidth = gapLeft + GAP_WALL_HALF_SIZE;
		const f32 rightWidth = GAP_WALL_HALF_SIZE - gapRight;
		const f32 cubeX = WorldXForPixel(camera, GAP_CUBE_DISTANCE, static_cast<f32>(GAP_COLUMN) + 0.5f);
		// the two halves of the wall, the cube seen through the gap, the hidden cube
		const core::Affine boxes[] =
		{
			MakeBox(gapLeft - 0.5f * leftWidth, 0.0f, -GAP_WALL_DISTANCE, leftWidth, wallSize, GAP_WALL_THICKNESS),
			MakeBox(gapRight + 0.5f * rightWidth, 0.0f, -GAP_WALL_DISTANCE, rightWidth, wallSize, GAP_WALL_THICKNESS),
			MakeBox(cubeX, 0.0f, -GAP_CUBE_DISTANCE, GAP_CUBE_SIZE, GAP_CUBE_SIZE, GAP_CUBE_SIZE),
			MakeBox(GAP_HIDDEN_CUBE_X, 0.0f, -GAP_CUBE_DISTANCE, GAP_CUBE_SIZE, GAP_CUBE_SIZE, GAP_CUBE_SIZE),
		};

		for (u32 i = 0; i < std::size(boxes); ++i)
		{
			render::AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{
					.m_Mesh = cube,
					.m_Material = i < 2 ? wall : red,
					.m_WorldFromLocal = boxes[i],
				}
			);
		}
	}

	// Whether the pixel at `row` of the gap column shows the red cube.
	bool ShowsCube(const std::vector<u8>& image, u32 row)
	{
		const size_t at = (static_cast<size_t>(row) * IMAGE_SIZE + GAP_COLUMN) * RGBA_BYTES;
		const i32 redExcess = static_cast<i32>(image[at]) - static_cast<i32>(image[at + 1]);

		return redExcess > RED_EXCESS;
	}

	// Native Vulkan with the MAX depth resolve, at `sampleCount` samples: the cube seen through the sub-pixel gap is never
	// culled. Assumes the standard sample positions (VkPhysicalDeviceLimits::standardSampleLocations).
	void CheckSubPixelGap
	(
		render::Device& device,
		const char* shaderDirectory,
		const render::RenderContext& renderContext,
		u32 sampleCount
	)
	{
		const core::Mat4 camera = MakeCamera(0.0f);
		OcclusionScene scene;
		BuildGapScene(scene, camera);
		render::Renderer plain;
		render::Renderer occluding;
		const bool isPlainMade = MakeRenderer(plain, device, shaderDirectory, false, renderContext, sampleCount);
		const bool isOccludingMade = MakeRenderer(occluding, device, shaderDirectory, true, renderContext, sampleCount);
		Check(isPlainMade && isOccludingMade, "renderers for the sub-pixel gap created");
		u32 cubePixelCount = 0;
		u32 lostPixelCount = 0;
		u32 lastOccluded = 0;
		bool areFramesRendered = isPlainMade && isOccludingMade;

		for (u32 frame = 0; frame < GAP_FRAME_COUNT && areFramesRendered; ++frame)
		{
			const FrameResult reference = RenderFrame(plain, scene, 0.0f);
			const FrameResult test = RenderFrame(occluding, scene, 0.0f);
			areFramesRendered = reference.m_Ok && test.m_Ok;
			lastOccluded = test.m_Stats.m_InstancesOccluded;
			const bool isLastFrame = frame + 1 == GAP_FRAME_COUNT;

			for (u32 row = 0; row < IMAGE_SIZE && isLastFrame && areFramesRendered; ++row)
			{
				const bool isCubeInReference = ShowsCube(reference.m_Image, row);
				const bool isCubeInTest = ShowsCube(test.m_Image, row);
				cubePixelCount += isCubeInReference ? 1u : 0u;
				lostPixelCount += (isCubeInReference && !isCubeInTest) ? 1u : 0u;
			}
		}

		constexpr const char* MESSAGE = "    gap column %u: cube in %u pixels of the reference, lost in %u; occluded %u\n";
		std::printf(MESSAGE, GAP_COLUMN, cubePixelCount, lostPixelCount, lastOccluded);

		Check(areFramesRendered, "the sub-pixel gap frames render");
		Check(cubePixelCount > 0, "the reference shows the cube through the sub-pixel gap (two of four samples)");
		Check(lostPixelCount == 0, "occlusion keeps the cube seen only through some samples (MAX depth resolve)");
		Check(lastOccluded > 0, "the cube wholly behind the wall is culled (the pyramid is in use)");

		render::DestroyRenderer(occluding);
		render::DestroyRenderer(plain);
		render::DestroyMeshTable(scene.m_Meshes);
		render::DestroyMaterialTable(scene.m_Materials);
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		if (render::gputest::ParseCommonOption(argc, argv, i, options))
		{
			continue;
		}

		// this program has no options of its own: a typo must not run the default backend silently
		std::printf("FAIL: unknown option or missing value: %s\n", argv[i]);

		return 1;
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	char shaderDirectory[512];
	render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
	const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
	render::Renderer probe;

	if (!MakeRenderer(probe, device, shaderDirectory, false, renderContext, render::SINGLE_SAMPLE))
	{
		std::printf("%s: shaders missing or compute pipelines not available\n", ARE_SHADER_BLOBS_REQUIRED ? "FAIL" : "SKIP");
		render::DestroyDevice(device);

		return ARE_SHADER_BLOBS_REQUIRED ? 1 : EXIT_SKIPPED;
	}

	render::DestroyRenderer(probe);
	const render::Capabilities& caps = device.m_Capabilities;
	constexpr const char* HEADER = "Hi-Z occlusion on %s (%s): depth resolve MAX %s\n";
	std::printf
	(
		HEADER,
		render::GetBackendName(device),
		caps.m_DeviceName,
		caps.m_SupportsDepthResolveMax ? "supported" : "not supported"
	);

	CheckGPUPyramids(device, shaderDirectory);
	OcclusionScene scene;
	BuildScene(scene);
	std::printf("one sample\n");
	CheckOcclusionAgainstFrustum(device, shaderDirectory, renderContext, scene, render::SINGLE_SAMPLE, true);
	// Under MSAA the first forward pass resolves its depth with MAX for the pyramid (native Vulkan with the mode); elsewhere
	// the view must fall back to the frustum alone and still draw the same picture.
	constexpr u32 MULTISAMPLE_COUNT = render::DEFAULT_VIEW_SAMPLE_COUNT;

	if ((caps.m_AttachmentSampleCounts & MULTISAMPLE_COUNT) != 0)
	{
		std::printf("%u samples\n", MULTISAMPLE_COUNT);
		const bool expectsOcclusion = caps.m_SupportsDepthResolveMax;
		CheckOcclusionAgainstFrustum(device, shaderDirectory, renderContext, scene, MULTISAMPLE_COUNT, expectsOcclusion);

		if (expectsOcclusion)
		{
			std::printf("%u samples, a cube seen through a sub-pixel gap\n", MULTISAMPLE_COUNT);
			CheckSubPixelGap(device, shaderDirectory, renderContext, MULTISAMPLE_COUNT);
		}
	}
	else
	{
		std::printf("%u samples: not supported by this device, skipped\n", MULTISAMPLE_COUNT);
	}

	// Planned barriers (default): every planned layout agreed with the backend's own tracking.
	Check(device.m_PlannedLayoutMismatchCount == 0, "planned transitions agree with the backend's texture layouts");

	render::DestroyMeshTable(scene.m_Meshes);
	render::DestroyMaterialTable(scene.m_Materials);
	render::DestroyDevice(device);

	return render::gputest::FinishTest(g_FailureCount);
}
