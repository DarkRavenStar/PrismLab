// Source/Render/Vulkan/VulkanSpirv.h
// The checks a SPIR-V blob and an entry-point name must pass before the Vulkan backend hands them to the driver, as pure
// functions so a test can pin them without a GPU. A truncated or wrong file (SPIR-V comes from files on disk) is an explicit
// error value here instead of invalid usage of vkCreateShaderModule.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "Core/BasicTypes.h"

namespace render::vulkan
{
	// First word of every SPIR-V module (in the module's own byte order, which is the host's for the blobs we compile).
	inline constexpr u32 SPIRV_MAGIC_NUMBER = 0x07230203u;

	// Header: magic, version, generator, id bound, schema (five words); a module without one instruction is not a shader.
	inline constexpr u64 SPIRV_HEADER_BYTES = 5 * sizeof(u32);

	// VulkanShader::m_EntryPoint holds 64 bytes including the terminator.
	inline constexpr size_t MAX_ENTRY_POINT_LENGTH = 63;

	// True for a blob that vkCreateShaderModule may read: 4-byte aligned, a whole number of words, at least the header and one
	// word more, and starting with the SPIR-V magic number.
	inline bool IsPlausibleSpirvModule(const void* data, u64 size)
	{
		const bool hasWholeWords = size % sizeof(u32) == 0 && size > SPIRV_HEADER_BYTES;

		if (data == nullptr || !hasWholeWords)
		{
			return false;
		}

		const bool isAligned = reinterpret_cast<std::uintptr_t>(data) % alignof(u32) == 0;

		if (!isAligned)
		{
			return false;
		}

		u32 magic = 0;
		std::memcpy(&magic, data, sizeof magic);

		return magic == SPIRV_MAGIC_NUMBER;
	}

	// True for a name that fits the backend's fixed buffer without being cut.
	inline bool IsValidEntryPointName(const char* name)
	{
		if (name == nullptr || name[0] == '\0')
		{
			return false;
		}

		return std::strlen(name) <= MAX_ENTRY_POINT_LENGTH;
	}
} // namespace render::vulkan
