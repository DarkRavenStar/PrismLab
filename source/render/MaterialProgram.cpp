// source/render/MaterialProgram.cpp
// Compiled materials on the GPU: HLSL wrapper, asynchronous compile through material::ShaderService, pipelines, and the
// surface-dump pass the golden comparison with the CPU interpreter uses.
#include "MaterialProgram.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/Log.h>
#include <material/HlslBackend.h>
#include <profile/Profile.h>

namespace render
{
namespace
{
// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it. Both stages of
// the lit pass and the dump pass live in one text; DXC compiles one entry point at a time and drops what it does not use.
const char* const MATERIAL_WRAPPER_HLSL = R"(
// ---------------------------------------------------------------- renderer wrapper (source/render/MaterialProgram.cpp)
struct InstanceGpu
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

[[vk::binding(0, 0)]] StructuredBuffer<InstanceGpu> g_Instances : register(t0, space0);
[[vk::binding(0, 1)]] ConstantBuffer<FrameConstants> g_Frame : register(b0, space1);
[[vk::binding(1, 3)]] ConstantBuffer<FrameConstants> g_FrameFragment : register(b1, space3);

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
    const InstanceGpu instance = g_Instances[input.instanceRow];
    const float4 local = float4(input.position, 1.0);
    const float3 world = float3(dot(instance.row0, local), dot(instance.row1, local), dot(instance.row2, local));
    const float3 normal = float3(dot(instance.row0.xyz, input.normal), dot(instance.row1.xyz, input.normal), dot(instance.row2.xyz, input.normal));
    LitVaryings output;
    output.clip = mul(g_Frame.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.uv = input.uv;
    return output;
}

static const float PI = 3.14159265;

// Same lighting as source/render/shaders/Forward.hlsl, fed by the evaluated material surface.
float4 MaterialPS(LitVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal);
    mi.position = v.worldPosition;
    mi.view = normalize(g_FrameFragment.cameraPosition.xyz - v.worldPosition);
    const MaterialSurface s = EvaluateMaterial(mi);

    const float3 baseColor = s.base_color;
    const float metallic = saturate(s.base_metalness);
    const float roughness = clamp(s.specular_roughness, 0.04, 1.0);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 view = mi.view;
    const float3 l = normalize(-g_FrameFragment.lightDirection.xyz);
    const float3 h = normalize(view + l);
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
const char* const TEXTURE_DECLARATIONS_HLSL =
    R"(// ---- texture slots (source/render/MaterialProgram.cpp): set 2, Texture2D + sampler pairs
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

const char* PartEntry(u32 part)
{
    static const char* const ENTRIES[PART_COUNT] = { "VSLit", "MaterialPS", "VSDump", "DumpPS" };
    return ENTRIES[part];
}

const char* PartProfile(u32 part)
{
    return (part == PART_LIT_VERTEX || part == PART_DUMP_VERTEX) ? "vs_6_0" : "ps_6_0";
}

material::ShaderTarget TargetFor(const Device& device)
{
    return std::strcmp(device.m_Capabilities.m_Driver, "vulkan") == 0 ? material::ShaderTarget::SPIRV
                                                                      : material::ShaderTarget::DXIL;
}

// The Vulkan SDK's dxc has no dxil.dll next to it, so it emits unsigned DXIL that Direct3D 12 rejects. The Windows SDK
// ships dxil.dll; its folder goes on PATH for the compiler processes the shader service starts (once per process).
void PrepareDxcEnvironment()
{
#ifdef _WIN32
    static bool isPrepared = false;
    if (isPrepared)
    {
        return;
    }
    isPrepared = true;
    static const char* const CANDIDATES[] = { "C:/Program Files (x86)/Windows Kits/10/Redist/D3D/x64" };
    for (const char* folder : CANDIDATES)
    {
        char file[512];
        SDL_snprintf(file, sizeof file, "%s/dxil.dll", folder);
        SDL_PathInfo info;
        if (SDL_GetPathInfo(file, &info))
        {
            const char* path = SDL_getenv_unsafe("PATH");
            std::string value = std::string(folder) + ";" + (path ? path : "");
            SDL_setenv_unsafe("PATH", value.c_str(), 1);
            return;
        }
    }
#endif
}

ShaderHandle MakeShader(
    Device& device,
    const std::vector<u8>& blob,
    ShaderStage stage,
    const char* name,
    const char* entry,
    u32 storage,
    u32 uniforms,
    u32 samplerCount
)
{
    // The blob is already for this device's backend (TargetFor), so it goes into both slots; CreateShader picks one.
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

void DestroyPipelines(MaterialProgram& program)
{
    DestroyGraphicsPipeline(*program.m_Device, program.m_LitPipeline);
    DestroyGraphicsPipeline(*program.m_Device, program.m_DumpPipeline);
    DestroyShader(*program.m_Device, program.m_LitVertexShader);
    DestroyShader(*program.m_Device, program.m_LitFragmentShader);
    DestroyShader(*program.m_Device, program.m_DumpVertexShader);
    DestroyShader(*program.m_Device, program.m_DumpFragmentShader);
    program.m_LitPipeline = {};
    program.m_DumpPipeline = {};
    program.m_LitVertexShader = program.m_LitFragmentShader = program.m_DumpVertexShader =
        program.m_DumpFragmentShader = {};
}
}  // namespace

const char* MaterialTextureDeclarations()
{
    return TEXTURE_DECLARATIONS_HLSL;
}

void PrepareMaterialCompilerEnvironment()
{
    PrepareDxcEnvironment();
}

material::ShaderTarget MaterialShaderTarget(const Device& device)
{
    return TargetFor(device);
}

std::string BuildMaterialHlsl(const material::Ir& ir)
{
    return std::string(TEXTURE_DECLARATIONS_HLSL) + material::EmitHlsl(ir, { .m_HasSwatchEntry = false }) +
           MATERIAL_WRAPPER_HLSL;
}

void SubmitMaterial(
    MaterialProgram& program,
    Device& device,
    material::ShaderService& service,
    u64 key,
    const material::Ir& ir,
    bool withDump
)
{
    SubmitMaterialHlsl
    (
        program,
        device,
        service,
        key,
        material::EmitHlsl(ir, { .m_HasSwatchEntry = false }),
        ir.m_Parameters,
        withDump
    );
}

void SubmitMaterialHlsl(
    MaterialProgram& program,
    Device& device,
    material::ShaderService& service,
    u64 key,
    const std::string& materialHlsl,
    const std::vector<material::Vec4>& params,
    bool withDump
)
{
    PrepareDxcEnvironment();
    program.m_Device = &device;
    if (core::IsInvalidHandle(program.m_WhiteTexture))
    {
        // Empty texture slots read white; the pixel shaders always have all slots bound.
        program.m_WhiteTexture = CreateTexture
        (
            device,
            { .m_DebugName = "MaterialWhite", .m_Width = 1, .m_Height = 1, .m_Format = TextureFormat::RGBA8 }
        );
        const u8 white[4] = { 255, 255, 255, 255 };
        if (BeginFrame(device))
        {
            UploadToTexture(device, program.m_WhiteTexture, white, 1, 1);
            EndFrame(device, {}, nullptr);
        }
    }
    program.m_Service = &service;
    program.m_Key = key;
    program.m_WantsSurfaceDump = withDump;
    const size_t slots = std::max<size_t>(params.size(), 1);
    program.m_PendingParameters.assign(slots * FLOATS_PER_SLOT, 0.0f);
    for (size_t i = 0; i < params.size(); ++i)
    {
        program.m_PendingParameters[i * 4 + 0] = params[i].m_X;
        program.m_PendingParameters[i * 4 + 1] = params[i].m_Y;
        program.m_PendingParameters[i * 4 + 2] = params[i].m_Z;
        program.m_PendingParameters[i * 4 + 3] = params[i].m_W;
    }
    if (core::IsInvalidHandle(program.m_LitPipeline))
    {
        program.m_Parameters =
            program.m_PendingParameters;  // nothing is drawing yet: no older layout to keep consistent
    }
    const std::string hlsl = std::string(TEXTURE_DECLARATIONS_HLSL) + materialHlsl + MATERIAL_WRAPPER_HLSL;
    for (u32 part = 0; part < PART_COUNT; ++part)
    {
        if (!withDump && part >= PART_DUMP_VERTEX)
        {
            continue;
        }
        material::SubmitShader
        (
            service,
            { .m_Key = key * PART_COUNT + part,
              .m_Hlsl = hlsl,
              .m_Target = TargetFor(device),
              .m_EntryPoint = PartEntry(part),
              .m_Profile = PartProfile(part) }
        );
    }
    program.m_State = MaterialProgramState::COMPILING;
}

MaterialProgramState PollMaterial(MaterialProgram& program)
{
    if (program.m_Service == nullptr || program.m_State == MaterialProgramState::EMPTY)
    {
        return program.m_State;
    }
    Device& device = *program.m_Device;
    material::ShaderResult results[PART_COUNT];
    bool isCompiling = false;
    bool hasFailed = false;
    bool hasChanged = false;
    const u32 partCount = program.m_WantsSurfaceDump ? PART_COUNT : PART_DUMP_VERTEX;
    for (u32 part = 0; part < partCount; ++part)
    {
        material::QueryShader(*program.m_Service, program.m_Key * PART_COUNT + part, TargetFor(device), &results[part]);
        isCompiling |= results[part].m_State == material::ShaderState::COMPILING;
        if (results[part].m_State == material::ShaderState::FAILED)
        {
            hasFailed = true;
            program.m_Error = results[part].m_Error;
        }
        hasChanged |=
            results[part].m_State == material::ShaderState::READY && results[part].m_Hash != program.m_BlobHash[part];
    }
    if (isCompiling)
    {
        program.m_State = MaterialProgramState::COMPILING;
        return program.m_State;
    }
    if (hasFailed)
    {
        program.m_State = MaterialProgramState::FAILED;  // the previous pipelines (last known good) stay in use
        return program.m_State;
    }
    if (!hasChanged)
    {
        program.m_State = core::IsInvalidHandle(program.m_LitPipeline) ? program.m_State : MaterialProgramState::READY;
        return program.m_State;
    }
    DestroyPipelines(program);
    program.m_LitVertexShader =
        MakeShader(device, results[PART_LIT_VERTEX].m_Blob, ShaderStage::VERTEX, "MaterialLitVS", "VSLit", 1, 1, 0);
    program.m_LitFragmentShader = MakeShader
    (
        device,
        results[PART_LIT_PIXEL].m_Blob,
        ShaderStage::FRAGMENT,
        "MaterialLitPS",
        "MaterialPS",
        0,
        2,
        TEXTURE_SLOT_COUNT
    );
    GraphicsPipelineDesc lit;
    lit.m_DebugName = "materialLit";
    lit.m_VertexShader = program.m_LitVertexShader;
    lit.m_FragmentShader = program.m_LitFragmentShader;
    lit.m_Slots[0] = { .m_Stride = sizeof(f32) * 8, .m_IsPerInstance = false };
    lit.m_Slots[1] = { .m_Stride = sizeof(u32), .m_IsPerInstance = true };
    lit.m_SlotCount = 2;
    lit.m_Attributes[0] = { .m_Location = 0, .m_Slot = 0, .m_Format = VertexFormat::FLOAT3, .m_Offset = 0 };
    lit.m_Attributes[1] = { .m_Location = 1, .m_Slot = 0, .m_Format = VertexFormat::FLOAT3, .m_Offset = 12 };
    lit.m_Attributes[2] = { .m_Location = 2, .m_Slot = 0, .m_Format = VertexFormat::FLOAT2, .m_Offset = 24 };
    lit.m_Attributes[3] = { .m_Location = 3, .m_Slot = 1, .m_Format = VertexFormat::UINT1, .m_Offset = 0 };
    lit.m_AttributeCount = 4;
    program.m_LitPipeline = CreateGraphicsPipeline(device, lit);
    bool ok = !core::IsInvalidHandle(program.m_LitPipeline);
    if (program.m_WantsSurfaceDump)
    {
        program.m_DumpVertexShader = MakeShader
        (
            device,
            results[PART_DUMP_VERTEX].m_Blob,
            ShaderStage::VERTEX,
            "MaterialDumpVS",
            "VSDump",
            0,
            0,
            0
        );
        program.m_DumpFragmentShader = MakeShader
        (
            device,
            results[PART_DUMP_PIXEL].m_Blob,
            ShaderStage::FRAGMENT,
            "MaterialDumpPS",
            "DumpPS",
            0,
            2,
            TEXTURE_SLOT_COUNT
        );
        GraphicsPipelineDesc dump;
        dump.m_DebugName = "materialDump";
        dump.m_VertexShader = program.m_DumpVertexShader;
        dump.m_FragmentShader = program.m_DumpFragmentShader;
        dump.m_ColorFormat = TextureFormat::RGBA32F;
        dump.m_DepthFormat = TextureFormat::NONE;
        dump.m_IsDepthTestEnabled = false;
        dump.m_IsDepthWriteEnabled = false;
        dump.m_IsBackFaceCullingEnabled = false;
        program.m_DumpPipeline = CreateGraphicsPipeline(device, dump);
        ok &= !core::IsInvalidHandle(program.m_DumpPipeline);
    }
    for (u32 part = 0; part < partCount; ++part)
    {
        program.m_BlobHash[part] = results[part].m_Hash;
    }
    program.m_State = ok ? MaterialProgramState::READY : MaterialProgramState::FAILED;
    if (ok)
    {
        program.m_Parameters = program.m_PendingParameters;  // the new pipelines read the new layout
    }
    if (!ok)
    {
        program.m_Error = "pipeline creation failed (see the log)";
    }
    return program.m_State;
}

MaterialProgramState WaitMaterial(MaterialProgram& program)
{
    if (program.m_Service != nullptr)
    {
        material::WaitIdle(*program.m_Service);
    }
    return PollMaterial(program);
}

MaterialProgramState SyncMaterial(
    MaterialProgram& program,
    MaterialFeed& feed,
    Device& device,
    material::ShaderService& service,
    u64 key,
    u64 version,
    const std::string& hlsl,
    const std::vector<f32>& params
)
{
    if (hlsl.empty())
    {
        return program.m_State;
    }
    if (version != feed.m_Version)
    {
        std::vector<material::Vec4> slots(params.size() / FLOATS_PER_SLOT);
        for (size_t i = 0; i < slots.size(); ++i)
        {
            slots[i] = { params[i * 4], params[i * 4 + 1], params[i * 4 + 2], params[i * 4 + 3] };
        }
        SubmitMaterialHlsl(program, device, service, key, hlsl, slots, false);
        feed.m_Version = version;
    }
    else
    {
        // Values only: no recompile. The block of the pipelines in use and the pending one are both kept current.
        if (params.size() == program.m_Parameters.size())
        {
            program.m_Parameters = params;
        }
        if (params.size() == program.m_PendingParameters.size())
        {
            program.m_PendingParameters = params;
        }
    }
    return PollMaterial(program);
}

void SetMaterialParameter(MaterialProgram& program, u32 slot, const material::Vec4& value)
{
    if ((slot + 1) * FLOATS_PER_SLOT > program.m_Parameters.size())
    {
        return;
    }
    const f32 values[4] = { value.m_X, value.m_Y, value.m_Z, value.m_W };
    for (std::vector<f32>* block : { &program.m_Parameters, &program.m_PendingParameters })
    {
        if ((slot + 1) * FLOATS_PER_SLOT <= block->size())
        {
            std::copy(values, values + 4, block->begin() + slot * FLOATS_PER_SLOT);
        }
    }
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
        DestroyPipelines(program);
        DestroyTexture(*program.m_Device, program.m_WhiteTexture);
    }
    program = MaterialProgram{};
}

MaterialBinding MakeMaterialBinding(const MaterialProgram& program)
{
    MaterialBinding result = { .m_Pipeline = program.m_LitPipeline,
                               .m_Textures = {},
                               .m_Parameters = program.m_Parameters.data(),
                               .m_ParameterBytes = static_cast<u32>(program.m_Parameters.size() * sizeof(f32)) };
    for (u32 slot = 0; slot < TEXTURE_SLOT_COUNT; ++slot)
    {
        result.m_Textures[slot] =
            core::IsInvalidHandle(program.m_Textures[slot]) ? program.m_WhiteTexture : program.m_Textures[slot];
    }
    return result;
}

DumpInputs MakeDumpInputs(u32 x, u32 y, u32 size)
{
    DumpInputs inputs;
    const f32 inverse = 1.0f / static_cast<f32>(size);
    inputs.m_Uv[0] = (static_cast<f32>(x) + 0.5f) * inverse;
    inputs.m_Uv[1] = (static_cast<f32>(y) + 0.5f) * inverse;
    const core::Vec3 normal = core::Normalize({ inputs.m_Uv[0] - 0.5f, inputs.m_Uv[1] - 0.5f, 1.0f });
    inputs.m_Normal[0] = normal.m_X;
    inputs.m_Normal[1] = normal.m_Y;
    inputs.m_Normal[2] = normal.m_Z;
    inputs.m_Position[0] = inputs.m_Uv[0];
    inputs.m_Position[1] = inputs.m_Uv[1];
    inputs.m_Position[2] = 0.0f;
    const core::Vec3 view = core::Normalize({ 0.3f, 0.2f, 1.0f });
    inputs.m_View[0] = view.m_X;
    inputs.m_View[1] = view.m_Y;
    inputs.m_View[2] = view.m_Z;
    return inputs;
}

bool DumpSurface(MaterialProgram& program, u32 size, std::vector<SurfaceSample>& out)
{
    PROFILE_ZONE("render::DumpSurface");
    if (program.m_Device == nullptr || core::IsInvalidHandle(program.m_DumpPipeline) ||
        !program.m_Device->m_Capabilities.m_SupportsRgba32FColor)
    {
        return false;
    }
    Device& device = *program.m_Device;
    const TextureHandle target = CreateTexture
    (
        device,
        { .m_DebugName = "SurfaceDump", .m_Width = size, .m_Height = size, .m_Format = TextureFormat::RGBA32F }
    );
    if (core::IsInvalidHandle(target))
    {
        return false;
    }
    std::vector<f32> channels(static_cast<size_t>(size) * size * SURFACE_DUMP_MODE_COUNT * DUMP_CHANNELS);
    bool ok = true;
    for (u32 mode = 0; mode < SURFACE_DUMP_MODE_COUNT && ok; ++mode)
    {
        ok = BeginFrame(device);
        if (!ok)
        {
            break;
        }
        SDL_GPUColorTargetInfo color = {};
        color.texture = GetNative(device, target);
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(device.m_CommandBuffer, &color, 1, nullptr);
        SDL_BindGPUGraphicsPipeline(pass, GetNative(device, program.m_DumpPipeline));
        SDL_PushGPUFragmentUniformData
        (
            device.m_CommandBuffer,
            0,
            program.m_Parameters.data(),
            static_cast<u32>(program.m_Parameters.size() * sizeof(f32))
        );
        const f32 constants[4] = { static_cast<f32>(mode), 0.0f, 0.0f, 0.0f };
        SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, 1, constants, sizeof constants);
        SDL_GPUTextureSamplerBinding samplers[TEXTURE_SLOT_COUNT] = {};
        for (u32 slot = 0; slot < TEXTURE_SLOT_COUNT; ++slot)
        {
            const TextureResource* texture = core::FindHandlePoolItem
            (
                device.m_Textures,
                core::IsInvalidHandle(program.m_Textures[slot]) ? program.m_WhiteTexture : program.m_Textures[slot]
            );
            samplers[slot] = { .texture = texture ? texture->m_Native : nullptr,
                               .sampler = texture ? texture->m_Sampler : nullptr };
        }
        SDL_BindGPUFragmentSamplers(pass, 0, samplers, TEXTURE_SLOT_COUNT);
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        std::vector<u8> bytes;
        ok =
            EndFrame(device, target, &bytes) && bytes.size() == channels.size() / SURFACE_DUMP_MODE_COUNT * sizeof(f32);
        if (ok)
        {
            const f32* pixels = reinterpret_cast<const f32*>(bytes.data());
            for (size_t p = 0; p < static_cast<size_t>(size) * size; ++p)
            {
                for (u32 c = 0; c < DUMP_CHANNELS; ++c)
                {
                    channels[(p * SURFACE_DUMP_MODE_COUNT + mode) * DUMP_CHANNELS + c] = pixels[p * DUMP_CHANNELS + c];
                }
            }
        }
    }
    DestroyTexture(device, target);
    if (!ok)
    {
        return false;
    }
    out.resize(static_cast<size_t>(size) * size);
    for (size_t p = 0; p < out.size(); ++p)
    {
        const f32* m0 = &channels[(p * SURFACE_DUMP_MODE_COUNT + 0) * DUMP_CHANNELS];
        const f32* m1 = &channels[(p * SURFACE_DUMP_MODE_COUNT + 1) * DUMP_CHANNELS];
        const f32* m2 = &channels[(p * SURFACE_DUMP_MODE_COUNT + 2) * DUMP_CHANNELS];
        const f32* m3 = &channels[(p * SURFACE_DUMP_MODE_COUNT + 3) * DUMP_CHANNELS];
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
    return true;
}
}  // namespace render
