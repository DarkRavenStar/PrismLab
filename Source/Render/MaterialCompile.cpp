// Source/Render/MaterialCompile.cpp

#include "MaterialCompile.h"

#include <algorithm>

#include "Core/Assert.h"

namespace
{
	material::ShaderKey PartKey(const render::MaterialCompile& compile, u32 part)
	{
		const material::ShaderKey key =
		{
			.m_Requester = compile.m_Requester,
			.m_Material = compile.m_Material,
			.m_Part = part,
		};

		return key;
	}

	void TakePendingParameters(render::MaterialCompile& compile)
	{
		if (!compile.m_HasPendingParameters)
		{
			return;
		}

		compile.m_Parameters = compile.m_PendingParameters;
		compile.m_ParameterPlaces = compile.m_PendingParameterPlaces;
		compile.m_HasPendingParameters = false;
	}

	// Copies the message of a failed part when it is a newer one than the one already shown.
	void RefreshFailedError(render::MaterialCompile& compile, u32 failedPart)
	{
		material::ShaderResult failed;
		material::QueryShader(*compile.m_Service, PartKey(compile, failedPart), compile.m_Target, &failed);

		if (failed.m_State == material::ShaderState::FAILED)
		{
			compile.m_Error = std::move(failed.m_Error);
			compile.m_ErrorRevision = failed.m_Revision;
		}
	}
} // namespace

namespace render
{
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
		core::Allocator allocator
	)
	{
		core::Array<f32> packedParameters(allocator);

		if (!material::PackParameterBlock(parameterPlaces, parameters, packedParameters))
		{
			SetMaterialCompileFailure(compile, "could not allocate material parameter block");

			return;
		}

		compile.m_Service = &service;
		compile.m_Requester = requester;
		compile.m_Material = materialNumber;
		compile.m_Target = target;
		compile.m_PartCount = static_cast<u32>(std::min<size_t>(parts.size(), MAX_MATERIAL_COMPILE_PARTS));

		compile.m_ErrorRevision = 0; // revisions are per service
		compile.m_PendingParameterPlaces.assign(parameterPlaces.begin(), parameterPlaces.end());
		compile.m_PendingParameters.assign(packedParameters.begin(), packedParameters.end());
		compile.m_HasPendingParameters = true;

		if (!compile.m_HasBuilt)
		{
			TakePendingParameters(compile); // nothing draws with an older layout yet
		}

		for (u32 part = 0; part < compile.m_PartCount; ++part)
		{
			const material::ShaderRequest request =
			{
				.m_Key = PartKey(compile, part),
				.m_Hlsl = hlsl,
				.m_Target = target,
				.m_EntryPoint = parts[part].m_EntryPoint,
				.m_Profile = parts[part].m_Profile,
			};

			material::SubmitShader(service, request);
		}

		compile.m_State = MaterialProgramState::COMPILING;
	}

	void SetMaterialCompileFailure(MaterialCompile& compile, const char* error)
	{
		// This is the newest request: an older submit that is still compiling is not followed any more, or its result would
		// replace the failure (and be built) as if it were the answer.
		compile.m_Service = nullptr;
		compile.m_HasPendingParameters = false;
		compile.m_State = MaterialProgramState::FAILED;
		compile.m_Error = error;
	}

	bool PollMaterialCompile(MaterialCompile& compile)
	{
		if (compile.m_Service == nullptr || compile.m_State == MaterialProgramState::EMPTY)
		{
			return false;
		}

		// This runs every frame, so it reads states and hashes only; blobs and error text are copied when they are new.
		material::ShaderStatus statuses[MAX_MATERIAL_COMPILE_PARTS];
		bool isCompiling = false;
		bool isEveryPartReady = true;
		u32 failedPart = compile.m_PartCount; // the last failed part: its message is the one shown

		for (u32 part = 0; part < compile.m_PartCount; ++part)
		{
			statuses[part] = material::QueryShaderStatus(*compile.m_Service, PartKey(compile, part), compile.m_Target);

			isCompiling |= statuses[part].m_State == material::ShaderState::COMPILING;
			isEveryPartReady &= statuses[part].m_State == material::ShaderState::READY;

			if (statuses[part].m_State == material::ShaderState::FAILED)
			{
				failedPart = part;
			}
		}

		const bool hasFailed = failedPart != compile.m_PartCount;

		if (hasFailed && statuses[failedPart].m_Revision != compile.m_ErrorRevision)
		{
			RefreshFailedError(compile, failedPart);
		}

		if (isCompiling)
		{
			compile.m_State = MaterialProgramState::COMPILING;

			return false;
		}

		if (hasFailed)
		{
			// what is in use (last known good) stays
			compile.m_State = MaterialProgramState::FAILED;

			return false;
		}

		if (!isEveryPartReady)
		{
			return false; // a part the service does not know: nothing to report
		}

		bool isInUse = compile.m_HasBuilt;
		bool isKnownToFail = compile.m_HasFailedBuild;

		for (u32 part = 0; part < compile.m_PartCount; ++part)
		{
			isInUse &= statuses[part].m_Hash == compile.m_BuiltHashes[part];
			isKnownToFail &= statuses[part].m_Hash == compile.m_FailedHashes[part];
		}

		if (isInUse)
		{
			// the same text submitted again, perhaps with other values
			TakePendingParameters(compile);

			compile.m_Error.clear();
			compile.m_State = MaterialProgramState::READY;

			return false;
		}

		if (isKnownToFail)
		{
			compile.m_Error = compile.m_BuildError;

			compile.m_State = MaterialProgramState::FAILED;

			return false;
		}

		for (u32 part = 0; part < compile.m_PartCount; ++part)
		{
			compile.m_PolledRevisions[part] = statuses[part].m_Revision;
		}

		return true;
	}

	bool CopyMaterialCompileResults(const MaterialCompile& compile, std::span<material::ShaderResult> results)
	{
		CORE_ASSERT(results.size() >= compile.m_PartCount);

		for (u32 part = 0; part < compile.m_PartCount; ++part)
		{
			const bool wasQueried =
				material::QueryShader(*compile.m_Service, PartKey(compile, part), compile.m_Target, &results[part]);

			if (!wasQueried)
			{
				return false;
			}

			const bool isRevisionStale = results[part].m_Revision != compile.m_PolledRevisions[part];

			if (isRevisionStale)
			{
				return false;
			}
		}

		return true;
	}

	void FinishMaterialCompile
	(
		MaterialCompile& compile,
		std::span<const material::ShaderResult> results,
		bool isBuilt,
		const char* buildError
	)
	{
		CORE_ASSERT(results.size() >= compile.m_PartCount);
		u64* const hashes = isBuilt ? compile.m_BuiltHashes : compile.m_FailedHashes;

		for (u32 part = 0; part < MAX_MATERIAL_COMPILE_PARTS; ++part)
		{
			hashes[part] = part < compile.m_PartCount ? results[part].m_Hash : 0;
		}

		if (!isBuilt)
		{
			compile.m_HasFailedBuild = true;
			compile.m_BuildError = buildError;
			compile.m_Error = buildError;
			compile.m_State = MaterialProgramState::FAILED;

			return;
		}

		compile.m_HasBuilt = true;
		compile.m_HasFailedBuild = false;
		TakePendingParameters(compile); // the new shaders read the new layout
		compile.m_Error.clear();
		compile.m_State = MaterialProgramState::READY;
	}

	void SetMaterialCompileParameter(MaterialCompile& compile, u32 slot, const material::Vec4& value)
	{
		// While a newer submit waits, `slot` counts in its layout: in the block in use it can be another value.
		const bool isSlotInUse = slot < compile.m_ParameterPlaces.size();

		if (!compile.m_HasPendingParameters && isSlotInUse)
		{
			material::WriteParameter(compile.m_Parameters, compile.m_ParameterPlaces[slot], value);
		}

		if (slot < compile.m_PendingParameterPlaces.size())
		{
			material::WriteParameter(compile.m_PendingParameters, compile.m_PendingParameterPlaces[slot], value);
		}
	}
} // namespace render
