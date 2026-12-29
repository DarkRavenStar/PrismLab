// Source/Material/ShaderService.h
// Asynchronous HLSL -> DXIL / SPIR-V compilation with DXC or glslang.
//
// Features:
//   - A content-hash shader cache (memory + disk).
//   - Cancellation of superseded requests.
//   - Last-known-good results per shader key.
//
// USAGE:
//   material::ShaderServiceDesc desc { .m_CacheDirectory = "<user cache folder>/shaders" };   // m_DXCPath empty: FindDXC()
//   material::ShaderService* service = material::ShaderServiceCreate(desc, &jobSystem);
//   const material::ShaderKey key = { .m_Material = materialId };
//   material::SubmitShader(*service, { .m_Key = key, .m_Hlsl = text, .m_Target = material::ShaderTarget::SPIRV });
//   material::ShaderResult r;
//   material::QueryShader(*service, key, material::ShaderTarget::SPIRV, &r);  // READY / COMPILING / FAILED + last good
// A per-frame poll reads QueryShaderStatus (no copy of the blob and error text) and calls QueryShader when it shows news.
//   material::ShaderServiceDestroy(service);
//
// Superseded requests:
//   - A newer Submit with the same key and target cancels the older request.
//   - A queued one is skipped, a running dxc process is terminated.
//   - A running in-process compile finishes and its result is discarded.
//
// The blob of the last successful compile stays available while a newer one compiles or after it failed.

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace jobs
{
	struct JobSystem;
} // namespace jobs

namespace material
{
	enum class ShaderTarget : u8
	{
		DXIL,
		SPIRV,
	};

	enum class ShaderState : u8
	{
		NONE, // never submitted
		COMPILING, // the latest request is queued or running
		READY, // the latest request succeeded
		FAILED, // the latest request failed (m_Error); m_Blob is the last good one, if any
	};

	// Which part of the application a request comes from. Each numbers its materials on its own, so the number
	// alone does not say which material is meant once two of them share a service.
	enum class ShaderRequester : u8
	{
		DIRECT, // a caller of the service itself: tools, tests, benchmarks
		MATERIAL_PROGRAM, // render::MaterialProgram
		MODEL_VIEWER, // the graph material of render::ModelViewer
	};

	// Names one result slot. The three fields stay separate: a number computed from them can name two different slots.
	struct ShaderKey
	{
		ShaderRequester m_Requester = ShaderRequester::DIRECT;
		u64 m_Material = 0; // the requester's own material number
		u32 m_Part = 0; // which of the material's shaders (entry points)
	};

	struct ShaderRequest
	{
		ShaderKey m_Key{}; // requests with the same key and target supersede each other
		std::string m_Hlsl{};
		ShaderTarget m_Target = ShaderTarget::SPIRV;
		std::string m_EntryPoint = "PrismSwatchPS";
		std::string m_Profile = "ps_6_0";
	};

	struct ShaderResult
	{
		ShaderState m_State = ShaderState::NONE;
		std::vector<u8> m_Blob{}; // last good DXIL or SPIR-V (empty if none yet)
		u64 m_Hash = 0; // content hash of the blob's request
		std::string m_Error{}; // DXC output of the latest failed compile
		bool m_IsFromCache = false;
		// wall time of the compile call alone (child process: start included), 0 for a cache hit
		f32 m_CompileMilliseconds = 0.0f;
		u64 m_Revision = 0; // ShaderStatus::m_Revision of this result
	};

	// ShaderResult without its blob and error text: what a poll needs to see whether anything happened.
	struct ShaderStatus
	{
		ShaderState m_State = ShaderState::NONE;
		u64 m_Hash = 0; // ShaderResult::m_Hash
		// Changes every time the result changes, and no two results of one service share a value; 0 = never submitted.
		u64 m_Revision = 0;
	};

	META_STRUCT(inspect)

	struct ShaderServiceDesc
	{
		META_PROPERTY(tooltip = "Folder of the on-disk shader cache, empty = memory cache only")
		// empty: memory cache only. UTF-8 on every platform, so a Windows folder name may hold characters that the system code
		// page lacks.
		std::string m_CacheDirectory{};

		META_PROPERTY(tooltip = "Path of dxc, empty = search for it")
		std::string m_DXCPath{}; // empty: FindDXC()

		META_PROPERTY
		(
			tooltip = "Compile inside this process with dxcompiler (about twice as fast as starting dxc, "
					  "Docs/Benchmarks/Material.md); falls back to the dxc process when the library is not available"
		)
		bool m_UseInProcessCompiler = true;

		META_PROPERTY
		(
			tooltip =
				"Folder holding Microsoft's signing dxil.dll (FindDxilFolder()); empty = whatever the compiler finds itself"
		)
		std::string
			m_DxilFolder{}; // Direct3D 12 rejects unsigned DXIL; the process PATH is never edited, this folder is handed to the compiler

		META_PROPERTY
		(
			tooltip = "Folder of the program, where a release keeps its own dxcompiler.dll; used when dxc is not found"
		)
		std::string m_PackagedCompilerFolder{};
	};

	struct ShaderService;

	// DXC location: $PRISMLAB_DXC, $VULKAN_SDK/Bin/dxc(.exe), PATH. No install folder is searched: the Vulkan SDK installer sets VULKAN_SDK.
	// Empty when none is found (SPIR-V falls back to glslang if built; DXIL compiles fail). A DXC built without SPIR-V, such as
	// the Windows SDK's, is used for DXIL alone: its SPIR-V compiles fall back to glslang too.
	std::string FindDXC();

	// Folder with the Windows SDK's dxil.dll, which signs DXIL (the Vulkan SDK's dxc has none, and Direct3D 12 rejects unsigned DXIL).
	// Looks at $WindowsSdkDir, then the Windows Kits install root in the registry, then Program Files (x86). Empty when not found
	// and on other platforms. The application calls it once and passes the result in ShaderServiceDesc::m_DxilFolder.
	std::string FindDxilFolder();

	// Compiles run on the blocking lane of `jobSystem` (jobs::SubmitBlocking; its m_BlockingThreadCount is the number of
	// compiles at the same time). The system must outlive the service. Null: each compile runs on the thread that submits it.
	ShaderService* ShaderServiceCreate(const ShaderServiceDesc& desc, jobs::JobSystem* jobSystem);

	// Requests cancellation and waits for submitted jobs; accepts null. Callers must stop using the service before destruction.
	void ShaderServiceDestroy(ShaderService* service);
	// Optional read-only packaged cache reader. Set before submitting requests.
	using PackagedShaderReader = bool (*)(const char* name, std::vector<u8>& data);
	void SetPackagedShaderReader(ShaderService& service, PackagedShaderReader reader);

	// The returned reference is owned by the service and expires when it is destroyed.
	const std::string& DXCPath(const ShaderService& service);

	// True when this service compiles in this process (m_UseInProcessCompiler was set and the library loaded); an explanation
	// in `reason` (optional) when it was asked for and could not be loaded.
	bool IsInProcess(const ShaderService& service, std::string* reason = nullptr);

	// Compiler instances the in-process path created: one per thread that has compiled, kept until the service is destroyed
	// (with a job system at most its blocking threads; without one, one per calling thread).
	u32 InProcessInstanceCount(const ShaderService& service);

	// Wall time of `dxc -?` (process start, library load, print help, exit) in milliseconds; negative when it cannot run.
	// Splits a child-process compile into start-up cost and compile time (benchmark).
	double MeasureDXCStartup(const std::string& dxcPath);

	// Content hash of everything that determines the output: the compiler identity, in process or child process,
	// target, for DXIL the signing dxil.dll (size and content hash; m_DxilFolder, else beside dxc), profile, entry, HLSL.
	u64 ShaderHash(const ShaderService& service, const ShaderRequest& request);

	// Queues a compile (returns at once). A cache hit completes immediately.
	// With no job system, or when the blocking queue is full (jobs::DEFAULT_BLOCKING_QUEUE_CAPACITY),
	// the compile runs on the calling thread before this returns: a caller on the UI thread must expect that stall.
	void SubmitShader(ShaderService& service, const ShaderRequest& request);

	// Copies the whole result, blob and error text included; false (and an empty result) for a key never submitted.
	bool QueryShader(const ShaderService& service, const ShaderKey& key, ShaderTarget target, ShaderResult* out);

	// The same lookup under the same lock, copying only the state, hash and revision (no allocation): for per-frame polls.
	[[nodiscard]] ShaderStatus QueryShaderStatus(const ShaderService& service, const ShaderKey& key, ShaderTarget target);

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
} // namespace material
