// Source/Render/MaterialProgram.cpp
// Compiled materials on the GPU: HLSL wrapper, asynchronous compile through material::ShaderService, pipelines, and the
// surface-dump pass the golden comparison with the CPU interpreter uses.

#include "MaterialProgram.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "Mesh.h"

#include "Core/Log.h"
#include "Material/HLSLBackend.h"
#include "Profile/Profile.h"

namespace
{

	// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it. Both stages of
	// the lit pass and the dump pass live in one text; DXC compiles one entry point at a time and drops what it does not use.
	const char* const MATERIAL_WRAPPER_HLSL = R"(
// ---------------------------------------------------------------- renderer wrapper (Source/Render/MaterialProgram.cpp)
struct InstanceGPU
{
    float4 row0;
    float4 row1;
    float4 row2;
    uint material;
    uint3 pad;
};

struct FrameConstants
{
    row_major float4x4 viewProjection;
    float4 cameraPosition;
    float4 lightDirection;
    float4 lightColor;
    float4 ambientColor;
};

[[vk::binding(0, 0)]] StructuredBuffer<InstanceGPU> g_Instances : register(t0, space0);
// A cbuffer around the struct preserves its matrix layout in both DXC and glslang.
[[vk::binding(0, 1)]] cbuffer FrameBlock : register(b0, space1) { FrameConstants g_Frame; };
[[vk::binding(1, 3)]] cbuffer FragmentBlock : register(b1, space3) { FrameConstants g_FrameFragment; };

struct LitVertexInput
{
    float3 position : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    uint instanceRow : TEXCOORD3;
};

struct LitVaryings
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

LitVaryings VSLit(LitVertexInput input)
{
    const InstanceGPU instance = g_Instances[input.instanceRow];
    const float4 local = float4(input.position, 1.0);
    const float3 world = float3(dot(instance.row0, local), dot(instance.row1, local), dot(instance.row2, local));
	// Rotation and uniform scale only (as Forward.hlsl): the normal uses the matrix's linear part.
    const float3 normal = float3(dot(instance.row0.xyz, input.normal), dot(instance.row1.xyz, input.normal), dot(instance.row2.xyz, input.normal));
    LitVaryings output;
    output.clip = mul(g_Frame.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.uv = input.uv;
    return output;
}

static const float PI = 3.14159265;

// Same lighting as Source/Render/Shaders/ForwardShading.hlsli, fed by the evaluated material surface.
// The GGX, Fresnel and ambient terms repeat ShadeForward there; the difference is F0, taken from the material's IOR
// instead of 0.04. Change both together.
float4 MaterialPS(LitVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal);
    mi.position = v.worldPosition;
	const float3 toCamera = g_FrameFragment.cameraPosition.xyz - v.worldPosition;
    mi.view = toCamera * rsqrt(max(dot(toCamera, toCamera), 1e-8)); // finite when the camera sits on the point
    const MaterialSurface s = EvaluateMaterial(mi);

    const float3 baseColor = s.base_color;
    const float metallic = saturate(s.base_metalness);
    const float roughness = clamp(s.specular_roughness, 0.04, 1.0);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 view = mi.view;
    const float3 l = normalize(-g_FrameFragment.lightDirection.xyz);
	const float3 halfSum = view + l;
    const float3 h = halfSum * rsqrt(max(dot(halfSum, halfSum), 1e-8)); // finite when the view is opposite the light
    const float nl = saturate(dot(n, l));
    const float nv = max(dot(n, view), 1e-4);
    const float nh = saturate(dot(n, h));
    const float vh = saturate(dot(view, h));
    const float a = roughness * roughness;
    const float a2 = a * a;
    const float d = nh * nh * (a2 - 1.0) + 1.0;
    const float distribution = a2 / (PI * d * d);
    const float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    const float visibility = (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k));
    const float3 f0 = lerp(float3(f0Dielectric, f0Dielectric, f0Dielectric), baseColor, metallic);
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    const float3 specular = distribution * visibility * fresnel / max(4.0 * nv * nl, 1e-4);
    const float3 diffuse = (1.0 - fresnel) * (1.0 - metallic) * baseColor / PI;
    float3 color = (diffuse + specular) * g_FrameFragment.lightColor.rgb * nl;
    color += g_FrameFragment.ambientColor.rgb * baseColor * (0.5 + 0.5 * n.y) * (1.0 - 0.5 * metallic);
    color += s.emission_color;
    return float4(pow(saturate(color), 1.0 / 2.2), 1.0);
}

// ---- surface dump: evaluates the material at a fixed point per pixel and writes the raw fields (RGBA32F), 4 modes.
cbuffer DumpConstants : register(b1, space3)
{
    float4 g_Dump;  // x = mode
};

struct DumpVaryings
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

DumpVaryings VSDump(uint id : SV_VertexID)
{
    DumpVaryings output;
    output.uv = float2((id << 1) & 2, id & 2);
    output.position = float4(output.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 DumpPS(DumpVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(float3(v.uv.x - 0.5, v.uv.y - 0.5, 1.0));
    mi.position = float3(v.uv, 0.0);
    mi.view = normalize(float3(0.3, 0.2, 1.0));
    const MaterialSurface s = EvaluateMaterial(mi);
    const int mode = (int)g_Dump.x;
    if (mode == 0)
    {
        return float4(s.base_color, s.base_metalness);
    }
    if (mode == 1)
    {
        return float4(s.specular_roughness, s.specular_ior, s.geometry_opacity, s.emission_color.x);
    }
    if (mode == 2)
    {
        return float4(s.emission_color.y, s.emission_color.z, s.geometry_normal.x, s.geometry_normal.y);
    }
    return float4(s.geometry_normal.z, 0.0, 0.0, 0.0);
}
)";

	// Declared ahead of the generated text so that it can call prism_texture(slot, uv).
	static_assert(render::TEXTURE_SLOT_COUNT == 4, "Update the HLSL texture declarations when the slot count changes");
	const char* const TEXTURE_DECLARATIONS_HLSL =
		R"(// ---- texture slots (Source/Render/MaterialProgram.cpp): set 2, Texture2D + sampler pairs
[[vk::combinedImageSampler]] Texture2D g_Texture0 : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState g_Sampler0 : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D g_Texture1 : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState g_Sampler1 : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D g_Texture2 : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState g_Sampler2 : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D g_Texture3 : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState g_Sampler3 : register(s3, space2);

float4 prism_texture(uint slot, float2 uv)
{
    if (slot == 0) { return g_Texture0.Sample(g_Sampler0, uv); }
    if (slot == 1) { return g_Texture1.Sample(g_Sampler1, uv); }
    if (slot == 2) { return g_Texture2.Sample(g_Sampler2, uv); }
    return g_Texture3.Sample(g_Sampler3, uv);
}

)";

	constexpr u32 PART_LIT_VERTEX = 0;
	constexpr u32 PART_LIT_PIXEL = 1;
	constexpr u32 PART_DUMP_VERTEX = 2;
	constexpr u32 PART_DUMP_PIXEL = 3;
	constexpr u32 PART_COUNT = 4;
	constexpr u32 FLOATS_PER_SLOT = 4;
	constexpr u32 DUMP_CHANNELS = 4;

	constexpr render::MaterialCompilePart PARTS[PART_COUNT] =
	{
		{ .m_EntryPoint = "VSLit", .m_Profile = "vs_6_0" },
		{ .m_EntryPoint = "MaterialPS", .m_Profile = "ps_6_0" },
		{ .m_EntryPoint = "VSDump", .m_Profile = "vs_6_0" },
		{ .m_EntryPoint = "DumpPS", .m_Profile = "ps_6_0" },
	};
	static_assert(PART_COUNT <= render::MAX_MATERIAL_COMPILE_PARTS);

	render::ShaderHandle MakeShader(
		render::Device& device,
		const std::vector<u8>& blob,
		render::ShaderStage stage,
		const char* name,
		const char* entry,
		u32 storage,
		u32 uniforms,
		u32 samplerCount
	)
	{
		// The blob is already for this device's backend (MaterialShaderTarget), so it goes into both slots; CreateShader picks one.
		return CreateShader
		(
			device,
			{ .m_DebugName = name,
			  .m_Stage = stage,
			  .m_EntryPoint = entry,
			  .m_Spirv = blob.data(),
			  .m_SpirvSize = static_cast<u32>(blob.size()),
			  .m_Dxil = blob.data(),
			  .m_DxilSize = static_cast<u32>(blob.size()),
			  .m_StorageBufferCount = storage,
			  .m_UniformBufferCount = uniforms,
			  .m_SamplerCount = samplerCount }
		);
	}

	void DestroyPipelines(render::Device& device, const render::MaterialPipelines& pipelines)
	{
		DestroyGraphicsPipeline(device, pipelines.m_LitPipeline);
		DestroyGraphicsPipeline(device, pipelines.m_DumpPipeline);
		DestroyShader(device, pipelines.m_LitVertexShader);
		DestroyShader(device, pipelines.m_LitFragmentShader);
		DestroyShader(device, pipelines.m_DumpVertexShader);
		DestroyShader(device, pipelines.m_DumpFragmentShader);
	}

	// One slot of an editor parameter list (FLOATS_PER_SLOT floats per slot).
	material::Vec4 SlotValue(const std::vector<f32>& params, size_t slot)
	{
		const f32* value = &params[slot * FLOATS_PER_SLOT];

		return
		{
			.x = value[0],
			.y = value[1],
			.z = value[2],
			.w = value[3],
		};
	}

	// Writes the whole list into a block at that block's places; a list of another slot count belongs to another layout.
	void WriteSlots(
		std::vector<f32>& block,
		const std::vector<material::ParameterPlace>& places,
		const std::vector<f32>& params
	)
	{
		if (params.size() / FLOATS_PER_SLOT != places.size())
		{
			return;
		}

		for (size_t slot = 0; slot < places.size(); ++slot)
		{
			material::WriteParameter(block, places[slot], SlotValue(params, slot));
		}
	}

	// Copies the pixels of one dump mode into its interleaved slot of `channels` (pixel-major, then mode, then channel).
	void StoreDumpModePixels(std::vector<f32>& channels, const f32* pixels, size_t pixelCount, u32 mode)
	{
		for (size_t p = 0; p < pixelCount; ++p)
		{
			for (u32 c = 0; c < DUMP_CHANNELS; ++c)
			{
				channels[(p * render::SURFACE_DUMP_MODE_COUNT + mode) * DUMP_CHANNELS + c] = pixels[p * DUMP_CHANNELS + c];
			}
		}
	}
} // namespace

namespace render
{
	const char* MaterialTextureDeclarations()
	{
		return TEXTURE_DECLARATIONS_HLSL;
	}

	material::ShaderTarget MaterialShaderTarget(const render::Device& device)
	{
		// Vulkan takes SPIR-V; the other driver with a material path is Direct3D 12 (DXIL). A device with neither is refused
		// before this is asked (TakesGeneratedShaders).
		return UsesSPIRVShaders(device) ? material::ShaderTarget::SPIRV : material::ShaderTarget::DXIL;
	}

	std::string WrapMaterialHLSL(const std::string& materialHlsl)
	{
		return std::string(TEXTURE_DECLARATIONS_HLSL) + materialHlsl + MATERIAL_WRAPPER_HLSL;
	}

	std::string BuildMaterialHLSL(const material::IR& ir)
	{
		return std::string(TEXTURE_DECLARATIONS_HLSL) + material::EmitHLSL(ir, { .m_HasSwatchEntry = false }) +
			MATERIAL_WRAPPER_HLSL;
	}

	void SubmitMaterial(
		MaterialProgram& program,
		render::Device& device,
		material::ShaderService& service,
		u64 key,
		const material::IR& ir,
		bool withDump,
		core::Allocator allocator
	)
	{
		core::Array<material::ParameterPlace> parameterPlaces(allocator);

		if (!material::PlaceParameters(ir, parameterPlaces))
		{
			SetMaterialCompileFailure(program.m_Compile, "could not allocate material parameter places");

			return;
		}

		SubmitMaterialHLSL
		(
			program,
			device,
			service,
			key,
			material::EmitHLSL(ir, { .m_HasSwatchEntry = false }),
			ir.m_Parameters,
			core::AsSpan(parameterPlaces),
			withDump,
			allocator
		);
	}

	// Makes the 1 x 1 white texture that empty slots read, when the program has none yet. It needs a device frame of its own
	// (BeginFrame/EndFrame), so it fails while the caller has a frame open; the texture is then dropped and the next call retries.
	static bool EnsureWhiteTexture(MaterialProgram& program, render::Device& device)
	{
		if (!core::IsNullHandle(program.m_WhiteTexture))
		{
			return true;
		}

		// Empty texture slots read white; the pixel shaders always have all slots bound.
		program.m_WhiteTexture = CreateTexture
		(
			device,
			{
				.m_DebugName = "MaterialWhite",
				.m_Width = 1,
				.m_Height = 1,
				.m_Format = TextureFormat::RGBA8,
			}
		);

		const u8 white[4] = { 255, 255, 255, 255 };
		bool isFilled = false;
		bool canFillWhiteTexture = !core::IsNullHandle(program.m_WhiteTexture);

		if (canFillWhiteTexture)
		{
			canFillWhiteTexture = BeginFrame(device);
		}

		if (canFillWhiteTexture)
		{
			const bool isUploaded = UploadToTexture(device, program.m_WhiteTexture, white, 1, 1);

			isFilled = EndFrame(device, {}, nullptr) && isUploaded;
		}

		// A texture without its pixel would be sampled as it is: dropped, so that the next try makes it again.
		if (!isFilled)
		{
			CORE_LOG_ERROR("render: the white texture of the material program could not be made (retried at the next poll)");

			DestroyTexture(device, program.m_WhiteTexture);
			program.m_WhiteTexture = {};
		}

		return isFilled;
	}

	void SubmitMaterialHLSL(
		MaterialProgram& program,
		render::Device& device,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& params,
		std::span<const material::ParameterPlace> parameterPlaces,
		bool withDump,
		core::Allocator allocator
	)
	{
		program.m_Device = &device;

		if (!TakesGeneratedShaders(device))
		{
			SetMaterialCompileFailure(program.m_Compile, "the device takes neither SPIR-V nor DXIL shaders");

			return;
		}

		EnsureWhiteTexture(program, device);

		const std::string hlsl = WrapMaterialHLSL(materialHlsl);
		SubmitMaterialCompile
		(
			program.m_Compile,
			service,
			material::ShaderRequester::MATERIAL_PROGRAM,
			key,
			MaterialShaderTarget(device),
			hlsl,
			std::span<const render::MaterialCompilePart>(PARTS, withDump ? PART_COUNT : PART_DUMP_VERTEX),
			params,
			parameterPlaces,
			allocator
		);
	}

	// The lit pass's two shaders and its pipeline; false when the pipeline did not build.
	static bool BuildLitPipeline(
		render::Device& device,
		const material::ShaderResult* results,
		u32 sampleCount,
		render::MaterialPipelines& candidate
	)
	{
		candidate.m_LitVertexShader =
			MakeShader(device, results[PART_LIT_VERTEX].m_Blob, render::ShaderStage::VERTEX, "MaterialLitVS", "VSLit", 1, 1, 0);

		candidate.m_LitFragmentShader = MakeShader
		(
			device,
			results[PART_LIT_PIXEL].m_Blob,
			render::ShaderStage::FRAGMENT,
			"MaterialLitPS",
			"MaterialPS",
			0,
			2,
			TEXTURE_SLOT_COUNT
		);

		GraphicsPipelineDesc lit;
		lit.m_DebugName = "materialLit";
		lit.m_VertexShader = candidate.m_LitVertexShader;
		lit.m_FragmentShader = candidate.m_LitFragmentShader;
		lit.m_Slots[0] = { .m_Stride = sizeof(Vertex), .m_IsPerInstance = false };
		lit.m_Slots[1] = { .m_Stride = sizeof(u32), .m_IsPerInstance = true };
		lit.m_SlotCount = 2;
		lit.m_Attributes[0] =
		{
			.m_Location = 0,
			.m_Slot = 0,
			.m_Format = VertexFormat::FLOAT3,
			.m_Offset = 0,
		};

		lit.m_Attributes[1] =
		{
			.m_Location = 1,
			.m_Slot = 0,
			.m_Format = VertexFormat::FLOAT3,
			.m_Offset = 12,
		};

		lit.m_Attributes[2] =
		{
			.m_Location = 2,
			.m_Slot = 0,
			.m_Format = VertexFormat::FLOAT2,
			.m_Offset = 24,
		};

		lit.m_Attributes[3] =
		{
			.m_Location = 3,
			.m_Slot = 1,
			.m_Format = VertexFormat::UINT1,
			.m_Offset = 0,
		};

		lit.m_AttributeCount = 4;
		lit.m_SampleCount = sampleCount;
		candidate.m_LitPipeline = CreateGraphicsPipeline(device, lit);
		candidate.m_LitSampleCount = sampleCount;

		return !core::IsNullHandle(candidate.m_LitPipeline);
	}

	// The surface dump pass's two shaders and its pipeline; false when the pipeline did not build.
	static bool BuildDumpPipeline(
		render::Device& device,
		const material::ShaderResult* results,
		render::MaterialPipelines& candidate
	)
	{
		candidate.m_DumpVertexShader = MakeShader
		(
			device,
			results[PART_DUMP_VERTEX].m_Blob,
			render::ShaderStage::VERTEX,
			"MaterialDumpVS",
			"VSDump",
			0,
			0,
			0
		);

		candidate.m_DumpFragmentShader = MakeShader
		(
			device,
			results[PART_DUMP_PIXEL].m_Blob,
			render::ShaderStage::FRAGMENT,
			"MaterialDumpPS",
			"DumpPS",
			0,
			2,
			TEXTURE_SLOT_COUNT
		);

		GraphicsPipelineDesc dump;
		dump.m_DebugName = "materialDump";
		dump.m_VertexShader = candidate.m_DumpVertexShader;
		dump.m_FragmentShader = candidate.m_DumpFragmentShader;
		dump.m_ColorFormat = TextureFormat::RGBA32F;
		dump.m_DepthFormat = TextureFormat::NONE;
		dump.m_IsDepthTestEnabled = false;
		dump.m_IsDepthWriteEnabled = false;
		dump.m_IsBackFaceCullingEnabled = false;
		candidate.m_DumpPipeline = CreateGraphicsPipeline(device, dump);

		return !core::IsNullHandle(candidate.m_DumpPipeline);
	}

	MaterialProgramState PollMaterial(MaterialProgram& program)
	{
		// the white texture could not be made at the submit (a frame was open): try again, outside the submit
		const bool isWhiteMissing = core::IsNullHandle(program.m_WhiteTexture);

		if (program.m_Device != nullptr && isWhiteMissing)
		{
			EnsureWhiteTexture(program, *program.m_Device);
		}

		if (!PollMaterialCompile(program.m_Compile))
		{
			return program.m_Compile.m_State;
		}

		// Something new to build from: now the blobs are copied.
		material::ShaderResult results[PART_COUNT];

		if (!CopyMaterialCompileResults(program.m_Compile, results))
		{
			return program.m_Compile.m_State; // changed since the poll: the next one starts over
		}

		render::Device& device = *program.m_Device;
		const bool wantsSurfaceDump = program.m_Compile.m_PartCount > PART_DUMP_VERTEX;
		// built beside the set in use, which stays until every new object exists
		render::MaterialPipelines candidate;
		bool ok = BuildLitPipeline(device, results, program.m_SampleCount, candidate);

		if (wantsSurfaceDump)
		{
			ok &= BuildDumpPipeline(device, results, candidate);
		}

		if (ok)
		{
			DestroyPipelines(device, program.m_Pipelines);
			program.m_Pipelines = candidate;
		}
		else
		{
			DestroyPipelines(device, candidate);
		}

		FinishMaterialCompile(program.m_Compile, results, ok, "pipeline creation failed (see the log)");

		return program.m_Compile.m_State;
	}

	MaterialProgramState WaitMaterial(MaterialProgram& program)
	{
		if (program.m_Compile.m_Service != nullptr)
		{
			material::WaitIdle(*program.m_Compile.m_Service);
		}

		return PollMaterial(program);
	}

	MaterialProgramState SyncMaterial(
		MaterialProgram& program,
		MaterialFeed& feed,
		render::Device& device,
		material::ShaderService& service,
		u64 key,
		u64 version,
		const std::string& hlsl,
		const std::vector<f32>& params,
		const std::vector<material::ParameterPlace>& parameterPlaces,
		core::Allocator allocator
	)
	{
		if (hlsl.empty())
		{
			return program.m_Compile.m_State;
		}

		if (version != feed.m_Version)
		{
			std::vector<material::Vec4> slots(params.size() / FLOATS_PER_SLOT);

			for (size_t i = 0; i < slots.size(); ++i)
			{
				slots[i] = SlotValue(params, i);
			}

			SubmitMaterialHLSL(program, device, service, key, hlsl, slots, parameterPlaces, false, allocator);

			// A submit that failed (no parameter block) leaves the version unseen, so the next call submits it again; a
			// device that takes no generated shader fails every time, so its version counts as seen.
			const bool isSubmitFinal = !TakesGeneratedShaders(device);

			if (program.m_Compile.m_State == MaterialProgramState::COMPILING || isSubmitFinal)
			{
				feed.m_Version = version;
			}
		}
		else
		{
			// Values only: no recompile. The block of the pipelines in use and the pending one are both kept current,
			// each at its own places.
			MaterialCompile& compile = program.m_Compile;
			WriteSlots(compile.m_Parameters, compile.m_ParameterPlaces, params);
			WriteSlots(compile.m_PendingParameters, compile.m_PendingParameterPlaces, params);
		}

		return PollMaterial(program);
	}

	void SetMaterialParameter(MaterialProgram& program, u32 slot, const material::Vec4& value)
	{
		SetMaterialCompileParameter(program.m_Compile, slot, value);
	}

	void SetMaterialTexture(MaterialProgram& program, u32 slot, TextureHandle texture)
	{
		if (slot < TEXTURE_SLOT_COUNT)
		{
			program.m_Textures[slot] = texture;
		}
	}

	void DestroyMaterial(MaterialProgram& program)
	{
		if (program.m_Device != nullptr)
		{
			DestroyPipelines(*program.m_Device, program.m_Pipelines);
			DestroyTexture(*program.m_Device, program.m_WhiteTexture);
		}

		program = MaterialProgram{};
	}

	MaterialBinding MakeMaterialBinding(const MaterialProgram& program)
	{
		MaterialBinding result =
		{ .m_Pipeline = program.m_Pipelines.m_LitPipeline,
								   .m_Textures = {},
								   .m_Parameters = program.m_Compile.m_Parameters.data(),
								   .m_ParameterBytes = static_cast<u32>(program.m_Compile.m_Parameters.size() * sizeof(f32)) };

		for (u32 slot = 0; slot < TEXTURE_SLOT_COUNT; ++slot)
		{
			result.m_Textures[slot] =
				core::IsNullHandle(program.m_Textures[slot])
				? program.m_WhiteTexture
				: program.m_Textures[slot];

			// No white texture (it could not be made): nothing to bind in an empty slot, so no material pipeline either.
			if (core::IsNullHandle(result.m_Textures[slot]))
			{
				result.m_Pipeline = {};
			}
		}

		return result;
	}

	DumpInputs MakeDumpInputs(u32 x, u32 y, u32 size)
	{
		DumpInputs inputs;
		const f32 inverse = 1.0f / static_cast<f32>(size);
		inputs.m_Uv[0] = (static_cast<f32>(x) + 0.5f) * inverse;
		inputs.m_Uv[1] = (static_cast<f32>(y) + 0.5f) * inverse;
		const core::Vec3 normal = core::Normalize(
		{
			.x = inputs.m_Uv[0] - 0.5f,
			.y = inputs.m_Uv[1] - 0.5f,
			.z = 1.0f,
		});

		inputs.m_Normal[0] = normal.x;
		inputs.m_Normal[1] = normal.y;
		inputs.m_Normal[2] = normal.z;
		inputs.m_Position[0] = inputs.m_Uv[0];
		inputs.m_Position[1] = inputs.m_Uv[1];
		inputs.m_Position[2] = 0.0f;
		const core::Vec3 view = core::Normalize(
		{
			.x = 0.3f,
			.y = 0.2f,
			.z = 1.0f,
		});

		inputs.m_View[0] = view.x;
		inputs.m_View[1] = view.y;
		inputs.m_View[2] = view.z;

		return inputs;
	}

	// Renders one dump mode over the target and reads it back into that mode's slot of `channels`.
	static bool RenderDumpMode(MaterialProgram& program, TextureHandle target, u32 mode, u32 size, std::vector<f32>& channels)
	{
		render::Device& device = *program.m_Device;

		if (!BeginFrame(device))
		{
			return false;
		}

		RenderPassDesc passDesc;
		passDesc.m_DebugName = "SurfaceDump";
		passDesc.m_ColorCount = 1;
		passDesc.m_Colors[0] =
		{
			.m_Texture = target,
			.m_LoadOp = LoadOp::CLEAR,
			.m_StoreOp = StoreOp::STORE,
		};

		if (!BeginRenderPass(device, passDesc))
		{
			EndFrame(device, {}, nullptr);

			return false;
		}

		BindGraphicsPipeline(device, program.m_Pipelines.m_DumpPipeline);
		PushFragmentUniforms
		(
			device,
			0,
			program.m_Compile.m_Parameters.data(),
			static_cast<u32>(program.m_Compile.m_Parameters.size() * sizeof(f32))
		);

		const f32 constants[4] = { static_cast<f32>(mode), 0.0f, 0.0f, 0.0f };
		PushFragmentUniforms(device, 1, constants, sizeof constants);
		TextureHandle textures[TEXTURE_SLOT_COUNT];

		for (u32 slot = 0; slot < TEXTURE_SLOT_COUNT; ++slot)
		{
			textures[slot] = core::IsNullHandle(program.m_Textures[slot])
				? program.m_WhiteTexture
				: program.m_Textures[slot];
		}

		BindFragmentTextures(device, 0, textures, TEXTURE_SLOT_COUNT);
		Draw(device, 3, 1, 0, 0);
		EndRenderPass(device);
		std::vector<u8> bytes;

		if (!EndFrame(device, target, &bytes) ||
			bytes.size() != channels.size() / render::SURFACE_DUMP_MODE_COUNT * sizeof(f32))
		{
			return false;
		}

		const f32* pixels = reinterpret_cast<const f32*>(bytes.data());
		StoreDumpModePixels(channels, pixels, static_cast<size_t>(size) * size, mode);

		return true;
	}

	// Splits the interleaved mode channels into one sample per pixel.
	static void UnpackSurfaceSamples(const std::vector<f32>& channels, u32 size, std::vector<SurfaceSample>& out)
	{
		out.resize(static_cast<size_t>(size) * size);

		for (size_t p = 0; p < out.size(); ++p)
		{
			const f32* m0 = &channels[(p * render::SURFACE_DUMP_MODE_COUNT + 0) * DUMP_CHANNELS];
			const f32* m1 = &channels[(p * render::SURFACE_DUMP_MODE_COUNT + 1) * DUMP_CHANNELS];
			const f32* m2 = &channels[(p * render::SURFACE_DUMP_MODE_COUNT + 2) * DUMP_CHANNELS];
			const f32* m3 = &channels[(p * render::SURFACE_DUMP_MODE_COUNT + 3) * DUMP_CHANNELS];
			SurfaceSample& sample = out[p];
			sample.m_BaseColor[0] = m0[0];
			sample.m_BaseColor[1] = m0[1];
			sample.m_BaseColor[2] = m0[2];
			sample.m_Metalness = m0[3];
			sample.m_Roughness = m1[0];
			sample.m_Ior = m1[1];
			sample.m_Opacity = m1[2];
			sample.m_Emission[0] = m1[3];
			sample.m_Emission[1] = m2[0];
			sample.m_Emission[2] = m2[1];
			sample.m_Normal[0] = m2[2];
			sample.m_Normal[1] = m2[3];
			sample.m_Normal[2] = m3[0];
		}
	}

	bool DumpSurface(MaterialProgram& program, u32 size, std::vector<SurfaceSample>& out)
	{
		PROFILE_ZONE("render::DumpSurface");

		if (program.m_Device == nullptr)
		{
			return false;
		}

		const bool isDumpPipelineNull = core::IsNullHandle(program.m_Pipelines.m_DumpPipeline);
		const bool isWhiteTextureNull = core::IsNullHandle(program.m_WhiteTexture);

		if (isDumpPipelineNull || isWhiteTextureNull)
		{
			return false;
		}

		if (!program.m_Device->m_Capabilities.m_SupportsRgba32FColor)
		{
			return false;
		}

		render::Device& device = *program.m_Device;
		const TextureHandle target = CreateTexture
		(
			device,
			{
				.m_DebugName = "SurfaceDump",
				.m_Width = size,
				.m_Height = size,
				.m_Format = TextureFormat::RGBA32F,
			}
		);

		if (core::IsNullHandle(target))
		{
			return false;
		}

		std::vector<f32> channels(static_cast<size_t>(size) * size * render::SURFACE_DUMP_MODE_COUNT * DUMP_CHANNELS);

		bool ok = true;

		for (u32 mode = 0; mode < render::SURFACE_DUMP_MODE_COUNT && ok; ++mode)
		{
			ok = RenderDumpMode(program, target, mode, size, channels);
		}

		DestroyTexture(device, target);

		if (!ok)
		{
			return false;
		}

		UnpackSurfaceSamples(channels, size, out);

		return true;
	}
} // namespace render
