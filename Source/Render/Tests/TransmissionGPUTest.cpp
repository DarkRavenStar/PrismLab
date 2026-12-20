// Source/Render/Tests/TransmissionGPUTest.cpp
// KHR_materials_transmission and KHR_materials_volume in the model viewer, per backend: a glass sphere in front of a backdrop
// of
// a red and a blue half shows the backdrop through itself, which an opaque sphere of the same colour does not;
// - transmission: the pixels left and right of the sphere's centre take the red and the blue of the backdrop, the opaque sphere
//     shows no such split;
//   - refraction: a thick sphere bends the rays, so the right side of it shows the red half where a thin one shows the blue;
//   - volume attenuation: a sphere that absorbs green and blue shows a darker, redder backdrop than one that does not;
//   - roughness: a frosted sphere blurs the border between the halves (a blurred level of the opaque scene);
//   - the viewer's built-in transmission scene renders and differs from the same scene without transmission;
//   - a resize in between (a second size, then back) draws the same pictures, with no validation message.
// prismlab_render_transmission_gpu_tests [--backend direct3d12|sdlgpu-vulkan|vulkan] [--save DIR]     exit 0 = pass, 1 = fail,
// 77 = skipped

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/IBL.h"
#include "Render/ModelViewer.h"

#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	constexpr u32 TEST_WORKER_COUNT = 2;
	constexpr u32 PICTURE_SIZE = 128; // texels per side: five levels of the scene chain
	constexpr u32 OTHER_PICTURE_WIDTH = 160; // the resize check's second size
	constexpr u32 OTHER_PICTURE_HEIGHT = 96;
	constexpr f32 WALL_DEPTH = -3.0f; // the backdrop, behind the sphere
	constexpr f32 WALL_HALF_SIZE = 3.0f; // each half is this wide, twice as tall
	constexpr f32 SPHERE_RADIUS = 0.5f; // MakeMesh(SPHERE) has a diameter of 1
	// ViewerCamera::m_DistanceScale: the sphere fills about a third of the picture
	constexpr f32 ZOOM = 0.45f;
	// share of the pixels: the five glass objects cover a few percent of the picture
	constexpr f64 MIN_SCENE_DIFFERENCE = 0.01;
	// channel levels of difference that count as "this colour dominates"
	constexpr int SEPARATION_MARGIN = 15;
	// --save DIR: every picture the test renders is written there as a PNG (for looking at a failure)
	std::string g_SaveDirectory;
	u32 g_SavedCount = 0;
	u32 g_FailureCount = 0;
	bool g_HasSkippedSection = false;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	// What a sphere of the probe scene is made of.
	struct Glass
	{
		f32 m_Transmission = 1.0f;
		f32 m_Thickness = 0.0f;
		f32 m_Roughness = 0.0f;
		f32 m_AttenuationDistance = render::NO_ATTENUATION_DISTANCE;
		f32 m_AttenuationColor[3] = { 1.0f, 1.0f, 1.0f };
	};

	core::Affine MakeBox(core::Vec3 position, core::Vec3 size)
	{
		core::Affine affine;
		affine.m_Values[0] = size.x;
		affine.m_Values[3] = position.x;
		affine.m_Values[5] = size.y;
		affine.m_Values[7] = position.y;
		affine.m_Values[10] = size.z;
		affine.m_Values[11] = position.z;

		return affine;
	}

	// A wall made of a red half (left) and a blue half (right), and a white sphere of `glass` in front of it, centred on the
	// wall's
	// border: left of the sphere's centre the backdrop is red, right of it blue.
	render::ModelAsset MakeProbeModel(const Glass& glass)
	{
		render::ModelAsset model;
		model.m_Name = "transmission probe";
		model.m_Primitives.push_back(
		{
			.m_Mesh = render::MakeMesh(render::MeshShape::CUBE),
			.m_Material = render::NO_MODEL_INDEX,
		});

		model.m_Primitives.push_back(
		{
			.m_Mesh = render::MakeMesh(render::MeshShape::SPHERE, 3),
			.m_Material = render::NO_MODEL_INDEX,
		});

		const f32 wallColors[2][3] =
		{
			{ 0.9f, 0.1f, 0.1f },
			{ 0.1f, 0.1f, 0.9f },
		};

		for (u32 half = 0; half < 2; ++half)
		{
			render::ModelMaterial wall;
			wall.m_Name = "wall";

			for (u32 c = 0; c < 3; ++c)
			{
				wall.m_BaseColor[c] = wallColors[half][c];
			}

			wall.m_Metallic = 0.0f;
			wall.m_Roughness = 0.9f;
			model.m_Materials.push_back(wall);
			const f32 x = (half == 0 ? -0.5f : 0.5f) * WALL_HALF_SIZE;
			model.m_Instances.push_back(
			{
				.m_Primitive = 0,
				.m_Material = half,
				.m_WorldFromLocal = MakeBox
				(
					{
						.x = x,
						.y = 0.0f,
						.z = WALL_DEPTH,
					},
					{
						.x = WALL_HALF_SIZE,
						.y = WALL_HALF_SIZE * 1.5f,
						.z = 0.1f,
					}
				),
			});
		}

		render::ModelMaterial sphere;
		sphere.m_Name = "sphere";
		sphere.m_Metallic = 0.0f;
		sphere.m_Roughness = glass.m_Roughness;
		sphere.m_TransmissionFactor = glass.m_Transmission;
		sphere.m_ThicknessFactor = glass.m_Thickness;
		sphere.m_AttenuationDistance = glass.m_AttenuationDistance;

		for (u32 c = 0; c < 3; ++c)
		{
			sphere.m_AttenuationColor[c] = glass.m_AttenuationColor[c];
		}

		model.m_Materials.push_back(sphere);
		model.m_Instances.push_back(
		{
			.m_Primitive = 1,
			.m_Material = 2,
			.m_WorldFromLocal = core::MakeAffine
			(
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				0.0f,
				1.0f
			),
		});

		render::ComputeModelBounds(model);

		return model;
	}

	void SavePicture(const std::vector<u8>& pixels, u32 width, u32 height)
	{
		if (!g_SaveDirectory.empty())
		{
			render::gputest::SavePNG
			(
				g_SaveDirectory + "/transmission_" + std::to_string(g_SavedCount++) + ".png",
				pixels,
				width,
				height
			);
		}
	}

	struct Probe
	{
		f32 m_CenterX = 0.0f; // of the sphere in the picture, texels
		f32 m_CenterY = 0.0f;
		f32 m_Radius = 0.0f;
	};

	// Where the sphere of the probe scene is in a picture of the camera below: the viewer orbits the centre of the model's
	// bounding
	// sphere at the distance that fits it (the same arithmetic as ViewerRender), straight along -z, so the sphere at the origin
	// sits at the camera's depth and a little off the centre, by the bounding sphere's own offset. A clear glass sphere hardly
	// shows
	// against what it refracts, so its disc cannot be found from the picture.
	Probe LocateSphere(const render::ModelViewer& viewer, const render::ViewerCamera& camera)
	{
		const f32 radius = std::fmax(viewer.m_BoundingSphere.m_Radius, 1e-3f);
		const f32 distance =
			radius / std::sin(camera.m_FieldOfView * 0.5f) * render::VIEWER_FIT_MARGIN * camera.m_DistanceScale;
		const core::Vec3 center = viewer.m_BoundingSphere.m_Center;
		const f32 depth = center.z + distance; // from the eye to the sphere's centre at the origin
		const f32 pixelsPerUnit = 0.5f * static_cast<f32>(viewer.m_Height) / (depth * std::tan(camera.m_FieldOfView * 0.5f));

		Probe probe;
		probe.m_CenterX = 0.5f * static_cast<f32>(viewer.m_Width) - center.x * pixelsPerUnit;
		probe.m_CenterY = 0.5f * static_cast<f32>(viewer.m_Height) + center.y * pixelsPerUnit;
		probe.m_Radius = SPHERE_RADIUS * pixelsPerUnit;

		return probe;
	}

	struct RGB
	{
		int m_R = 0;
		int m_G = 0;
		int m_B = 0;
	};

	// The colour of the picture at the sphere's centre row, `fraction` of the radius right (positive) or left (negative) of its
	// centre.
	RGB PixelAt(const std::vector<u8>& pixels, u32 width, const Probe& probe, f32 fraction)
	{
		const u32 x = static_cast<u32>(std::lround(probe.m_CenterX + fraction * probe.m_Radius - 0.5f));

		const u32 y = static_cast<u32>(std::lround(probe.m_CenterY - 0.5f));
		const size_t i = (static_cast<size_t>(y) * width + x) * 4;

		// A probe that lands outside the picture (the viewer's fit changed) is a clear failure, not an out-of-range read.
		const bool isInside = i + 2 < pixels.size();
		Check(isInside, "the probed pixel lies inside the picture");

		if (!isInside)
		{
			return {};
		}

		return
		{
			.m_R = pixels[i],
			.m_G = pixels[i + 1],
			.m_B = pixels[i + 2],
		};
	}

	// Positive: redder than blue, negative: bluer. Glass also reflects the sky, which lifts all channels alike.
	int RedMinusBlue(const RGB& color)
	{
		return color.m_R - color.m_B;
	}

	bool IsRedder(const RGB& color)
	{
		return RedMinusBlue(color) > SEPARATION_MARGIN;
	}

	bool IsBluer(const RGB& color)
	{
		return RedMinusBlue(color) < -SEPARATION_MARGIN;
	}

	void ReportMissingShaderBlobs()
	{
		if constexpr (ARE_SHADER_BLOBS_REQUIRED)
		{
			Check(false, "shader blobs of this build");
		}
		else
		{
			std::printf("  skipped: shader blobs not built here (they need DXC)\n");
			g_HasSkippedSection = true;
		}
	}

	render::BakedIBL MakeSmallEnvironment()
	{
		render::EnvironmentCube cube;
		render::RenderSkyToCube({}, 64, cube);
		render::BakedIBL ibl;
		render::BuildIBL
		(
			cube,
			{
				.m_SpecularSize = 32,
				.m_SpecularMipCount = 4,
				.m_SpecularSampleCount = 32,
				.m_LutSize = 32,
				.m_BrdfLutSampleCount = 32,
			},
			ibl
		);

		return ibl;
	}

	struct Pictures
	{
		std::vector<u8> m_Picture; // named after what it holds; there is no picture without the glass any more
		Probe m_Sphere;
	};

	bool RenderPictures(render::ModelViewer& viewer, const Glass& glass, jobs::JobSystem& jobSystem, Pictures& pictures)
	{
		render::ViewerCamera camera;
		// straight at the wall: its border is the vertical line through the sphere's centre
		camera.m_Yaw = 0.0f;
		camera.m_Pitch = 0.0f;
		camera.m_DistanceScale = ZOOM;
		const size_t bytes = size_t{ viewer.m_Width } * viewer.m_Height * 4;

		if (!render::ViewerSetModel(viewer, MakeProbeModel(glass), &jobSystem) ||
			!render::ViewerRender(viewer, camera, &pictures.m_Picture) ||
			pictures.m_Picture.size() != bytes)
		{
			return false;
		}

		SavePicture(pictures.m_Picture, viewer.m_Width, viewer.m_Height);
		pictures.m_Sphere = LocateSphere(viewer, camera);
		std::printf
		(
			"  sphere at (%.1f, %.1f) radius %.1f texels\n",
			pictures.m_Sphere.m_CenterX,
			pictures.m_Sphere.m_CenterY,
			pictures.m_Sphere.m_Radius
		);

		return true;
	}

	void CheckTransmission(render::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Transmission and volume\n");
		render::ModelViewer viewer;

		if (!render::CreateModelViewer(viewer, device, PICTURE_SIZE, PICTURE_SIZE, shaderDirectory))
		{
			ReportMissingShaderBlobs();

			return;
		}

		viewer.m_IsTextureCompressionEnabled = false;
		render::ShadowSettings shadow;
		shadow.m_IsEnabled = false;
		const render::BakedIBL ibl = MakeSmallEnvironment();
		Check(render::ViewerSetEnvironment(viewer, ibl) && render::ViewerSetShadowSettings(viewer, shadow), "viewer prepared");

		render::ViewerClearLights(viewer);

		Glass thin; // transmission 1, no thickness: the backdrop shows through unbent
		Glass opaque;
		opaque.m_Transmission = 0.0f;
		Pictures thinPictures;
		Pictures opaquePictures;
		const bool areRendered =
			RenderPictures(viewer, thin, jobSystem, thinPictures) &&
			RenderPictures(viewer, opaque, jobSystem, opaquePictures);

		Check(areRendered, "the thin glass sphere and the opaque sphere render");

		if (areRendered)
		{
			const RGB thinLeft = PixelAt(thinPictures.m_Picture, PICTURE_SIZE, thinPictures.m_Sphere, -0.5f);

			const RGB thinRight = PixelAt(thinPictures.m_Picture, PICTURE_SIZE, thinPictures.m_Sphere, 0.5f);

			std::printf
			(
				"  thin glass: left (%d %d %d) right (%d %d %d)\n",
				thinLeft.m_R,
				thinLeft.m_G,
				thinLeft.m_B,
				thinRight.m_R,
				thinRight.m_G,
				thinRight.m_B
			);

			Check
			(
				IsRedder(thinLeft) && IsBluer(thinRight),
				"a thin glass sphere shows the red half left and the blue half right"
			);

			const RGB solidLeft = PixelAt(opaquePictures.m_Picture, PICTURE_SIZE, opaquePictures.m_Sphere, -0.5f);

			const RGB solidRight = PixelAt(opaquePictures.m_Picture, PICTURE_SIZE, opaquePictures.m_Sphere, 0.5f);

			std::printf
			(
				"  opaque: left (%d %d %d) right (%d %d %d)\n",
				solidLeft.m_R,
				solidLeft.m_G,
				solidLeft.m_B,
				solidRight.m_R,
				solidRight.m_G,
				solidRight.m_B
			);

			Check(!(IsRedder(solidLeft) && IsBluer(solidRight)), "the opaque sphere does not show the backdrop split");
		}

		// Refraction: thickness bends the rays towards the inside, so the right side of the sphere reads from further left, the
		// red half.
		Glass thick;
		thick.m_Thickness = 4.0f;
		Pictures thickPictures;

		if (RenderPictures(viewer, thick, jobSystem, thickPictures))
		{
			const RGB right = PixelAt(thickPictures.m_Picture, PICTURE_SIZE, thickPictures.m_Sphere, 0.7f);

			const RGB thinRight = PixelAt(thinPictures.m_Picture, PICTURE_SIZE, thinPictures.m_Sphere, 0.7f);

			std::printf
			(
				"  at 0.7 of the radius: thin (%d %d %d) thick (%d %d %d)\n",
				thinRight.m_R,
				thinRight.m_G,
				thinRight.m_B,
				right.m_R,
				right.m_G,
				right.m_B
			);

			Check(IsBluer(thinRight) && IsRedder(right), "a thick sphere bends the ray: the right side reads the red half");
		}
		else
		{
			Check(false, "the thick sphere renders");
		}

		// Volume attenuation: green and blue are absorbed along the ray, the blue half gets dark.
		Glass clear;
		clear.m_Thickness = 1.0f;
		Glass tinted = clear;
		tinted.m_AttenuationDistance = 0.5f;
		tinted.m_AttenuationColor[0] = 1.0f;
		tinted.m_AttenuationColor[1] = 0.1f;
		tinted.m_AttenuationColor[2] = 0.1f;
		Pictures clearPictures;
		Pictures tintedPictures;

		if (RenderPictures(viewer, clear, jobSystem, clearPictures) &&
			RenderPictures(viewer, tinted, jobSystem, tintedPictures))
		{
			const RGB plain = PixelAt(clearPictures.m_Picture, PICTURE_SIZE, clearPictures.m_Sphere, 0.3f);

			const RGB absorbed = PixelAt(tintedPictures.m_Picture, PICTURE_SIZE, tintedPictures.m_Sphere, 0.3f);

			std::printf
			(
				"  at 0.3 right: clear (%d %d %d) tinted (%d %d %d)\n",
				plain.m_R,
				plain.m_G,
				plain.m_B,
				absorbed.m_R,
				absorbed.m_G,
				absorbed.m_B
			);

			Check(absorbed.m_B * 10 < plain.m_B * 7, "a volume that absorbs blue darkens the blue backdrop");
		}
		else
		{
			Check(false, "the clear and the tinted sphere render");
		}

		// Roughness: a blurred level of the opaque scene, so the border between the halves loses contrast.
		Glass frosted = thin;
		frosted.m_Roughness = 1.0f;
		Pictures frostedPictures;

		if (RenderPictures(viewer, frosted, jobSystem, frostedPictures))
		{
			const RGB sharp = PixelAt(thinPictures.m_Picture, PICTURE_SIZE, thinPictures.m_Sphere, 0.1f);

			const RGB blurred = PixelAt(frostedPictures.m_Picture, PICTURE_SIZE, frostedPictures.m_Sphere, 0.1f);

			std::printf
			(
				"  next to the border: sharp (%d %d %d) frosted (%d %d %d)\n",
				sharp.m_R,
				sharp.m_G,
				sharp.m_B,
				blurred.m_R,
				blurred.m_G,
				blurred.m_B
			);

			Check
			(
				std::abs(blurred.m_B - blurred.m_R) * 10 < std::abs(sharp.m_B - sharp.m_R) * 7,
				"a rough sphere blurs the border of the backdrop"
			);
		}
		else
		{
			Check(false, "the frosted sphere renders");
		}

		Check(render::gputest::HasNoValidationMessages(device), "no validation messages from the transmission pass");

		render::DestroyModelViewer(viewer);
	}

	// The built-in transmission scene against the same scene with transmission off, and after a resize and back.
	void CheckSceneAndResize(render::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Transmission scene and resize\n");
		render::ModelViewer viewer;

		if (!render::CreateModelViewer(viewer, device, PICTURE_SIZE, PICTURE_SIZE, shaderDirectory))
		{
			ReportMissingShaderBlobs();

			return;
		}

		viewer.m_IsTextureCompressionEnabled = false;
		const render::BakedIBL ibl = MakeSmallEnvironment();
		Check(render::ViewerSetEnvironment(viewer, ibl), "environment set");
		std::vector<u8> glass;
		std::vector<u8> glassAgain;
		std::vector<u8> solid;
		const render::ModelAsset scene = render::MakeTransmissionModel();
		render::ModelAsset solidScene = scene;

		for (render::ModelMaterial& material : solidScene.m_Materials)
		{
			material.m_TransmissionFactor = 0.0f;
		}

		const size_t bytes = size_t{ PICTURE_SIZE } * PICTURE_SIZE * 4;
		Check
		(
			render::ViewerSetModel(viewer, scene, &jobSystem) && render::ViewerRender(viewer, {}, &glass) &&
				glass.size() == bytes,
			"the transmission scene renders"
		);

		Check
		(
			render::ViewerSetModel(viewer, solidScene, &jobSystem) && render::ViewerRender(viewer, {}, &solid) &&
				solid.size() == bytes,
			"the same scene without transmission renders"
		);

		SavePicture(glass, PICTURE_SIZE, PICTURE_SIZE);
		SavePicture(solid, PICTURE_SIZE, PICTURE_SIZE);
		const render::gputest::PictureDifference difference = render::gputest::ComparePictures(glass, solid, 2);
		std::printf("  glass against solid: %.1f%% of the pixels differ\n", difference.m_BadFraction * 100.0);

		Check(difference.m_BadFraction > MIN_SCENE_DIFFERENCE, "transmission changes the picture");

		// A resize reallocates every picture-sized transient of the passes (the scene chain and the atlas).
		std::vector<u8> otherSize;
		Check
		(
			render::ViewerSetModel(viewer, scene, &jobSystem) &&
				render::ResizeModelViewer(viewer, OTHER_PICTURE_WIDTH, OTHER_PICTURE_HEIGHT) &&
				render::ViewerRender(viewer, {}, &otherSize) &&
				otherSize.size() == size_t{ OTHER_PICTURE_WIDTH } * OTHER_PICTURE_HEIGHT * 4,
			"renders after a resize to a non-square picture"
		);

		Check
		(
			render::ResizeModelViewer(viewer, PICTURE_SIZE, PICTURE_SIZE) && render::ViewerRender(viewer, {}, &glassAgain) &&
				glassAgain.size() == bytes,
			"renders after the resize back"
		);

		Check(glassAgain == glass, "the picture after the resize back is the picture before it");
		Check(render::gputest::HasNoValidationMessages(device), "no validation messages from the transmission scene");

		render::DestroyModelViewer(viewer);
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--save") == 0 && i + 1 < argc)
		{
			g_SaveDirectory = argv[++i];
		}
		else
		{
			render::gputest::ParseCommonOption(argc, argv, i, options);
		}
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("Transmission on %s\n", render::GetBackendName(device));
	char shaderDirectory[512];
	render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		CheckTransmission(device, shaderDirectory, jobSystem);
		CheckSceneAndResize(device, shaderDirectory, jobSystem);
	}

	render::DestroyDevice(device);
	const int exitCode = render::gputest::FinishTest(g_FailureCount);

	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");

		return EXIT_SKIPPED;
	}

	return exitCode;
}
