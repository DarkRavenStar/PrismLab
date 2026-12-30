// Source/Render/Tests/SurfaceRulesGPUTest.cpp
// Rules of the glTF specification that show only in a picture, on flat quads in front of the camera, per backend.
//
// Rules:
//   - transmission: of two glass layers in one primitive the near one is seen, whatever the order of the triangles.
//     A blended surface behind glass is seen through it, and one in front of glass is drawn once.
//   - facing: a triangle is lit by the normal it was given, and by the opposite one only where its back is seen.
//     That holds also when that normal leans away from the camera and when the node mirrors.
//   - energy: a surface that reflects everything has no diffuse light left, so it is as bright as a white mirror.
//   - limits: these look like the ordinary case: a normal map without usable texture coordinates, a very small model,
//     a highlight above the range of the colour target and a tall picture.
//
// PrismLabRenderSurfaceRulesGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped

#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <span>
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
	constexpr u32 PICTURE_SIZE = 64; // texels per side
	constexpr u32 ENVIRONMENT_SIZE = 16; // texels per side of a cube face: the environment is one colour
	constexpr f32 NEAR_DEPTH = 0.1f; // of the glass layers, towards the camera
	constexpr int SAME_COLOR_LEVELS = 6; // channel levels two pictures of one brightness may differ
	constexpr int LIT_LEVEL = 60; // a lit white quad is brighter than this, an unlit one is black
	constexpr f32 LIGHT_LUX = 3.0f;
	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	struct RGB
	{
		int m_R = 0;
		int m_G = 0;
		int m_B = 0;
	};

	// Adds a quad of side 1 in the plane z = `depth`. `isFrontToCamera` winds it counter-clockwise as seen from +z.
	// All of it has one texture coordinate.
	void AddQuad(render::MeshGeometry& mesh, f32 depth, core::Vec3 normal, f32 u, bool isFrontToCamera)
	{
		const u32 first = static_cast<u32>(mesh.m_Vertices.size());
		const f32 corners[4][2] =
		{
			{ -0.5f, -0.5f },
			{ 0.5f, -0.5f },
			{ 0.5f, 0.5f },
			{ -0.5f, 0.5f },
		};

		for (const f32(&corner)[2] : corners)
		{
			render::Vertex vertex;
			vertex.m_Position[0] = corner[0];
			vertex.m_Position[1] = corner[1];
			vertex.m_Position[2] = depth;
			vertex.m_Normal[0] = normal.x;
			vertex.m_Normal[1] = normal.y;
			vertex.m_Normal[2] = normal.z;
			vertex.m_Uv[0] = u;
			vertex.m_Uv[1] = 0.5f;
			mesh.m_Vertices.push_back(vertex);
		}

		const u32 front[6] = { 0, 1, 2, 0, 2, 3 };
		const u32 back[6] = { 0, 2, 1, 0, 3, 2 };

		for (const u32 index : isFrontToCamera ? front : back)
		{
			mesh.m_Indices.push_back(first + index);
		}
	}

	// A model of one primitive with one material, once.
	render::ModelAsset MakeModel(const render::MeshGeometry& mesh, const render::ModelMaterial& material, bool isMirrored)
	{
		render::ModelAsset model;
		model.m_Name = "surface rules";
		model.m_Materials.push_back(material);
		model.m_Primitives.push_back({ .m_Mesh = mesh, .m_Material = 0 });
		render::ComputeBoundingSphere(model.m_Primitives[0].m_Mesh);
		core::Affine worldFromLocal;
		worldFromLocal.m_Values[0] = isMirrored ? -1.0f : 1.0f;
		worldFromLocal.m_Values[5] = 1.0f;
		worldFromLocal.m_Values[10] = 1.0f;
		model.m_Instances.push_back
		(
			{
				.m_Primitive = 0,
				.m_WorldFromLocal = worldFromLocal,
				.m_IsMirrored = isMirrored,
			}
		);

		render::ComputeModelBounds(model);

		return model;
	}

	// The same light from every direction.
	render::BakedIBL MakeUniformEnvironment(f32 radiance)
	{
		render::EnvironmentCube cube;
		cube.m_Size = ENVIRONMENT_SIZE;
		cube.m_Rgba.assign(size_t{ 6 } * ENVIRONMENT_SIZE * ENVIRONMENT_SIZE * 4, radiance);
		render::BakedIBL ibl;
		render::BuildIBL
		(
			cube,
			{
				.m_SpecularSize = ENVIRONMENT_SIZE,
				.m_SpecularMipCount = 3,
				.m_SpecularSampleCount = 32,
				.m_LutSize = 32,
				.m_BrdfLutSampleCount = 128,
			},
			ibl
		);

		return ibl;
	}

	// The pixel in the middle of the model's picture, seen from +z.
	RGB RenderCenter(render::ModelViewer& viewer, const render::ModelAsset& model, jobs::JobSystem& jobSystem)
	{
		render::ViewerCamera camera;
		camera.m_Yaw = 0.0f;
		camera.m_Pitch = 0.0f;
		camera.m_DistanceScale = 0.5f;
		std::vector<u8> pixels;
		const bool isModelSet = render::ViewerSetModel(viewer, model, &jobSystem);
		const bool isRendered = isModelSet && render::ViewerRender(viewer, camera, &pixels);
		const size_t bytes = size_t{ PICTURE_SIZE } * PICTURE_SIZE * 4;

		if (!isRendered || pixels.size() != bytes)
		{
			Check(false, "the picture renders");

			return {};
		}

		const size_t center = (size_t{ PICTURE_SIZE / 2 } * PICTURE_SIZE + PICTURE_SIZE / 2) * 4;

		return
		{
			.m_R = pixels[center],
			.m_G = pixels[center + 1],
			.m_B = pixels[center + 2],
		};
	}

	render::ModelMaterial WhiteMaterial(f32 metallic, f32 roughness)
	{
		render::ModelMaterial material;
		material.m_Name = "white";
		material.m_Metallic = metallic;
		material.m_Roughness = roughness;

		return material;
	}

	// Red glass in front of green glass, in one primitive: red light passes the front layer whatever the triangle order.
	void CheckGlassLayers(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("Two layers of glass in one primitive\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.5f)), "environment set");
		render::ModelMaterial glass = WhiteMaterial(0.0f, 0.0f);
		glass.m_TransmissionFactor = 1.0f;
		glass.m_BaseColorTexture.m_Image = 0;
		glass.m_BaseColorTexture.m_Sampler = 0;

		for (const bool isNearFirst : { true, false })
		{
			const core::Vec3 towardsCamera =
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = 1.0f,
			};

			render::MeshGeometry mesh;
			AddQuad(mesh, isNearFirst ? NEAR_DEPTH : 0.0f, towardsCamera, isNearFirst ? 0.25f : 0.75f, true);
			AddQuad(mesh, isNearFirst ? 0.0f : NEAR_DEPTH, towardsCamera, isNearFirst ? 0.75f : 0.25f, true);
			render::ModelAsset model = MakeModel(mesh, glass, false);
			model.m_Images.push_back
			(
				{
					.m_Width = 2,
					.m_Height = 1,
					.m_IsSrgb = true,
					.m_Rgba = { 255, 0, 0, 255, 0, 255, 0, 255 },
				}
			);

			model.m_Samplers.push_back
			(
				{
					.m_MagFilter = render::SamplerFilter::NEAREST,
					.m_MinFilter = render::SamplerFilter::NEAREST,
					.m_UsesMips = false,
				}
			);

			const RGB color = RenderCenter(viewer, model, jobSystem);
			std::printf("  near layer %s: (%d %d %d)\n", isNearFirst ? "first" : "last", color.m_R, color.m_G, color.m_B);
			Check(color.m_R > color.m_G + LIT_LEVEL, isNearFirst ? "red when it is drawn first" : "red when it is drawn last");
		}
	}

	// One more quad of clear glass in the model, as a primitive of its own.
	void AddGlassQuad(render::ModelAsset& model, const render::ModelMaterial& glass, f32 depth, bool isFrontToCamera)
	{
		const core::Vec3 normal =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = isFrontToCamera ? 1.0f : -1.0f,
		};

		render::MeshGeometry quad;
		AddQuad(quad, depth, normal, 0.5f, isFrontToCamera);
		render::ComputeBoundingSphere(quad);
		render::ModelInstance instance = model.m_Instances[0];
		instance.m_Primitive = static_cast<u32>(model.m_Primitives.size());
		model.m_Primitives.push_back({ .m_Mesh = quad, .m_Material = static_cast<u32>(model.m_Materials.size()) });
		model.m_Materials.push_back(glass);
		model.m_Instances.push_back(instance);
		render::ComputeModelBounds(model);
	}

	// Quads towards the camera at each of `redDepths`, in one half transparent red primitive, and one of clear glass at
	// `glassDepth` when `hasGlass`.
	render::ModelAsset MakeRedAndGlass(std::span<const f32> redDepths, bool hasGlass, f32 glassDepth)
	{
		const core::Vec3 towardsCamera =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
		};

		render::ModelMaterial red = WhiteMaterial(0.0f, 1.0f);
		red.m_AlphaMode = render::AlphaMode::BLEND;
		red.m_BaseColor[1] = 0.0f;
		red.m_BaseColor[2] = 0.0f;
		red.m_BaseColor[3] = 0.5f;
		render::MeshGeometry redQuads;

		for (const f32 depth : redDepths)
		{
			AddQuad(redQuads, depth, towardsCamera, 0.5f, true);
		}

		render::ModelAsset model = MakeModel(redQuads, red, false);

		if (hasGlass)
		{
			render::ModelMaterial glass = WhiteMaterial(0.0f, 0.0f);
			glass.m_TransmissionFactor = 1.0f;
			AddGlassQuad(model, glass, glassDepth, true);
		}

		return model;
	}

	// Clear glass in front of a half transparent red surface: the glass shows it, not only the background.
	void CheckBlendedSurfaceBehindGlass(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("A blended surface behind glass\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.5f)), "environment set");
		const f32 behind[] = { 0.0f };
		RenderCenter(viewer, MakeRedAndGlass(behind, false, NEAR_DEPTH), jobSystem);
		Check(core::IsNullHandle(viewer.m_BehindGlassPipeline), "glass alone and blending alone make no extra pipeline");
		const RGB color = RenderCenter(viewer, MakeRedAndGlass(behind, true, NEAR_DEPTH), jobSystem);
		Check(!core::IsNullHandle(viewer.m_BehindGlassPipeline), "both together make it");
		std::printf("  through the glass: (%d %d %d)\n", color.m_R, color.m_G, color.m_B);
		Check(color.m_R > color.m_G + LIT_LEVEL / 2, "the red surface is seen through the glass");
	}

	// Clear glass in even light looks like the background, so half transparent red surfaces look the same with the glass and
	// without it, as long as each of them is drawn once: over the glass or in what the glass shows, never in both.
	void CheckBlendedSurfaceIsDrawnOnce(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("A blended surface around glass is drawn once\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.5f)), "environment set");
		const f32 inFront[] = { NEAR_DEPTH };
		const f32 bothSides[] = { -NEAR_DEPTH, NEAR_DEPTH };

		for (const bool isOnBothSides : { false, true })
		{
			const std::span<const f32> depths = isOnBothSides ? std::span<const f32>(bothSides) : std::span<const f32>(inFront);
			const RGB alone = RenderCenter(viewer, MakeRedAndGlass(depths, false, 0.0f), jobSystem);
			const RGB withGlass = RenderCenter(viewer, MakeRedAndGlass(depths, true, 0.0f), jobSystem);
			std::printf
			(
				"  %s: without glass (%d %d %d), with glass (%d %d %d)\n",
				isOnBothSides ? "on both sides" : "in front",
				alone.m_R,
				alone.m_G,
				alone.m_B,
				withGlass.m_R,
				withGlass.m_G,
				withGlass.m_B
			);

			Check
			(
				std::abs(withGlass.m_G - alone.m_G) <= SAME_COLOR_LEVELS,
				isOnBothSides ? "one surface on each side of the glass" : "one surface in front of the glass"
			);
		}
	}

	// Glass that is not seen (the back of a single-sided pane, a pane its alpha test cuts away) hides nothing: a red surface
	// between it and the glass that is seen lies in front of the glass, so it is drawn once.
	void CheckUnseenGlassHidesNothing(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("A blended surface behind glass that is not seen\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.5f)), "environment set");
		const f32 inFront[] = { NEAR_DEPTH };
		const RGB alone = RenderCenter(viewer, MakeRedAndGlass(inFront, false, 0.0f), jobSystem);

		for (const bool isCutAway : { false, true })
		{
			render::ModelMaterial unseen = WhiteMaterial(0.0f, 0.0f);
			unseen.m_TransmissionFactor = 1.0f;

			if (isCutAway)
			{
				unseen.m_AlphaMode = render::AlphaMode::MASK;
				unseen.m_BaseColor[3] = 0.0f;
			}

			render::ModelAsset model = MakeRedAndGlass(inFront, true, 0.0f);
			AddGlassQuad(model, unseen, 2.0f * NEAR_DEPTH, isCutAway);
			const RGB color = RenderCenter(viewer, model, jobSystem);
			std::printf
			(
				"  %s: without glass (%d %d %d), with glass (%d %d %d)\n",
				isCutAway ? "cut away" : "back side",
				alone.m_R,
				alone.m_G,
				alone.m_B,
				color.m_R,
				color.m_G,
				color.m_B
			);

			Check
			(
				std::abs(color.m_G - alone.m_G) <= SAME_COLOR_LEVELS,
				isCutAway ? "a pane the alpha test cuts away" : "the back of a single-sided pane"
			);
		}
	}

	// A white quad under a light from above, in a dark room. Its normal points up and leans a little towards the camera or
	// away from it; both ways the seen side is the one that points up, so it is lit.
	void CheckFacing(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("The normal of the seen side\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.0f)), "environment set");
		const core::Vec3 down =
		{
			.x = 0.0f,
			.y = -1.0f,
			.z = 0.0f,
		};

		render::ViewerAddLight(viewer, render::MakeDirectionalLight(down, LIGHT_LUX, false));

		for (u32 i = 0; i < 16; ++i)
		{
			const bool isFrontSeen = (i & 1) != 0;
			const bool isMirrored = (i & 2) != 0;
			const bool isLeaningAway = (i & 4) != 0;
			const bool isDoubleSided = (i & 8) != 0;

			if (!isFrontSeen && !isDoubleSided)
			{
				continue; // culled
			}

			const f32 lean = isLeaningAway ? -0.17f : 0.17f;
			const f32 side = isFrontSeen ? 1.0f : -1.0f; // a back is lit by the opposite of the normal it was given
			const core::Vec3 normal =
			{
				.x = 0.0f,
				.y = 0.985f * side,
				.z = lean * side,
			};

			render::ModelMaterial material = WhiteMaterial(0.0f, 1.0f);
			material.m_IsDoubleSided = isDoubleSided;
			render::MeshGeometry mesh;
			// The mirror turns the winding as the camera sees it, but glTF then takes the other winding as the front.
			AddQuad(mesh, 0.0f, normal, 0.5f, isFrontSeen);
			const RGB color = RenderCenter(viewer, MakeModel(mesh, material, isMirrored), jobSystem);
			char what[160];
			std::snprintf
			(
				what,
				sizeof what,
				"%s, %s, normal leaning %s, %s: lit (%d %d %d)",
				isFrontSeen ? "front" : "back",
				isMirrored ? "mirrored" : "not mirrored",
				isLeaningAway ? "away from the camera" : "to the camera",
				isDoubleSided ? "double-sided" : "single-sided",
				color.m_R,
				color.m_G,
				color.m_B
			);

			Check(color.m_G > LIT_LEVEL, what);
		}

		render::ViewerClearLights(viewer);
	}

	// A white dielectric whose specular colour makes it reflect everything, beside a white mirror, both in even light.
	void CheckReflectedLightIsNotDiffused(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("Light the surface reflects is not diffused\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.25f)), "environment set");
		const core::Vec3 towardsCamera =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
		};

		render::MeshGeometry mesh;
		AddQuad(mesh, 0.0f, towardsCamera, 0.5f, true);
		const RGB mirror = RenderCenter(viewer, MakeModel(mesh, WhiteMaterial(1.0f, 0.2f), false), jobSystem);
		render::ModelMaterial reflective = WhiteMaterial(0.0f, 0.2f);

		for (f32& channel : reflective.m_SpecularColor)
		{
			channel = 25.0f; // times the 0.04 of glass: all of the light
		}

		const RGB dielectric = RenderCenter(viewer, MakeModel(mesh, reflective, false), jobSystem);
		std::printf("  white mirror %d, dielectric that reflects everything %d\n", mirror.m_G, dielectric.m_G);
		Check(std::abs(dielectric.m_G - mirror.m_G) <= SAME_COLOR_LEVELS, "both are equally bright");
	}

	constexpr core::Vec3 TOWARDS_CAMERA =
	{
		.x = 0.0f,
		.y = 0.0f,
		.z = 1.0f,
	};

	constexpr core::Vec3 AWAY_FROM_CAMERA =
	{
		.x = 0.0f,
		.y = 0.0f,
		.z = -1.0f,
	};

	// One quad towards the camera, its node scaled by `scale`.
	render::ModelAsset MakeScaledQuad(const render::ModelMaterial& material, f32 scale)
	{
		render::MeshGeometry mesh;
		AddQuad(mesh, 0.0f, TOWARDS_CAMERA, 0.5f, true);
		render::ModelAsset model = MakeModel(mesh, material, false);

		for (const u32 diagonal : { 0u, 5u, 10u })
		{
			model.m_Instances[0].m_WorldFromLocal.m_Values[diagonal] = scale;
		}

		render::ComputeModelBounds(model);

		return model;
	}

	// The normal map is one texel: `x`, `y`, `z` as stored.
	void AddNormalMap(render::ModelAsset& model, u8 x, u8 y, u8 z)
	{
		model.m_Materials[0].m_NormalTexture.m_Image = 0;
		model.m_Images.push_back
		(
			{
				.m_Width = 1,
				.m_Height = 1,
				.m_IsSrgb = false,
				.m_Rgba = { x, y, z, 255 },
			}
		);
	}

	// All corners of the quad have one texture coordinate, so there is no direction in which it grows and no tangent. The
	// surface keeps its own normal then.
	void CheckNormalMapWithoutTangents(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("A normal map on a surface with one texture coordinate\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.0f)), "environment set");
		render::ViewerAddLight(viewer, render::MakeDirectionalLight(AWAY_FROM_CAMERA, LIGHT_LUX, false));
		render::ModelAsset model = MakeScaledQuad(WhiteMaterial(0.0f, 1.0f), 1.0f);
		const RGB plain = RenderCenter(viewer, model, jobSystem);
		AddNormalMap(model, 128, 128, 255);
		const RGB mapped = RenderCenter(viewer, model, jobSystem);
		std::printf("  without the map %d, with a flat map %d\n", plain.m_G, mapped.m_G);
		Check(plain.m_G > LIT_LEVEL, "lit without the map");
		Check(std::abs(mapped.m_G - plain.m_G) <= SAME_COLOR_LEVELS, "a flat map changes nothing");
		render::ViewerClearLights(viewer);
	}

	// The map leans the normal towards the tangent, +x, where the light comes from. The size of the node must not matter.
	void CheckTangentsOfAScaledNode(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("The tangents of a scaled node\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.0f)), "environment set");
		const core::Vec3 fromTheRight =
		{
			.x = -1.0f,
			.y = 0.0f,
			.z = 0.0f,
		};

		render::ViewerAddLight(viewer, render::MakeDirectionalLight(fromTheRight, LIGHT_LUX, false));

		for (const f32 scale : { 1.0f, 0.1f, 20.0f })
		{
			render::ModelAsset model = MakeScaledQuad(WhiteMaterial(0.0f, 1.0f), scale);
			AddNormalMap(model, 218, 128, 218);

			for (u32 corner = 0; corner < 4; ++corner)
			{
				const f32 tangent[render::MODEL_TANGENT_FLOATS] = { 1.0f, 0.0f, 0.0f, 1.0f };
				std::vector<f32>& tangents = model.m_Primitives[0].m_Tangents;
				tangents.insert(tangents.end(), std::begin(tangent), std::end(tangent));
			}

			const RGB color = RenderCenter(viewer, model, jobSystem);
			char what[64];
			std::snprintf(what, sizeof what, "node scale %g: lit (%d)", static_cast<f64>(scale), color.m_G);
			Check(color.m_G > LIT_LEVEL, what);
		}

		render::ViewerClearLights(viewer);
	}

	// The panel gives lights in units of the model's radius: a spot light two radii away lights every size the same.
	void CheckLightOnASmallModel(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("A spot light on a small model\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.0f)), "environment set");
		int litLevel = 0;

		for (const f32 scale : { 1.0f, 0.004f })
		{
			const render::ModelAsset model = MakeScaledQuad(WhiteMaterial(0.0f, 1.0f), scale);
			const f32 radius = model.m_BoundingSphere.m_Radius;
			const core::Vec3 position =
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = radius * 2.0f,
			};

			const f32 candela = LIGHT_LUX * 4.0f * radius * radius; // LIGHT_LUX at two radii
			render::ViewerAddLight(viewer, render::MakeSpotLight(position, AWAY_FROM_CAMERA, candela, 0.2f, 0.4f));
			const RGB color = RenderCenter(viewer, model, jobSystem);
			std::printf("  radius %g m: %d\n", static_cast<f64>(radius), color.m_G);
			litLevel = scale == 1.0f ? color.m_G : litLevel;
			Check(color.m_G > LIT_LEVEL, "lit");
			Check(std::abs(color.m_G - litLevel) <= SAME_COLOR_LEVELS, "as bright as the large one");
			render::ViewerClearLights(viewer);
		}
	}

	// A smooth mirror shows a strong light brighter than a half float holds: white, not black.
	void CheckVeryBrightHighlight(render::ModelViewer& viewer, jobs::JobSystem& jobSystem)
	{
		std::printf("A highlight above the range of the colour target\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.0f)), "environment set");
		render::ViewerAddLight(viewer, render::MakeDirectionalLight(AWAY_FROM_CAMERA, 100000.0f, false));
		const RGB color = RenderCenter(viewer, MakeScaledQuad(WhiteMaterial(1.0f, 0.1f), 1.0f), jobSystem);
		std::printf("  the middle of the highlight: (%d %d %d)\n", color.m_R, color.m_G, color.m_B);
		Check(color.m_G > 255 - SAME_COLOR_LEVELS, "it is white");
		render::ViewerClearLights(viewer);
	}

	// The green level at a point of the middle row, `x` from 0 (left edge) to 1, in a picture that fits the model.
	int RenderMiddleRow(render::ModelViewer& viewer, const render::ModelAsset& model, jobs::JobSystem& jobSystem, f32 x)
	{
		render::ViewerCamera camera;
		camera.m_Yaw = 0.0f;
		camera.m_Pitch = 0.0f;
		std::vector<u8> pixels;
		const bool isModelSet = render::ViewerSetModel(viewer, model, &jobSystem);
		const bool isRendered = isModelSet && render::ViewerRender(viewer, camera, &pixels);
		const size_t width = viewer.m_Width;
		const size_t height = viewer.m_Height;

		if (!isRendered || pixels.size() != width * height * 4)
		{
			Check(false, "the picture renders");

			return 0;
		}

		const size_t column = static_cast<size_t>(x * static_cast<f32>(width - 1));

		return pixels[(height / 2 * width + column) * 4 + 1];
	}

	// The whole model is in the picture and fills it, whatever its size and the shape of the picture.
	void CheckModelFitsThePicture
	(
		render::ModelViewer& viewer,
		render::Device& device,
		const char* shaderDirectory,
		jobs::JobSystem& jobSystem
	)
	{
		std::printf("The model fits the picture\n");
		Check(render::ViewerSetEnvironment(viewer, MakeUniformEnvironment(0.0f)), "environment set");
		render::ViewerAddLight(viewer, render::MakeDirectionalLight(AWAY_FROM_CAMERA, LIGHT_LUX, false));

		for (const f32 scale : { 1.0f, 0.0001f })
		{
			const render::ModelAsset model = MakeScaledQuad(WhiteMaterial(0.0f, 1.0f), scale);
			std::printf("  square picture, a quad %g m wide\n", static_cast<f64>(scale));
			Check(RenderMiddleRow(viewer, model, jobSystem, 0.0f) < LIT_LEVEL, "the left edge shows the background");
			Check(RenderMiddleRow(viewer, model, jobSystem, 0.3f) > LIT_LEVEL, "the quad reaches near it");
		}

		render::ViewerClearLights(viewer);
		render::ModelViewer tall;

		if (!render::CreateModelViewer(tall, device, PICTURE_SIZE, PICTURE_SIZE * 3, shaderDirectory))
		{
			Check(false, "a tall picture");

			return;
		}

		Check(render::ViewerSetEnvironment(tall, MakeUniformEnvironment(0.0f)), "environment set");
		render::ViewerClearLights(tall);
		render::ViewerAddLight(tall, render::MakeDirectionalLight(AWAY_FROM_CAMERA, LIGHT_LUX, false));
		const render::ModelAsset model = MakeScaledQuad(WhiteMaterial(0.0f, 1.0f), 1.0f);
		std::printf("  a picture three times as high as wide\n");
		Check(RenderMiddleRow(tall, model, jobSystem, 0.0f) < LIT_LEVEL, "the left edge shows the background");
		Check(RenderMiddleRow(tall, model, jobSystem, 0.3f) > LIT_LEVEL, "the quad reaches near it");
		render::DestroyModelViewer(tall);
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("Surface rules on %s\n", render::GetBackendName(device));
	char shaderDirectory[512];
	render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	bool isSkipped = false;
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		render::ModelViewer viewer;

		if (render::CreateModelViewer(viewer, device, PICTURE_SIZE, PICTURE_SIZE, shaderDirectory))
		{
			viewer.m_IsTextureCompressionEnabled = false;
			render::ShadowSettings shadow;
			shadow.m_IsEnabled = false;
			Check(render::ViewerSetShadowSettings(viewer, shadow), "shadows off");
			render::ViewerClearLights(viewer);
			CheckGlassLayers(viewer, jobSystem);
			CheckBlendedSurfaceBehindGlass(viewer, jobSystem);
			CheckBlendedSurfaceIsDrawnOnce(viewer, jobSystem);
			CheckUnseenGlassHidesNothing(viewer, jobSystem);
			CheckFacing(viewer, jobSystem);
			CheckReflectedLightIsNotDiffused(viewer, jobSystem);
			CheckNormalMapWithoutTangents(viewer, jobSystem);
			CheckTangentsOfAScaledNode(viewer, jobSystem);
			CheckLightOnASmallModel(viewer, jobSystem);
			CheckVeryBrightHighlight(viewer, jobSystem);
			CheckModelFitsThePicture(viewer, device, shaderDirectory, jobSystem);
			Check(render::gputest::HasNoValidationMessages(device), "no validation messages");
			render::DestroyModelViewer(viewer);
		}
		else if constexpr (ARE_SHADER_BLOBS_REQUIRED)
		{
			Check(false, "shader blobs of this build");
		}
		else
		{
			std::printf("  skipped: shader blobs not built here (they need DXC)\n");
			isSkipped = true;
		}
	}

	render::DestroyDevice(device);
	const int exitCode = render::gputest::FinishTest(g_FailureCount);

	return exitCode == 0 && isSkipped ? EXIT_SKIPPED : exitCode;
}
