// Source/Render/IndexData.h
// The element type of an index buffer: which vertex counts fit 16-bit indices, and the bytes of an index list in either
// layout. Host-free.

#pragma once

#include <cstring>
#include <vector>

#include "Core/Assert.h"
#include "Core/BasicTypes.h"

namespace render
{
	enum class IndexType : u8
	{
		UINT16,
		UINT32,
	};

	// With primitive restart on (D3D12 strip cut value, Vulkan primitive restart) this 16-bit value cuts a strip
	// instead of naming a vertex. A 16-bit buffer never holds it, whatever the pipeline's topology.
	inline constexpr u32 RESTART_INDEX_16_BIT = 0xFFFFu;

	// The type for indices 0 .. vertexCount - 1: 16-bit up to 65535 vertices. With 65536 vertices the last index
	// would be the restart value.
	constexpr IndexType ChooseIndexType(size_t vertexCount)
	{
		return vertexCount <= RESTART_INDEX_16_BIT ? IndexType::UINT16 : IndexType::UINT32;
	}

	constexpr u32 IndexBytes(IndexType type)
	{
		return type == IndexType::UINT16 ? static_cast<u32>(sizeof(u16))
										 : static_cast<u32>(sizeof(u32));
	}

	// The buffer contents of `indices` in the layout of `type`. For UINT16 every index must be below the restart value;
	// ChooseIndexType guarantees it when the indices are in range of the vertex count it was given.
	inline std::vector<u8> PackIndices(const std::vector<u32>& indices, IndexType type)
	{
		std::vector<u8> bytes(indices.size() * IndexBytes(type));

		if (type == IndexType::UINT32)
		{
			if (!bytes.empty())
			{
				std::memcpy(bytes.data(), indices.data(), bytes.size());
			}

			return bytes;
		}

		for (size_t i = 0; i < indices.size(); ++i)
		{
			CORE_ASSERT(indices[i] < RESTART_INDEX_16_BIT);
			const u16 narrowIndex = static_cast<u16>(indices[i]);
			std::memcpy(bytes.data() + i * sizeof(u16), &narrowIndex, sizeof(u16));
		}

		return bytes;
	}
} // namespace render
