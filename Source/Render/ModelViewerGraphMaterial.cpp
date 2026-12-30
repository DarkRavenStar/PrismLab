// Source/Render/ModelViewerGraphMaterial.cpp
// The viewer's graph material: submits the generated shader, builds its pipelines when the compile is ready, and
// holds its textures.

#include <string>
#include <utility>
#include <vector>

#include "ModelImages.h"
#include "ShaderBlobs.h"
#include "TextureCache.h"

#include "Render/ModelViewerParts.h"

namespace
{
	// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it and ShadePbr from
	// PBRLighting.hlsli; the varyings match VSModel of PBR.hlsl, which is the vertex shader of the graph pipeline too.
	const char* const GRAPH_MATERIAL_WRAPPER_HLSL = R"(
// ---------------------------------------------- model viewer wrapper (Source/Render/ModelViewerGraphMaterial.cpp)
struct GraphVaryings
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    float2 uv1 : TEXCOORD3;
    float4 worldTangent : TEXCOORD4;
    float worldScale : TEXCOORD5; // negative when the instance mirrors
};

#ifndef PRISMLAB_SURFACE_ALPHA
#define PRISMLAB_SURFACE_ALPHA 1.0
#endif

float4 PSGraph(GraphVaryings v, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    // As ShadeModel of PBR.hlsl: the pipeline for both sides takes counter-clockwise fronts for every instance.
    const bool isBackFacing = g_Frame.lightInfo.w > 0.0 && isFrontFace == (v.worldScale < 0.0);
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal) * (isBackFacing ? -1.0 : 1.0);
    mi.position = v.worldPosition;
    mi.view = normalize(g_Frame.cameraPosition.xyz - v.worldPosition);
    const MaterialSurface s = EvaluateMaterial(mi);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 color = ShadePbr(s.base_color, saturate(s.base_metalness), clamp(s.specular_roughness, 0.04, 1.0), f0Dielectric, v.worldPosition, n, mi.view, 1.0, s.emission_color);
    return float4(StorableRadiance(color), PRISMLAB_SURFACE_ALPHA);
}
)";
} // namespace

namespace render
{
	// Destroys every object of a graph-material set (null handles are skipped by the device).
	void DestroyGraphMaterialPipelines(render::Device& device, const render::GraphMaterialPipelines& pipelines)
	{
		DestroyGraphicsPipeline(device, pipelines.m_Pipeline);
		DestroyShader(device, pipelines.m_FragmentShader);
	}

	bool LoadViewerLightingText(ModelViewer& viewer, ShaderFileReader read)
	{
		if (!viewer.m_PBRLightingText.empty())
		{
			return true;
		}

		std::vector<u8> bytes;

		if (!read(viewer.m_ShaderDirectory.c_str(), "PBRLighting.hlsli", bytes))
		{
			return false;
		}

		viewer.m_PBRLightingText.assign(bytes.begin(), bytes.end());

		return true;
	}

	void ViewerSetGraphMaterial
	(
		render::ModelViewer& viewer,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& params,
		const std::vector<material::ParameterPlace>& parameterPlaces,
		render::AlphaMode alphaMode
	)
	{
		if (viewer.m_Device == nullptr)
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "viewer has no render device");

			return;
		}

		if (!TakesGeneratedShaders(*viewer.m_Device))
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "the device takes neither SPIR-V nor DXIL shaders");

			return;
		}

		// every edit of the material graph comes through here: the file is read once per viewer
		if (!LoadViewerLightingText(viewer, ReadShaderBlob))
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "PBRLighting.hlsli not found in the shader directory");

			return;
		}

		const std::string& lighting = viewer.m_PBRLightingText;

		// The frame constants of the viewer take fragment slot 1 here: slot 0 belongs to the generated MaterialParams block.
		viewer.m_GraphSubmitAlphaMode = alphaMode;
		const std::string text = "#define PRISMLAB_PBR_FRAME_REGISTER b1\n#define PRISMLAB_PBR_FRAME_BINDING 1\n" +
			std::string(SurfaceAlphaDefine(alphaMode)) + lighting + MaterialTextureDeclarations() + materialHlsl +
			GRAPH_MATERIAL_WRAPPER_HLSL;
		const MaterialCompilePart part = { .m_EntryPoint = "PSGraph", .m_Profile = "ps_6_0" };
		SubmitMaterialCompile
		(
			viewer.m_GraphCompile,
			service,
			material::ShaderRequester::MODEL_VIEWER,
			key,
			MaterialShaderTarget(*viewer.m_Device),
			text,
			{ &part, 1 },
			params,
			parameterPlaces
		);
	}

	void ViewerUseGraphMaterial(render::ModelViewer& viewer, bool use)
	{
		viewer.m_UsesGraphMaterial = use;
	}

	void ViewerForgetGraphMaterial(render::ModelViewer& viewer)
	{
		viewer.m_GraphCompile = {}; // with the hashes of what was built: the same shader is built again when it comes back

		if (viewer.m_Device == nullptr)
		{
			return;
		}

		// before the set's fragment shader
		DestroyGraphicsPipeline(*viewer.m_Device, viewer.m_GraphPipelineMirrored);
		DestroyGraphicsPipeline(*viewer.m_Device, viewer.m_GraphPipelineDoubleSided);
		DestroyGraphMaterialPipelines(*viewer.m_Device, viewer.m_GraphPipelines);
		viewer.m_GraphPipelineMirrored = {};
		viewer.m_GraphPipelineDoubleSided = {};
		viewer.m_GraphPipelines = {};
	}

	void ViewerClearGraphTexture(render::ModelViewer& viewer, u32 slot)
	{
		if (viewer.m_Device == nullptr || slot >= render::MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return;
		}

		++viewer.m_ContentRevision;
		DestroyTexture(*viewer.m_Device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = render::TextureHandle{};
	}

	bool ViewerSetGraphTexture(render::ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height, bool isSrgb)
	{
		if (rgba == nullptr)
		{
			return false;
		}

		render::ModelImage image =
		{
			.m_Width = width,
			.m_Height = height,
			.m_IsSrgb = isSrgb,
		};

		const size_t byteCount = static_cast<size_t>(width) * height * 4;
		image.m_Rgba.assign(rgba, rgba + byteCount);

		return ViewerSetGraphTexture(viewer, slot, image);
	}

	bool ViewerSetGraphTexture
	(
		render::ModelViewer& viewer,
		u32 slot,
		const render::ModelImage& image,
		jobs::JobSystem* jobs,
		const render::PreparedModelImage* prepared
	)
	{
		const bool hasPixels = !image.m_Rgba.empty();

		if (viewer.m_Device == nullptr || !hasPixels || slot >= render::MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return false;
		}

		render::Device& device = *viewer.m_Device;
		const render::TextureCodecSupport uncompressed{};
		const render::CompressOptions options = { .m_Jobs = jobs };
		const render::TextureRole role = GraphImageRole(image);
		render::PreparedModelImage made;

		if (prepared == nullptr)
		{
			made = PrepareGraphImage(image, options);
			prepared = &made;
		}

		// Without memory for the levels in the background there is none here either: the slot stays as it is.
		if (prepared->m_MipChain.m_Levels.empty())
		{
			return false;
		}

		// The slot keeps its previous texture until the new one is uploaded.
		if (!BeginFrame(device))
		{
			return false;
		}

		const render::TextureHandle texture =
			CreateModelImageTexture(device, image, role, std::string(), uncompressed, options, prepared);

		const bool isEnded = render::EndFrame(device, {}, nullptr);
		const bool isCreated = !core::IsNullHandle(texture);

		if (!isCreated || !isEnded)
		{
			DestroyTexture(device, texture);

			return false;
		}

		++viewer.m_ContentRevision;
		DestroyTexture(device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = texture;

		return true;
	}

	// The blob is already for this device backend, so it goes into both slots; CreateShader picks one.
	static render::ShaderHandle CreateGraphFragmentShader(render::Device& device, const std::vector<u8>& blob)
	{
		return CreateShader
		(
			device,
			{
				.m_DebugName = "PSGraph",
				.m_Stage = render::ShaderStage::FRAGMENT,
				.m_EntryPoint = "PSGraph",
				.m_Spirv = blob.data(),
				.m_SpirvSize = static_cast<u32>(blob.size()),
				.m_Dxil = blob.data(),
				.m_DxilSize = static_cast<u32>(blob.size()),
				.m_UniformBufferCount = 2,
				.m_SamplerCount = render::VIEWER_TEXTURE_SLOT_COUNT,
			}
		);
	}

	MaterialProgramState ViewerPollGraphMaterial(render::ModelViewer& viewer)
	{
		if (!PollMaterialCompile(viewer.m_GraphCompile))
		{
			return viewer.m_GraphCompile.m_State;
		}

		// Something new to build from: now the blob is copied.
		material::ShaderResult result;

		if (!CopyMaterialCompileResults(viewer.m_GraphCompile, { &result, 1 }))
		{
			// changed since the poll: the next one starts over
			return viewer.m_GraphCompile.m_State;
		}

		// a viewer that was destroyed has no device: nothing to build with
		if (viewer.m_Device == nullptr)
		{
			return viewer.m_GraphCompile.m_State;
		}

		render::Device& device = *viewer.m_Device;
		// Built beside the set in use, which stays until every new object exists (SwapGraphMaterialPipelines).
		render::GraphMaterialPipelines candidate;
		candidate.m_BlobHash = result.m_Hash;
		candidate.m_AlphaMode = viewer.m_GraphSubmitAlphaMode;
		candidate.m_FragmentShader = CreateGraphFragmentShader(device, result.m_Blob);

		render::GraphicsPipelineDesc model;
		model.m_DebugName = "pbr graph";
		model.m_ColorFormat = viewer.m_HdrFormat;
		model.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		model.m_VertexShader = viewer.m_ModelVertexShader;
		model.m_FragmentShader = candidate.m_FragmentShader;
		// Depth stays written when blended, as in the transmission pipelines: inside one mesh the far triangles must not paint
		// over the near ones. The model's own blended materials write none.
		model.m_IsBlendEnabled = candidate.m_AlphaMode == AlphaMode::BLEND;
		FillModelVertexLayout(model);
		render::GraphicsPipelineHandle mirrored;
		render::GraphicsPipelineHandle doubleSided;

		if (!core::IsNullHandle(candidate.m_FragmentShader))
		{
			candidate.m_Pipeline = CreateGraphicsPipeline(device, model);
			model.m_IsFrontFaceClockwise = true;
			mirrored = CreateGraphicsPipeline(device, model);
			model.m_IsFrontFaceClockwise = false;
			model.m_IsBackFaceCullingEnabled = false;
			doubleSided = CreateGraphicsPipeline(device, model);
		}

		const bool isMirroredNull = core::IsNullHandle(mirrored);
		const bool isDoubleSidedNull = core::IsNullHandle(doubleSided);

		// These two belong to the set: without them the candidate counts as incomplete and the previous set stays.
		if (isMirroredNull || isDoubleSidedNull)
		{
			DestroyGraphicsPipeline(device, candidate.m_Pipeline);
			candidate.m_Pipeline = {};
		}

		render::GraphMaterialPipelines retired;
		const bool isSwapped = SwapGraphMaterialPipelines(viewer.m_GraphPipelines, candidate, retired);

		if (isSwapped)
		{
			std::swap(viewer.m_GraphPipelineMirrored, mirrored);
			std::swap(viewer.m_GraphPipelineDoubleSided, doubleSided);
		}

		// the replaced ones, or the candidate's
		DestroyGraphicsPipeline(device, mirrored);
		DestroyGraphicsPipeline(device, doubleSided);
		// the replaced set, or the candidate's partial objects
		DestroyGraphMaterialPipelines(device, retired);

		FinishMaterialCompile
		(
			viewer.m_GraphCompile,
			{ &result, 1 },
			isSwapped,
			"pipeline creation failed (the previous material stays)"
		);

		return viewer.m_GraphCompile.m_State;
	}

	MaterialProgramState ViewerWaitGraphMaterial(render::ModelViewer& viewer)
	{
		if (viewer.m_GraphCompile.m_Service != nullptr)
		{
			material::WaitIdle(*viewer.m_GraphCompile.m_Service);
		}

		return ViewerPollGraphMaterial(viewer);
	}
} // namespace render
