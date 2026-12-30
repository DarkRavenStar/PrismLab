// Source/Render/ModelViewerPostPasses.cpp
// The passes of the model viewer after the opaque scene: the scene behind glass, the blurred scene atlas and the
// transmission pass, bloom, and the composite with its readback.

#include <algorithm>
#include <cstdio>

#include "SceneColorAtlas.h"

#include "Core/Assert.h"
#include "Render/ModelViewerParts.h"

namespace
{
	// Edge of bloom level `level` (0 = half the picture) for a picture edge of `edge`.
	u32 BloomLevelExtent(u32 edge, u32 level)
	{
		return std::max(1u, edge >> (level + 1));
	}

	constexpr u32 SCENE_ATLAS_FIRST_LEVEL_SLOT = 2;

	// A fullscreen draw of a pass that blurs and packs the opaque scene: pipeline, constants (the first texture's texel size
	// in m_Texel) and its textures, all with the post sampler.
	void RecordSceneCopy
	(
		render::ViewerFrame& frame,
		render::GraphicsPipelineHandle pipeline,
		render::ViewerPostConstants constants,
		u32 sourceWidth,
		u32 sourceHeight,
		const render::TextureHandle (&textures)[render::SCENE_ATLAS_SAMPLER_COUNT],
		u32 textureCount
	)
	{
		constants.m_Texel[0] = 1.0f / static_cast<f32>(sourceWidth);
		constants.m_Texel[1] = 1.0f / static_cast<f32>(sourceHeight);
		render::SamplerHandle samplers[render::SCENE_ATLAS_SAMPLER_COUNT];

		for (render::SamplerHandle& sampler : samplers)
		{
			sampler = frame.m_Viewer.m_PostSampler;
		}

		render::BindGraphicsPipeline(frame.m_Device, pipeline);
		PushFragmentConstants(frame.m_Device, frame.m_Cost, 0, &constants, sizeof constants);
		BindFragmentTextures(frame.m_Device, 0, textures, samplers, textureCount);
		Draw(frame.m_Device, 3, 1, 0, 0);
		++frame.m_Cost.m_PostPasses;
		++frame.m_Cost.m_TrianglesSubmitted;
	}

	// Declares a scene chain level: it samples the level before and creates its own texture.
	void DeclareSceneDown(render::ViewerFrame& frame, render::FrameGraphPassBuilder& builder, u32 level)
	{
		CORE_ASSERT(level >= 1 && level < render::SCENE_COLOR_MAX_LEVELS);
		const render::ModelViewer& viewer = frame.m_Viewer;
		SampleTexture(builder, level == 1 ? frame.m_SceneBehindGlass : frame.m_SceneLevels[level - 1]);
		std::snprintf(frame.m_SceneNames[level], sizeof frame.m_SceneNames[level], "ViewerSceneLevel%u", level);

		frame.m_SceneLevels[level] = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = frame.m_SceneNames[level],
				.m_Width = render::SceneColorLevelExtent(viewer.m_Width, level),
				.m_Height = render::SceneColorLevelExtent(viewer.m_Height, level),
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, frame.m_SceneLevels[level], {});
	}

	// Records a scene chain level: a 13-tap downsample of the level before.
	void RecordSceneDown(render::ViewerFrame& frame, const render::FrameGraphPassContext& context, u32 level)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		render::TextureHandle textures[render::SCENE_ATLAS_SAMPLER_COUNT] = {};
		textures[0] =
			render::ResolveGraphTexture(context, level == 1 ? frame.m_SceneBehindGlass : frame.m_SceneLevels[level - 1]);

		RecordSceneCopy
		(
			frame,
			viewer.m_SceneDownPipeline,
			render::ViewerPostConstants{},
			render::SceneColorLevelExtent(viewer.m_Width, level - 1),
			render::SceneColorLevelExtent(viewer.m_Height, level - 1),
			textures,
			1
		);
	}

	// Declares the atlas pass: it samples the scene and every chain level and creates the atlas texture.
	void DeclareSceneAtlas(render::ViewerFrame& frame, render::FrameGraphPassBuilder& builder)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		SampleTexture(builder, frame.m_SceneBehindGlass);

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			SampleTexture(builder, frame.m_SceneLevels[level]);
		}

		frame.m_SceneAtlas = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = "ViewerSceneAtlas",
				.m_Width = render::SceneColorAtlasWidth(viewer.m_Width),
				.m_Height = viewer.m_Height,
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, frame.m_SceneAtlas, {});
	}

	// Records the atlas pass: the scene and its chain levels packed into one texture.
	void RecordSceneAtlas(render::ViewerFrame& frame, const render::FrameGraphPassContext& context)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		// A slot of a level this picture has no use for reads the scene again: every slot must hold a texture.
		const render::TextureHandle scene = render::ResolveGraphTexture(context, frame.m_SceneBehindGlass);
		render::TextureHandle textures[render::SCENE_ATLAS_SAMPLER_COUNT];

		for (u32 slot = 0; slot < render::SCENE_ATLAS_SAMPLER_COUNT; ++slot)
		{
			textures[slot] = scene;
		}

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			textures[SCENE_ATLAS_FIRST_LEVEL_SLOT + level - 1] =
				render::ResolveGraphTexture(context, frame.m_SceneLevels[level]);
		}

		render::ViewerPostConstants constants = {};
		constants.m_Threshold[0] = static_cast<f32>(viewer.m_Width);
		constants.m_Threshold[1] = static_cast<f32>(viewer.m_Height);
		constants.m_Threshold[2] = static_cast<f32>(frame.m_SceneLevelCount);
		RecordSceneCopy
		(
			frame,
			viewer.m_SceneAtlasPipeline,
			constants,
			viewer.m_Width,
			viewer.m_Height,
			textures,
			render::SCENE_ATLAS_SAMPLER_COUNT
		);
	}

	// Records the copy of the opaque scene: the atlas pass with no level but the scene itself.
	void RecordSceneBehindGlass(render::ViewerFrame& frame, const render::FrameGraphPassContext& context)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		render::TextureHandle textures[render::SCENE_ATLAS_SAMPLER_COUNT];

		for (render::TextureHandle& texture : textures)
		{
			texture = render::ResolveGraphTexture(context, frame.m_HdrColor);
		}

		render::ViewerPostConstants constants = {};
		constants.m_Threshold[0] = static_cast<f32>(viewer.m_Width);
		constants.m_Threshold[1] = static_cast<f32>(viewer.m_Height);
		constants.m_Threshold[2] = 1.0f;
		RecordSceneCopy
		(
			frame,
			viewer.m_SceneAtlasPipeline,
			constants,
			viewer.m_Width,
			viewer.m_Height,
			textures,
			render::SCENE_ATLAS_SAMPLER_COUNT
		);
	}

	// The pass that fills frame.m_GlassDepth.
	void AddGlassDepthPass(render::ViewerFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"GlassDepth",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				frame.m_GlassDepth = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "ViewerGlassDepth",
						.m_Width = frame.m_Viewer.m_Width,
						.m_Height = frame.m_Viewer.m_Height,
						.m_Format = render::ChooseSceneDepthFormat(frame.m_Device.m_Capabilities),
					}
				);

				render::FrameGraphAttachmentDesc cleared = { .m_HasClear = true };
				cleared.m_ClearValue.m_Value[0] = 1.0f;
				render::WriteDepthAttachment(builder, frame.m_GlassDepth, cleared);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				// what remains is the nearest glass of every pixel
				RecordCameraPass(frame, frame.m_DrawLists.m_TransmissionBatches, render::DrawPass::GLASS_DEPTH);
			}
		);
	}

	// Glass hides a blended surface behind it from the transparent pass, so what it refracts must hold that surface: a copy of the
	// opaque scene, then the blended surfaces, tested against the opaque depth and, per pixel, kept only behind the nearest
	// glass (the depth of a pass of its own). A surface in front of the glass is drawn over it later, so it must not be here.
	void AddSceneBehindGlassPasses(render::ViewerFrame& frame)
	{
		AddGlassDepthPass(frame);
		AddPass
		(
			frame.m_Graph,
			"SceneBehindGlass",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				const render::ModelViewer& viewer = frame.m_Viewer;
				SampleTexture(builder, frame.m_HdrColor);
				frame.m_SceneBehindGlass = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "ViewerSceneBehindGlass",
						.m_Width = viewer.m_Width,
						.m_Height = viewer.m_Height,
						.m_Format = viewer.m_HdrFormat,
					}
				);

				WriteColorAttachment(builder, frame.m_SceneBehindGlass, {});
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordSceneBehindGlass(frame, context);
			}
		);

		AddPass
		(
			frame.m_Graph,
			"BlendedBehindGlass",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				SampleTexture(builder, frame.m_GlassDepth);
				const render::FrameGraphAttachmentDesc kept = { .m_KeepsContents = true };
				WriteColorAttachment(builder, frame.m_SceneBehindGlass, kept);
				render::WriteDepthAttachment(builder, frame.m_ViewerDepth, kept);
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordCameraPass
				(
					frame,
					frame.m_DrawLists.m_BlendBatchesBehindGlass,
					render::DrawPass::BLEND_BEHIND_GLASS,
					render::ResolveGraphTexture(context, frame.m_GlassDepth)
				);
			}
		);
	}

	// Fullscreen draw of one post pass: its pipeline, constants (the first texture's texel size in m_Texel) and 1 or 2 textures.
	void RecordPost
	(
		render::ViewerFrame& frame,
		render::GraphicsPipelineHandle pipeline,
		render::ViewerPostConstants constants,
		u32 firstWidth,
		u32 firstHeight,
		render::TextureHandle first,
		render::TextureHandle second
	)
	{
		constants.m_Texel[0] = 1.0f / static_cast<f32>(firstWidth);
		constants.m_Texel[1] = 1.0f / static_cast<f32>(firstHeight);
		const render::TextureHandle textures[2] = { first, second };
		const render::SamplerHandle samplers[2] =
		{
			frame.m_Viewer.m_PostSampler,
			frame.m_Viewer.m_PostSampler,
		};

		render::BindGraphicsPipeline(frame.m_Device, pipeline);
		PushFragmentConstants(frame.m_Device, frame.m_Cost, 0, &constants, sizeof constants);
		BindFragmentTextures(frame.m_Device, 0, textures, samplers, core::IsNullHandle(second) ? 1 : 2);

		Draw(frame.m_Device, 3, 1, 0, 0);
		++frame.m_Cost.m_PostPasses;
		++frame.m_Cost.m_TrianglesSubmitted;
	}

	// Creates the texture of a bloom level (down or up chain) and makes it the pass's colour attachment.
	void DeclareBloomLevel(render::ViewerFrame& frame, render::FrameGraphPassBuilder& builder, u32 level, bool isUp)
	{
		CORE_ASSERT(level < render::VIEWER_MAX_BLOOM_LEVELS);
		const render::ModelViewer& viewer = frame.m_Viewer;
		char* name = frame.m_BloomNames[isUp ? 1 : 0][level];
		std::snprintf(name, sizeof frame.m_BloomNames[0][0], isUp ? "ViewerBloomUp%u" : "ViewerBloomDown%u", level);

		render::FrameGraphTexture& texture = isUp ? frame.m_BloomUp[level] : frame.m_BloomDown[level];
		texture = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = name,
				.m_Width = BloomLevelExtent(viewer.m_Width, level),
				.m_Height = BloomLevelExtent(viewer.m_Height, level),
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, texture, {});
	}

	// Records a bloom down level: the bright pass of the scene for level 0, else a downsample of the level before.
	void RecordBloomDown(render::ViewerFrame& frame, const render::FrameGraphPassContext& context, u32 level)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		RecordPost
		(
			frame,
			level == 0 ? viewer.m_BloomBrightPipeline : viewer.m_BloomDownPipeline,
			frame.m_PostConstants,
			level == 0 ? viewer.m_Width : BloomLevelExtent(viewer.m_Width, level - 1),
			level == 0 ? viewer.m_Height : BloomLevelExtent(viewer.m_Height, level - 1),
			render::ResolveGraphTexture(context, level == 0 ? frame.m_HdrColor : frame.m_BloomDown[level - 1]),
			render::TextureHandle{}
		);
	}

	// Records a bloom up level: the coarser up level added to the down level of the same size.
	void RecordBloomUp(render::ViewerFrame& frame, const render::FrameGraphPassContext& context, u32 level)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		RecordPost
		(
			frame,
			viewer.m_BloomUpPipeline,
			frame.m_PostConstants,
			BloomLevelExtent(viewer.m_Width, level + 1),
			BloomLevelExtent(viewer.m_Height, level + 1),
			render::ResolveGraphTexture(context, frame.m_BloomUp[level + 1]),
			render::ResolveGraphTexture(context, frame.m_BloomDown[level])
		);
	}
} // namespace

namespace render
{
	// The passes that blur the scene behind the glass and pack it into the atlas, then the transmission pass: same colour and
	// depth attachments, loaded; the surfaces refract the atlas.
	void AddTransmissionPasses(ViewerFrame& frame)
	{
		CORE_ASSERT(frame.m_SceneLevelCount <= render::SCENE_COLOR_MAX_LEVELS);
		frame.m_SceneBehindGlass = frame.m_HdrColor;

		const bool hasBlendedBehindGlass = !frame.m_DrawLists.m_BlendBatchesBehindGlass.empty();
		const bool canDrawBehindGlass = render::HasBehindGlassResources(frame.m_Viewer);

		if (hasBlendedBehindGlass && canDrawBehindGlass)
		{
			AddSceneBehindGlassPasses(frame);
		}

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			AddPass
			(
				frame.m_Graph,
				"SceneDown",
				[&frame, level](render::FrameGraphPassBuilder& builder)
				{
					DeclareSceneDown(frame, builder, level);
				},
				[&frame, level](const render::FrameGraphPassContext& context)
				{
					RecordSceneDown(frame, context, level);
				}
			);
		}

		AddPass
		(
			frame.m_Graph,
			"SceneAtlas",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				DeclareSceneAtlas(frame, builder);
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordSceneAtlas(frame, context);
			}
		);

		// The transmission pass: same colour and depth attachments, loaded; the surfaces refract the atlas.
		AddPass
		(
			frame.m_Graph,
			"Transmission",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				SampleTexture(builder, frame.m_SceneAtlas);
				WriteColorAttachment(builder, frame.m_HdrColor, { .m_KeepsContents = true });
				render::WriteDepthAttachment(builder, frame.m_ViewerDepth, { .m_KeepsContents = true });
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordCameraPass
				(
					frame,
					frame.m_DrawLists.m_TransmissionBatches,
					DrawPass::TRANSMISSION,
					render::ResolveGraphTexture(context, frame.m_SceneAtlas)
				);
			}
		);
	}

	// The constants of the post passes: exposure and the bloom settings (the bloom level count is what the picture can hold).
	void FillPostConstants(ViewerFrame& frame, const render::ViewerCamera& view)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		const render::ViewerBloomSettings& bloom = viewer.m_Bloom;
		frame.m_BloomLevels = bloom.m_IsEnabled && bloom.m_Intensity > 0.0f
			? render::ViewerBloomLevelCount(viewer.m_Width, viewer.m_Height, bloom.m_LevelCount)
			: 0;
		ViewerPostConstants& postConstants = frame.m_PostConstants;
		postConstants.m_ExposureBloom[0] = view.m_Exposure;
		postConstants.m_ExposureBloom[1] = frame.m_BloomLevels != 0 ? bloom.m_Intensity : 0.0f;
		postConstants.m_ExposureBloom[2] = bloom.m_Scatter;
		postConstants.m_Threshold[0] = bloom.m_Threshold;
		postConstants.m_Threshold[1] = bloom.m_Knee;
	}

	// Bloom levels (each half the size of the one before, the first half the picture): the down chain, then the up chain.
	void AddBloomPasses(ViewerFrame& frame)
	{
		const u32 bloomLevels = frame.m_BloomLevels;
		CORE_ASSERT(bloomLevels <= render::VIEWER_MAX_BLOOM_LEVELS);

		for (u32 level = 0; level < bloomLevels; ++level)
		{
			AddPass
			(
				frame.m_Graph,
				level == 0 ? "BloomBright" : "BloomDown",
				[&frame, level](render::FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, level == 0 ? frame.m_HdrColor : frame.m_BloomDown[level - 1]);

					DeclareBloomLevel(frame, builder, level, false);
				},
				[&frame, level](const render::FrameGraphPassContext& context)
				{
					RecordBloomDown(frame, context, level);
				}
			);
		}

		if (bloomLevels != 0)
		{
			frame.m_BloomUp[bloomLevels - 1] = frame.m_BloomDown[bloomLevels - 1];
		}

		for (u32 step = 1; step < bloomLevels; ++step)
		{
			// from the second coarsest level up to the first
			const u32 level = bloomLevels - 1 - step;
			AddPass
			(
				frame.m_Graph,
				"BloomUp",
				[&frame, level](render::FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, frame.m_BloomUp[level + 1]);
					SampleTexture(builder, frame.m_BloomDown[level]);
					DeclareBloomLevel(frame, builder, level, true);
				},
				[&frame, level](const render::FrameGraphPassContext& context)
				{
					RecordBloomUp(frame, context, level);
				}
			);
		}
	}

	// The composite adds the bloom to the scene, applies exposure and the tone curve and writes the RGBA8 picture; with pixels
	// requested, a readback pass follows.
	void AddCompositePasses(ViewerFrame& frame, bool isReadbackWanted)
	{
		AddPass
		(
			frame.m_Graph,
			"Composite",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, frame.m_HdrColor);

				if (frame.m_BloomLevels != 0)
				{
					SampleTexture(builder, frame.m_BloomUp[0]);
				}

				WriteColorAttachment(builder, frame.m_Target, {});
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				const render::TextureHandle scene = render::ResolveGraphTexture(context, frame.m_HdrColor);
				RecordPost
				(
					frame,
					frame.m_Viewer.m_CompositePipeline,
					frame.m_PostConstants,
					frame.m_Viewer.m_Width,
					frame.m_Viewer.m_Height,
					scene,
					frame.m_BloomLevels != 0
						? render::ResolveGraphTexture(context, frame.m_BloomUp[0])
						: scene
				);
			}
		);

		if (isReadbackWanted)
		{
			AddPass
			(
				frame.m_Graph,
				"Readback",
				[&frame](render::FrameGraphPassBuilder& builder)
				{
					ReadbackTexture(builder, frame.m_Target);
				},
				[](const render::FrameGraphPassContext&)
				{
				}
			);
		}
	}
} // namespace render
