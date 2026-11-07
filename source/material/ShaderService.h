// source/material/ShaderService.h
// Asynchronous HLSL -> DXIL / SPIR-V compilation with DXC, a content-hash shader cache (memory + disk), cancellation
// of superseded requests and last-known-good results per material key.
// USAGE:
//   material::ShaderServiceDesc desc { .m_CacheDir = "<user cache folder>/shaders" };   // m_Dxc empty: FindDxc()
//   material::ShaderService* service = material::ShaderServiceCreate(desc, &jobSystem);
//   material::Submit(*service, { .m_Key = materialId, .m_Hlsl = text, .m_Target = material::ShaderTarget::SPIRV });
//   material::ShaderResult r;
//   material::Query(*service, materialId, material::ShaderTarget::SPIRV, &r);  // READY / COMPILING / FAILED + last good
//   material::ShaderServiceDestroy(service);
// A newer Submit with the same key and target cancels the older request (a running DXC process is terminated).
// The blob of the last successful compile stays available while a newer one compiles or after it failed.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <reflect/MetaTags.h>

namespace jobs
{
class JobSystem;
}  // namespace jobs

namespace material
{
enum class ShaderTarget : u8
{
    DXIL,
    SPIRV,
};

enum class ShaderState : u8
{
    NONE,  // never submitted
    COMPILING,  // the latest request is queued or running
    READY,  // the latest request succeeded
    FAILED,  // the latest request failed (m_Error); m_Blob is the last good one, if any
};

struct ShaderRequest
{
    u64 m_Key = 0;  // material id: requests with the same key and target supersede each other
    std::string m_Hlsl{};
    ShaderTarget m_Target = ShaderTarget::SPIRV;
    std::string m_EntryPoint = "PrismSwatchPS";
    std::string m_Profile = "ps_6_0";
};

struct ShaderResult
{
    ShaderState m_State = ShaderState::NONE;
    std::vector<u8> m_Blob{};  // last good DXIL or SPIR-V (empty if none yet)
    u64 m_Hash = 0;  // content hash of the blob's request
    std::string m_Error{};  // DXC output of the latest failed compile
    bool m_IsFromCache = false;
};

META_STRUCT(inspect)
struct ShaderServiceDesc
{
    META_PROPERTY(tooltip = "Folder of the on-disk shader cache, empty = memory cache only")
    std::string m_CacheDirectory{};  // empty: memory cache only
    META_PROPERTY(tooltip = "Path of dxc, empty = search for it")
    std::string m_DxcPath{};  // empty: FindDxc()
};

struct ShaderService;

// DXC location: $PRISMLAB_DXC, $VULKAN_SDK/Bin/dxc(.exe), PATH, then the newest C:/VulkanSDK/*/Bin/dxc.exe on Windows.
// Empty when none is found (compiles then fail with a clear error; tests skip).
std::string FindDxc();

// Compiles run on the blocking lane of `jobSystem` (jobs::JobSystem::SubmitBlocking; its m_BlockingThreadCount is the number of
// compiles at the same time). The system must outlive the service. Null: each compile runs on the thread that submits it.
ShaderService* ShaderServiceCreate(const ShaderServiceDesc& desc, jobs::JobSystem* jobSystem);
void ShaderServiceDestroy(ShaderService* service);
const std::string& DxcPath(const ShaderService& service);

// Content hash of everything that determines the output: DXC version, target, profile, entry, HLSL.
u64 ShaderHash(const ShaderService& service, const ShaderRequest& request);

// Queues a compile (returns at once). A cache hit completes immediately.
void SubmitShader(ShaderService& service, const ShaderRequest& request);
bool QueryShader(const ShaderService& service, u64 key, ShaderTarget target, ShaderResult* out);
// Blocks until no request is queued or running (tests, tools).
void WaitIdle(ShaderService& service);

META_STRUCT(inspect, stats)
struct ShaderServiceStats
{
    u32 m_Compiled = 0;
    u32 m_CacheHits = 0;
    u32 m_Cancelled = 0;
    u32 m_Failed = 0;
};
ShaderServiceStats Stats(const ShaderService& service);
}  // namespace material
