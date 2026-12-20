// Source/Render/Tests/ViewerPictureHashTests.cpp
// Host-free tests of HashViewerPicture (ModelViewer.h), the number a caller compares before it renders the model viewer
// again: equal while nothing of the picture changed, different after each kind of change. The viewer here has no device:
// only the calls that make no device call are used, and the handles of what a device would own are written by hand.

#include <limits>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Arena.h"
#include "Core/TrackingAllocator.h"
#include "Render/ModelViewer.h"

namespace r = render;

namespace
{
	constexpr u32 PICTURE_SIZE = 64;
	constexpr u32 DRAW_COUNT = 2;
	constexpr f32 SUN_LUX = 3.0f;
	constexpr f32 LAMP_CANDELA = 5.0f;

	// A viewer as it stands after a model and an environment were set, with two lights.
	struct HashedViewer
	{
		r::ModelViewer m_Viewer;
		std::vector<r::LightHandle> m_Lights;

		HashedViewer()
		{
			m_Viewer.m_Width = PICTURE_SIZE;
			m_Viewer.m_Height = PICTURE_SIZE;
			CHECK(core::SetCount(m_Viewer.m_Draws, DRAW_COUNT));
			m_Viewer.m_BoundingSphere.m_Radius = 1.0f;
			m_Viewer.m_ColorTarget = { .m_Index = 1, .m_Generation = 1 };
			m_Viewer.m_ShadowMap = { .m_Index = 2, .m_Generation = 1 };
			m_Viewer.m_SpecularCube = { .m_Index = 3, .m_Generation = 1 };
			m_Viewer.m_BrdfLut = { .m_Index = 4, .m_Generation = 1 };
			m_Viewer.m_GraphCompile.m_Parameters = { 1.0f, 0.5f, 0.25f, 1.0f };
			// One four-component slot: a parameter edit writes only where the material in use placed a slot.
			m_Viewer.m_GraphCompile.m_ParameterPlaces = { material::ParameterPlace{} };
			m_Viewer.m_Lights = r::CreateLightTable();
			AddBothLights();
		}

		~HashedViewer()
		{
			r::DestroyLightTable(m_Viewer.m_Lights);
		}

		HashedViewer(const HashedViewer&) = delete;
		HashedViewer& operator=(const HashedViewer&) = delete;

		void AddBothLights()
		{
			m_Lights.push_back(r::ViewerAddLight
			(
				m_Viewer,
				r::MakeDirectionalLight
				(
					{
						.x = 0.0f,
						.y = -1.0f,
						.z = 0.0f,
					},
					SUN_LUX
				)
			));

			m_Lights.push_back(r::ViewerAddLight
			(
				m_Viewer,
				r::MakePointLight
				(
					{
						.x = 1.0f,
						.y = 1.0f,
						.z = 1.0f,
					},
					LAMP_CANDELA
				)
			));
		}
	};

	// True when `change` gives the picture another number, and a second look at the changed viewer the same one.
	template <typename Change>
	bool IsSeen(Change&& change)
	{
		HashedViewer hashed;
		r::ViewerCamera camera;
		const u64 before = r::HashViewerPicture(hashed.m_Viewer, camera);
		change(hashed, camera);
		const u64 after = r::HashViewerPicture(hashed.m_Viewer, camera);

		return after != before && r::HashViewerPicture(hashed.m_Viewer, camera) == after;
	}

	constexpr u64 TRIANGLE_INDEX_COUNT = 3;
	constexpr f32 LOD_ERROR = 0.5f;

	// Two primitives of one triangle each (indices 0 1 2); the first also has one simplified level of three indices.
	r::ModelAsset MakeTwoTriangleModel()
	{
		r::ModelAsset model;
		model.m_Primitives.resize(2);

		for (r::ModelPrimitive& primitive : model.m_Primitives)
		{
			primitive.m_Mesh.m_Vertices.resize(TRIANGLE_INDEX_COUNT);
			primitive.m_Mesh.m_Indices = { 0, 1, 2 };
		}

		model.m_Primitives[0].m_LodIndices = { 0, 1, 2 };
		model.m_Primitives[0].m_Lods =
		{
			{
				.m_FirstIndex = 0,
				.m_IndexCount = TRIANGLE_INDEX_COUNT,
				.m_Error = LOD_ERROR,
			},
		};

		model.m_Images.resize(2);
		model.m_Samplers.resize(1);
		model.m_Materials.resize(1);
		model.m_Instances.resize(2);
		model.m_Lights.resize(1);

		return model;
	}

	// The state of an allocator that refuses its allocation number `m_RefusedCall` (counting from 0) and takes every other
	// one from the heap, so a test can make each array of a function fail in turn.
	struct RefuseOneAllocation
	{
		u32 m_CallCount = 0;
		u32 m_RefusedCall = 0;
	};

	void* RefuseOneAllocationAllocate(void* context, u64 size, u64 alignment)
	{
		RefuseOneAllocation& state = *static_cast<RefuseOneAllocation*>(context);
		const u32 call = state.m_CallCount;
		++state.m_CallCount;

		if (call == state.m_RefusedCall)
		{
			return nullptr;
		}

		return core::Allocate(core::HeapAllocator(), size, alignment);
	}

	bool RefuseOneAllocationResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void RefuseOneAllocationFree(void*, void* memory, u64 size, u64 alignment)
	{
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	constexpr core::AllocatorFunctions REFUSE_ONE_ALLOCATION_FUNCTIONS
	{
		.m_Allocate = RefuseOneAllocationAllocate,
		.m_Resize = RefuseOneAllocationResize,
		.m_Free = RefuseOneAllocationFree,
	};

	constexpr u32 NO_REFUSED_CALL = 0xffffffffu;
} // namespace

TEST_CASE("AnUnchangedViewerKeepsItsPictureHash")
{
	HashedViewer hashed;
	const r::ViewerCamera camera;
	const u64 before = r::HashViewerPicture(hashed.m_Viewer, camera);
	CHECK(r::HashViewerPicture(hashed.m_Viewer, camera) == before);

	// Two equal viewers give one number: nothing of it comes from an address.
	HashedViewer twin;
	CHECK(r::HashViewerPicture(twin.m_Viewer, camera) == before);

	// Settings written again with the values they had.
	r::ViewerUseGraphMaterial(hashed.m_Viewer, false);
	r::ViewerSetModelLightsEnabled(hashed.m_Viewer, true);
	REQUIRE(r::ViewerSetShadowSettings(hashed.m_Viewer, hashed.m_Viewer.m_Shadow));
	CHECK(r::HashViewerPicture(hashed.m_Viewer, camera) == before);
}

TEST_CASE("LightsAddedAgainNewestRemovedFirstKeepThePictureHash")
{
	// What a panel does every frame: it removes its lights and adds them again. The handles are new each time.
	HashedViewer hashed;
	const r::ViewerCamera camera;
	const u64 before = r::HashViewerPicture(hashed.m_Viewer, camera);

	for (u32 frame = 0; frame < 3; ++frame)
	{
		for (size_t i = hashed.m_Lights.size(); i-- > 0;)
		{
			REQUIRE(r::ViewerRemoveLight(hashed.m_Viewer, hashed.m_Lights[i]));
		}

		hashed.m_Lights.clear();
		hashed.AddBothLights();
		CHECK(r::HashViewerPicture(hashed.m_Viewer, camera) == before);
	}
}

TEST_CASE("EveryViewerViewFieldChangesThePictureHash")
{
	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_Yaw += 0.01f; }));

	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_Pitch += 0.01f; }));

	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_DistanceScale += 0.01f; }));

	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_FieldOfView += 0.01f; }));

	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_Exposure += 0.01f; }));

	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_EnvironmentRotation += 0.01f; }));

	CHECK(IsSeen([](HashedViewer&, r::ViewerCamera& camera) { camera.m_BackgroundPeak += 0.01f; }));
}

TEST_CASE("EveryBloomSettingChangesThePictureHash")
{
	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Bloom.m_IsEnabled = false; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Bloom.m_Threshold += 0.1f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Bloom.m_Knee += 0.1f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Bloom.m_Intensity += 0.01f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Bloom.m_Scatter -= 0.05f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Bloom.m_LevelCount -= 1; }));

	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::ViewerBloomSettings softer = hashed.m_Viewer.m_Bloom;
			softer.m_Intensity *= 0.5f;
			r::ViewerSetBloom(hashed.m_Viewer, softer);
		}
	));
}

TEST_CASE("BloomSettingsAreClampedToWhatTheShadersHandle")
{
	r::ModelViewer viewer;
	r::ViewerSetBloom
	(
		viewer,
		{
			.m_IsEnabled = true,
			.m_Threshold = -3.0f,
			.m_Knee = 0.0f,
			.m_Intensity = 1e9f,
			.m_Scatter = 7.0f,
			.m_LevelCount = 99,
		}
	);

	CHECK(viewer.m_Bloom.m_Threshold == 0.0f);
	CHECK(viewer.m_Bloom.m_Knee > 0.0f); // the soft threshold divides by the knee
	CHECK(viewer.m_Bloom.m_Intensity < 10.0f);
	CHECK(viewer.m_Bloom.m_Scatter == 1.0f);
	CHECK(viewer.m_Bloom.m_LevelCount == r::VIEWER_MAX_BLOOM_LEVELS);
	r::ViewerSetBloom(viewer, { .m_LevelCount = 0 });
	CHECK(viewer.m_Bloom.m_LevelCount == 1);
}

TEST_CASE("BloomLevelsHalveUntilTheSmallestKeepsEightTexels")
{
	CHECK(r::ViewerBloomLevelCount(1024, 1024, 5) == 5);
	CHECK(r::ViewerBloomLevelCount(256, 256, 5) == 5); // 128, 64, 32, 16, 8
	CHECK(r::ViewerBloomLevelCount(256, 256, 6) == 5); // a sixth level would be 4 texels
	CHECK(r::ViewerBloomLevelCount(96, 96, 5) == 3); // 48, 24, 12
	CHECK(r::ViewerBloomLevelCount(4096, 64, 6) == 3); // the short side decides: 32, 16, 8
	CHECK(r::ViewerBloomLevelCount(15, 15, 5) == 0); // too small for a half-size level of 8
	CHECK(r::ViewerBloomLevelCount(1024, 1024, 0) == 0);
	CHECK(r::ViewerBloomLevelCount(1 << 20, 1 << 20, 99) == r::VIEWER_MAX_BLOOM_LEVELS);
}

TEST_CASE("SceneAndEnvironmentChangesChangeThePictureHash")
{
	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			// Hiding a draw: the editor sends the worlds again.
			const core::Affine worlds[DRAW_COUNT] = {};
			const u8 shown[DRAW_COUNT] = { 1, 0 };
			r::ViewerSetInstanceTransforms(hashed.m_Viewer, worlds, shown);
		}
	));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { ++hashed.m_Viewer.m_ContentRevision; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_UsesLods = false; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_LodMaxErrorPixels *= 2.0f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_BoundingSphere.m_Radius = 2.0f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Width *= 2; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { ++hashed.m_Viewer.m_SpecularCube.m_Generation; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { ++hashed.m_Viewer.m_ColorTarget.m_Generation; }));
}

TEST_CASE("LightAndShadowChangesChangeThePictureHash")
{
	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::ViewerRemoveLight(hashed.m_Viewer, hashed.m_Lights[1]);
		}
	));

	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::FindLight(hashed.m_Viewer.m_Lights, hashed.m_Lights[0])->m_Direction = { 1.0f,
				0.0f,
				0.0f };
		}
	));

	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::FindLight(hashed.m_Viewer.m_Lights, hashed.m_Lights[0])->m_CastsShadow = false;
		}
	));

	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::FindLight(hashed.m_Viewer.m_Lights, hashed.m_Lights[1])->m_Color[2] = 0.25f;
		}
	));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Shadow.m_IsEnabled = false; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Shadow.m_DepthBiasTexels += 1.0f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Shadow.m_NormalBiasTexels += 1.0f; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_Shadow.m_PcfRadius += 1; }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { ++hashed.m_Viewer.m_ShadowMap.m_Generation; }));
}

TEST_CASE("GraphMaterialChangesChangeThePictureHash")
{
	// A finished compile: the polled viewer holds a complete set of pipelines.
	const auto buildPipelines = [](r::ModelViewer& viewer)
	{
		viewer.m_GraphPipelines.m_FragmentShader = { .m_Index = 1, .m_Generation = 1 };
		viewer.m_GraphPipelines.m_Pipeline = { .m_Index = 1, .m_Generation = 1 };
		viewer.m_GraphPipelines.m_BlobHash = 1;
	};

	CHECK(IsSeen
	(
		[&](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::ViewerUseGraphMaterial(hashed.m_Viewer, true);
			buildPipelines(hashed.m_Viewer);
		}
	));

	CHECK(IsSeen([&](HashedViewer& hashed, r::ViewerCamera&) { buildPipelines(hashed.m_Viewer); }));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { hashed.m_Viewer.m_GraphPipelines.m_BlobHash = 2; }));

	CHECK(IsSeen
	(
		[](HashedViewer& hashed, r::ViewerCamera&)
		{
			r::SetMaterialCompileParameter(hashed.m_Viewer.m_GraphCompile, 0, { 0.0f, 0.5f, 0.25f, 1.0f });
		}
	));

	CHECK(IsSeen([](HashedViewer& hashed, r::ViewerCamera&) { ++hashed.m_Viewer.m_GraphTextures[0].m_Generation; }));
}

// The HDR target format (ModelViewer.h ChooseViewerHDRFormat): the 32-bit packed format only on a
// tile GPU that can blend into it when nothing is asked, never where the device cannot blend into it, and RGBA16F
// whenever it is asked.
TEST_CASE("ViewerHDRFormatIsPackedOnlyOnTileGpusThatCanBlendIntoIt")
{
	r::Capabilities desktop;
	desktop.m_SupportsRgba16FColor = true;
	desktop.m_SupportsRg11b10fColor = true;
	r::Capabilities tile = desktop;
	tile.m_Tiers = r::DEVICE_TIER_TRANSIENT;
	r::Capabilities tileWithoutPacked = tile;
	tileWithoutPacked.m_SupportsRg11b10fColor = false;

	// nothing asked: a desktop GPU keeps RGBA16F, so its pictures and goldens stay as they were
	CHECK(r::ChooseViewerHDRFormat(desktop, r::ViewerHDRFormat::AUTO) == r::VIEWER_HDR_FORMAT);
	CHECK(r::ChooseViewerHDRFormat(tile, r::ViewerHDRFormat::AUTO) == r::VIEWER_PACKED_HDR_FORMAT);
	CHECK(r::ChooseViewerHDRFormat(tileWithoutPacked, r::ViewerHDRFormat::AUTO) == r::VIEWER_HDR_FORMAT);

	// asked for the packed format: given wherever the device can blend into it
	CHECK(r::ChooseViewerHDRFormat(desktop, r::ViewerHDRFormat::RG11B10F) == r::VIEWER_PACKED_HDR_FORMAT);
	CHECK(r::ChooseViewerHDRFormat(tileWithoutPacked, r::ViewerHDRFormat::RG11B10F) == r::VIEWER_HDR_FORMAT);

	// asked for RGBA16F: always
	CHECK(r::ChooseViewerHDRFormat(tile, r::ViewerHDRFormat::RGBA16F) == r::VIEWER_HDR_FORMAT);

	// half the bytes per pixel of the format it replaces
	CHECK(r::BytesPerPixel(r::VIEWER_PACKED_HDR_FORMAT) * 2 == r::BytesPerPixel(r::VIEWER_HDR_FORMAT));
}

TEST_CASE("ClampViewerCameraKeepsTheFitMathsFiniteAndTheViewOffTheUpAxis")
{
	const r::ViewerCamera defaults;
	const f32 notANumber = std::numeric_limits<f32>::quiet_NaN();
	const f32 infinity = std::numeric_limits<f32>::infinity();

	// a camera inside the ranges is kept as it is
	const r::ViewerCamera inside;
	const r::ViewerCamera kept = r::ClampViewerCamera(inside);
	CHECK(kept.m_Yaw == inside.m_Yaw);
	CHECK(kept.m_Pitch == inside.m_Pitch);
	CHECK(kept.m_DistanceScale == inside.m_DistanceScale);
	CHECK(kept.m_FieldOfView == inside.m_FieldOfView);

	// a field of view of 0 would divide by sin(0); a pitch of pi / 2 makes the view parallel to the up axis
	const r::ViewerCamera extreme = r::ClampViewerCamera(
	{
		.m_Pitch = 1.5707964f,
		.m_DistanceScale = 0.0f,
		.m_FieldOfView = 0.0f,
	});

	CHECK(extreme.m_FieldOfView == r::VIEWER_ACCEPTED_MIN_FIELD_OF_VIEW);
	CHECK(extreme.m_DistanceScale == r::VIEWER_ACCEPTED_MIN_DISTANCE_SCALE);
	CHECK(extreme.m_Pitch == r::CAMERA_ELEVATION_LIMIT);

	const r::ViewerCamera large = r::ClampViewerCamera(
	{
		.m_Pitch = -4.0f,
		.m_DistanceScale = infinity,
		.m_FieldOfView = 2.0f * 3.14159265f,
	});

	CHECK(large.m_FieldOfView == r::VIEWER_ACCEPTED_MAX_FIELD_OF_VIEW);
	CHECK(large.m_DistanceScale == r::VIEWER_ACCEPTED_MAX_DISTANCE_SCALE);
	CHECK(large.m_Pitch == -r::CAMERA_ELEVATION_LIMIT);

	// not a number: the default
	const r::ViewerCamera broken = r::ClampViewerCamera(
	{
		.m_Yaw = notANumber,
		.m_Pitch = notANumber,
		.m_DistanceScale = notANumber,
		.m_FieldOfView = notANumber,
	});

	CHECK(broken.m_Yaw == defaults.m_Yaw);
	CHECK(broken.m_Pitch == defaults.m_Pitch);
	CHECK(broken.m_DistanceScale == defaults.m_DistanceScale);
	CHECK(broken.m_FieldOfView == defaults.m_FieldOfView);

	// the hash is of the camera that is rendered: two requests that clamp to one camera give one number
	HashedViewer hashed;
	CHECK
	(
		r::HashViewerPicture(hashed.m_Viewer, { .m_FieldOfView = 0.0f }) ==
		r::HashViewerPicture(hashed.m_Viewer, { .m_FieldOfView = r::VIEWER_ACCEPTED_MIN_FIELD_OF_VIEW })
	);
}

// No hidden heap: every array the viewer keeps of its model (draws, materials, samplers, LOD tables, textures, lights)
// takes its memory from the allocator the viewer was made with, and the viewer's reset (the last step of
// DestroyModelViewer) gives all of it back. The viewer here has no device: the arrays are filled with a few records each.
TEST_CASE("TheViewersModelArraysUseTheViewersAllocator")
{
	constexpr u64 ARRAY_COUNT = 7; // draws, materials, samplers, LOD ranges, LOD errors, textures, lights
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "viewer",
		.m_GuardSize = 16,
	};

	r::ModelViewer viewer(core::TrackingAllocator(tracker));

	// a viewer allocates nothing until a model is set
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 0);

	CHECK(core::SetCount(viewer.m_Draws, DRAW_COUNT));
	CHECK(core::SetCount(viewer.m_Materials, DRAW_COUNT));
	CHECK(core::SetCount(viewer.m_Samplers, DRAW_COUNT));
	CHECK(core::SetCount(viewer.m_LodRanges, DRAW_COUNT));
	CHECK(core::SetCount(viewer.m_LodErrors, DRAW_COUNT));
	CHECK(core::SetCount(viewer.m_ModelTextures, DRAW_COUNT));
	CHECK(core::SetCount(viewer.m_ModelLights, DRAW_COUNT));

	const core::AllocationStats filled = core::GetAllocationStats(tracker);
	CHECK(filled.m_AllocationCount == ARRAY_COUNT);

	// SetCount asks for exactly the count of records, so the bytes in use are the records' own
	const u64 recordBytes = sizeof(r::ViewerDraw) + sizeof(r::ViewerMaterial) + sizeof(r::SamplerHandle) +
		sizeof(r::ViewerLODRange) + sizeof(f32) + sizeof(r::TextureHandle) + sizeof(r::LightHandle);

	const u64 expectedBytes = DRAW_COUNT * recordBytes;

	CHECK(filled.m_LiveBytes == expectedBytes);

	// the reset DestroyModelViewer ends with: it keeps the allocator and frees the arrays
	viewer = r::ModelViewer(viewer.m_Allocator);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	CHECK(core::SetCount(viewer.m_Draws, DRAW_COUNT));
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == ARRAY_COUNT + 1);
}

// A viewer that was destroyed has no device. Rendering, and a shadow map of another size, need one: they are refused, where
// they used to go through the null pointer.
TEST_CASE("AViewerWithoutADeviceRefusesWhatNeedsOne")
{
	HashedViewer hashed;
	REQUIRE(hashed.m_Viewer.m_Device == nullptr);
	CHECK(!r::ViewerRender(hashed.m_Viewer, {}, nullptr));

	r::ShadowSettings settings = hashed.m_Viewer.m_Shadow;
	settings.m_Resolution = r::MIN_VIEWER_SHADOW_RESOLUTION;
	REQUIRE(settings.m_Resolution != hashed.m_Viewer.m_Shadow.m_Resolution);
	CHECK(!r::ViewerSetShadowSettings(hashed.m_Viewer, settings));
	CHECK(hashed.m_Viewer.m_Shadow.m_Resolution == r::DEFAULT_SHADOW_RESOLUTION);

	// the same size needs no new map, so the other settings are still taken
	settings.m_Resolution = hashed.m_Viewer.m_Shadow.m_Resolution;
	settings.m_PcfRadius = 2;
	CHECK(r::ViewerSetShadowSettings(hashed.m_Viewer, settings));
	CHECK(hashed.m_Viewer.m_Shadow.m_PcfRadius == 2);
}

// An instance of a hand-built model may name a primitive the model lacks: it gets no draw, the others do.
TEST_CASE("AnInstanceThatNamesAMissingPrimitiveGetsNoDraw")
{
	constexpr u32 MISSING_PRIMITIVE = 7;
	constexpr u32 FALLBACK_MATERIAL = 3;
	constexpr u32 SLICE_INDEX_COUNT = 36;
	r::ModelViewer viewer;
	r::ModelAsset model;
	model.m_Primitives.resize(1);
	r::ModelInstance present;
	present.m_Primitive = 0;
	r::ModelInstance missing;
	missing.m_Primitive = MISSING_PRIMITIVE;
	model.m_Instances = { missing, present, missing };
	core::Array<r::ViewerDraw> slices(core::HeapAllocator());
	REQUIRE(core::SetCount(slices, 1));
	slices[0] = {};
	slices[0].m_IndexCount = SLICE_INDEX_COUNT;

	// ViewerSetModel reserves the draws before it builds them
	REQUIRE(core::Reserve(viewer.m_Draws, model.m_Instances.size()));
	r::BuildViewerDraws(viewer, model, slices, FALLBACK_MATERIAL);

	REQUIRE(viewer.m_Draws.m_Count == 1);
	CHECK(viewer.m_Draws[0].m_IndexCount == SLICE_INDEX_COUNT);
	CHECK(viewer.m_Draws[0].m_Material == FALLBACK_MATERIAL);
}

// The records are reserved from the viewer's own allocator before the model is built. Each array is refused in turn: the
// call reports it every time, so no failed reservation is lost behind a later one.
TEST_CASE("ReserveModelRecordsReportsTheViewersAllocatorRefusingForEveryArray")
{
	const r::ModelAsset model = MakeTwoTriangleModel();

	// with nothing refused the room is there, still no record; the allocations it takes are the ones refused below
	RefuseOneAllocation countingState{ .m_RefusedCall = NO_REFUSED_CALL };
	const core::Allocator countingAllocator{ .m_Context = &countingState, .m_Functions = &REFUSE_ONE_ALLOCATION_FUNCTIONS };
	r::ModelViewer viewer{ countingAllocator };
	const u32 callsBeforeReserve = countingState.m_CallCount;
	REQUIRE(r::ReserveModelRecords(viewer, model));
	const u32 reserveCallCount = countingState.m_CallCount - callsBeforeReserve;
	CHECK(reserveCallCount >= 7); // textures, samplers, materials, draws, LOD ranges, LOD errors, lights
	CHECK(viewer.m_ModelTextures.m_Capacity >= model.m_Images.size());
	CHECK(viewer.m_Samplers.m_Capacity >= model.m_Samplers.size() + 1); // the default sampler
	CHECK(viewer.m_Materials.m_Capacity >= model.m_Materials.size() + 1); // the default material
	CHECK(viewer.m_Draws.m_Capacity >= model.m_Instances.size());
	CHECK(viewer.m_LodRanges.m_Capacity >= 1);
	CHECK(viewer.m_LodErrors.m_Capacity >= 1);
	CHECK(viewer.m_ModelLights.m_Capacity >= model.m_Lights.size());
	CHECK(viewer.m_Draws.m_Count == 0);
	CHECK(viewer.m_Samplers.m_Count == 0);

	for (u32 call = 0; call < reserveCallCount; ++call)
	{
		RefuseOneAllocation state{ .m_RefusedCall = callsBeforeReserve + call };
		const core::Allocator allocator{ .m_Context = &state, .m_Functions = &REFUSE_ONE_ALLOCATION_FUNCTIONS };
		r::ModelViewer refusing{ allocator };
		CHECK(!r::ReserveModelRecords(refusing, model));
	}
}

// The index list is reserved up front from the allocator of `indices`: when that refuses, nothing is appended and no
// slice or LOD range is written. With room, the slices point at each primitive's indices and the LOD range follows its
// full mesh.
TEST_CASE("BuildModelIndicesReportsAnAllocatorRefusingAndKeepsEveryCount")
{
	constexpr u64 INDEX_TOTAL = 3 + 3 + 3; // primitive 0: mesh and one level, primitive 1: mesh
	constexpr u32 SECOND_PRIMITIVE_BASE_VERTEX = 3;
	const r::ModelAsset model = MakeTwoTriangleModel();

	r::ModelViewer viewer;
	REQUIRE(r::ReserveModelRecords(viewer, model));
	core::Array<u32> baseVertices(core::HeapAllocator());
	REQUIRE(core::Push(baseVertices, 0u));
	REQUIRE(core::Push(baseVertices, SECOND_PRIMITIVE_BASE_VERTEX));
	core::Array<r::ViewerDraw> slices(core::HeapAllocator());
	REQUIRE(core::SetCount(slices, model.m_Primitives.size()));
	size_t largestVertexCount = 0;

	alignas(16) u8 memory[4] = {};
	core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
	core::Array<u32> refused(core::ArenaAllocator(arena));
	CHECK(!r::BuildModelIndices(viewer, model, baseVertices, refused, slices, largestVertexCount));
	CHECK(refused.m_Count == 0);
	CHECK(viewer.m_LodRanges.m_Count == 0);
	CHECK(viewer.m_LodErrors.m_Count == 0);
	CHECK(slices[0].m_IndexCount == 0);
	CHECK(slices[1].m_IndexCount == 0);

	core::Array<u32> indices(core::HeapAllocator());
	REQUIRE(r::BuildModelIndices(viewer, model, baseVertices, indices, slices, largestVertexCount));
	CHECK(indices.m_Count == INDEX_TOTAL);
	CHECK(largestVertexCount == TRIANGLE_INDEX_COUNT);
	CHECK(slices[0].m_FirstIndex == 0);
	CHECK(slices[0].m_IndexCount == TRIANGLE_INDEX_COUNT);
	CHECK(slices[0].m_LodCount == 1);
	CHECK(slices[1].m_BaseVertex == static_cast<i32>(SECOND_PRIMITIVE_BASE_VERTEX));
	CHECK(slices[1].m_FirstIndex == 2 * TRIANGLE_INDEX_COUNT); // after the first mesh and its level
	CHECK(slices[1].m_FirstLod == 1);
	CHECK(slices[1].m_LodCount == 0);
	REQUIRE(viewer.m_LodRanges.m_Count == 1);
	CHECK(viewer.m_LodRanges[0].m_FirstIndex == TRIANGLE_INDEX_COUNT); // right after the first primitive's full mesh
	CHECK(viewer.m_LodRanges[0].m_IndexCount == TRIANGLE_INDEX_COUNT);
	CHECK(viewer.m_LodErrors[0] == LOD_ERROR);
}

// Removing a light takes its handle out of the viewer's list of the model's own lights, and only that handle, in order.
TEST_CASE("RemovingALightDropsItsHandleFromTheModelLightsAndKeepsTheOthersInOrder")
{
	HashedViewer hashed;
	const r::LightHandle sun = hashed.m_Lights[0];
	const r::LightHandle lamp = hashed.m_Lights[1];
	const r::LightRecord spotLight = r::MakePointLight
	(
		{
			.x = 2.0f,
			.y = 0.0f,
			.z = 0.0f,
		},
		LAMP_CANDELA
	);

	const r::LightHandle spot = r::ViewerAddLight(hashed.m_Viewer, spotLight);
	REQUIRE(core::Push(hashed.m_Viewer.m_ModelLights, sun));
	REQUIRE(core::Push(hashed.m_Viewer.m_ModelLights, lamp));
	REQUIRE(core::Push(hashed.m_Viewer.m_ModelLights, spot));

	CHECK(r::ViewerRemoveLight(hashed.m_Viewer, lamp));
	REQUIRE(hashed.m_Viewer.m_ModelLights.m_Count == 2);
	const bool isSunFirst = hashed.m_Viewer.m_ModelLights[0] == sun;
	const bool isSpotSecond = hashed.m_Viewer.m_ModelLights[1] == spot;
	CHECK(isSunFirst);
	CHECK(isSpotSecond);

	// a handle that is no longer in the list changes nothing
	CHECK(!r::ViewerRemoveLight(hashed.m_Viewer, lamp));
	CHECK(hashed.m_Viewer.m_ModelLights.m_Count == 2);
}
