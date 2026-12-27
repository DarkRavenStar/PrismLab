// Source/Material/ShaderCache.cpp
// Portable shader cache: explicitly encoded header and checksum, independent of host byte order.

#include "Material/ShaderCache.h"

#include <cstdio>

#include "Core/Hash.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

namespace
{
	constexpr u64 CACHE_VERSION = 1;
	constexpr size_t HEADER_SIZE = 32;

	void Put64(std::vector<u8>& data, u64 value)
	{
		for (u32 i = 0; i < 8; ++i)
		{
			data.push_back(static_cast<u8>(value >> (i * 8)));
		}
	}

	u64 Get64(std::span<const u8> data, size_t offset)
	{
		u64 value = 0;

		for (u32 i = 0; i < 8; ++i)
		{
			value |= static_cast<u64>(data[offset + i]) << (i * 8);
		}

		return value;
	}
} // namespace

namespace material
{
	u64 PortableShaderHash(const ShaderRequest& request)
	{
		// These are the fixed options shared by both DXC paths. Change this key when those paths change.
		u64 hash = core::Fnv1a64("-HV 2021;SPIRV=-spirv -fspv-target-env=vulkan1.1");
		hash = core::Fnv1a64Number(CACHE_VERSION, hash);
		hash = core::Fnv1a64Number(static_cast<u64>(request.m_Target), hash);
		hash = core::HashBytes64(request.m_Profile.data(), request.m_Profile.size(), hash);
		hash = core::HashBytes64(request.m_EntryPoint.data(), request.m_EntryPoint.size(), hash);

		return core::HashBytes64(request.m_Hlsl.data(), request.m_Hlsl.size(), hash);
	}

	std::string PortableShaderCacheName(const ShaderRequest& request)
	{
		char name[32];
		std::snprintf(name, sizeof name, "%016llx.bin", static_cast<unsigned long long>(PortableShaderHash(request)));

		return name;
	}

	bool EncodePortableShader(const ShaderRequest& request, std::span<const u8> blob, std::vector<u8>& data)
	{
		data.clear();

		if (blob.empty())
		{
			return false;
		}

		Put64(data, CACHE_VERSION);
		Put64(data, PortableShaderHash(request));
		Put64(data, blob.size());
		Put64(data, core::HashBytes64(blob.data(), blob.size()));
		data.insert(data.end(), blob.begin(), blob.end());

		return true;
	}

	bool DecodePortableShader(const ShaderRequest& request, std::span<const u8> data, std::vector<u8>& blob)
	{
		blob.clear();

		if (data.size() <= HEADER_SIZE)
		{
			return false;
		}

		if (Get64(data, 0) != CACHE_VERSION)
		{
			return false;
		}

		const u64 expectedHash = PortableShaderHash(request);

		if (Get64(data, 8) != expectedHash)
		{
			return false;
		}

		const size_t payloadSize = data.size() - HEADER_SIZE;

		if (Get64(data, 16) != payloadSize)
		{
			return false;
		}

		const u64 payloadHash = core::HashBytes64(data.data() + HEADER_SIZE, payloadSize);

		if (Get64(data, 24) != payloadHash)
		{
			return false;
		}

		blob.assign(data.begin() + HEADER_SIZE, data.end());

		return true;
	}

	bool StorePortableShader(const char* directory, const ShaderRequest& request, std::span<const u8> blob)
	{
		std::vector<u8> data;
		const std::string path = std::string(directory) + "/" + PortableShaderCacheName(request);

		const bool isEncoded = EncodePortableShader(request, blob, data);

		if (!isEncoded)
		{
			return false;
		}

		const platform::PlatformStatus writeStatus =
			platform::WriteFileAtomically(path.c_str(), data, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		return writeStatus == platform::PlatformStatus::OK;
	}

	bool LoadPortableShader(const char* directory, const ShaderRequest& request, std::vector<u8>& blob)
	{
		std::vector<u8> data;
		const std::string path = std::string(directory) + "/" + PortableShaderCacheName(request);

		if (platform::ReadWholeFile(path.c_str(), data, MAXIMUM_SHADER_CACHE_FILE_BYTES) != platform::PlatformStatus::OK)
		{
			blob.clear();

			return false;
		}

		return DecodePortableShader(request, data, blob);
	}
} // namespace material
