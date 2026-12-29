// Source/Render/MaterialCompile.h
// The compile step of everything that turns material HLSL into GPU objects.
//
// Users:
//   - MaterialProgram and the graph material of ModelViewer.
//
// What it does:
//   - Submits the shaders ("parts") to material::ShaderService.
//   - Polls them without copying anything until there is news, then hands out the compiled blobs.
//   - Remembers a build that failed so it is not repeated every frame.
//   - Keeps the parameter block of the shaders in use apart from the block of the newest submit.
//   - The caller creates the GPU objects.
//
// USAGE:
//   render::MaterialCompile compile;
//   render::SubmitMaterialCompile(compile, service, material::ShaderRequester::MODEL_VIEWER, materialId, target, hlsl, parts,
//                                 parameters, parameterPlaces);
//   if (render::PollMaterialCompile(compile))                  // every frame, no blocking; true = new shaders to build from
//   {
//       material::ShaderResult results[PART_COUNT];
//       if (render::CopyMaterialCompileResults(compile, results))
//       {
//           const bool isBuilt = ...create shaders and pipelines from results[i].m_Blob, beside the ones in use...;
//           render::FinishMaterialCompile(compile, results, isBuilt, "pipeline creation failed");
//       }
//   }
//   compile.m_State, compile.m_Error, compile.m_Parameters     // what to show and what to bind

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Material/IR.h"
#include "Material/ShaderService.h"

namespace render
{
	enum class MaterialProgramState : u8
	{
		EMPTY, // nothing submitted
		COMPILING, // the latest submit is still compiling (a previous good pipeline, if any, stays in use)
		READY,
		FAILED, // the latest submit failed; m_Error says why, the previous good pipeline stays
	};

	inline constexpr u32 MAX_MATERIAL_COMPILE_PARTS = 4;

	// One shader of a material: an entry point of the submitted text and the profile it compiles with.
	struct MaterialCompilePart
	{
		const char* m_EntryPoint = nullptr;
		const char* m_Profile = nullptr;
	};

	struct MaterialCompile
	{
		// Of the submit being followed; null = none (before the first submit, and after SetMaterialCompileFailure).
		material::ShaderService* m_Service = nullptr;
		material::ShaderRequester m_Requester = material::ShaderRequester::DIRECT;
		material::ShaderTarget m_Target = material::ShaderTarget::SPIRV;
		u64 m_Material = 0; // the requester's material number (material::ShaderKey)
		u32 m_PartCount = 0;
		MaterialProgramState m_State = MaterialProgramState::EMPTY;
		// of the latest failure: the compiler's message, or the text given for a failed build
		std::string m_Error;
		// shader result m_Error was last copied from, so a poll copies the text once (0 = none)
		u64 m_ErrorRevision = 0;
		// Content hash (material::ShaderResult::m_Hash) of every part: of the set in use, and of the last set that could not
		// be built.
		u64 m_BuiltHashes[MAX_MATERIAL_COMPILE_PARTS] = {};
		u64 m_FailedHashes[MAX_MATERIAL_COMPILE_PARTS] = {};
		bool m_HasBuilt = false;
		bool m_HasFailedBuild = false;
		std::string m_BuildError; // of the set in m_FailedHashes
		// of the results the last poll reported as new
		u64 m_PolledRevisions[MAX_MATERIAL_COMPILE_PARTS] = {};
		std::vector<f32> m_Parameters; // the packed constant block that matches the shaders in use
		// where each slot sits in m_Parameters
		std::vector<material::ParameterPlace> m_ParameterPlaces;
		// the block of the newest submit, taken over when its shaders are in use
		std::vector<f32> m_PendingParameters;
		std::vector<material::ParameterPlace> m_PendingParameterPlaces; // of m_PendingParameters
		bool m_HasPendingParameters = false; // the newest submit's block has not been taken over
	};

	// Queues one compile per part (returns at once). `parameters` holds one value per slot and `parameterPlaces` says where
	// `hlsl` reads each. Until something has been built, they are in use at once.
	void SubmitMaterialCompile
	(
		MaterialCompile& compile,
		material::ShaderService& service,
		material::ShaderRequester requester,
		u64 materialNumber,
		material::ShaderTarget target,
		const std::string& hlsl,
		std::span<const MaterialCompilePart> parts,
		const std::vector<material::Vec4>& parameters,
		std::span<const material::ParameterPlace> parameterPlaces,
		core::Allocator allocator = core::HeapAllocator()
	);

	// The caller could not put together the text to submit: FAILED with this message, what is in use stays. Results of an
	// earlier submit are no longer taken; the next submit is followed again.
	void SetMaterialCompileFailure(MaterialCompile& compile, const char* error);

	// Updates the state from the service without blocking. True when every part has compiled to something that is neither in
	// use nor known to fail: the caller then copies the results, builds from them and calls FinishMaterialCompile.
	bool PollMaterialCompile(MaterialCompile& compile);

	// The results of all parts, in the order they were submitted (`results` holds at least m_PartCount). False when one of
	// them changed since the poll: the next poll starts over.
	bool CopyMaterialCompileResults(const MaterialCompile& compile, std::span<material::ShaderResult> results);

	// Records how building from `results` went. Built: they are what is in use now, with the parameters of the newest submit.
	// Not built: FAILED with `buildError`, and the same shaders are not offered again.
	void FinishMaterialCompile
	(
		MaterialCompile& compile,
		std::span<const material::ShaderResult> results,
		bool isBuilt,
		const char* buildError
	);

	// A value edit, no recompile: written into the block in use and into the pending one, each at its own places.
	void SetMaterialCompileParameter(MaterialCompile& compile, u32 slot, const material::Vec4& value);
} // namespace render
