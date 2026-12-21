// Source/Render/IndexData.h
// The element type of an index buffer: which vertex counts fit 16-bit indices, and the bytes of an index list in either
// layout. Host-free.

#pragma once

#include <cstring>
#include <span>
#include <vector>

#include "Core/Array.h"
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

	// Fills `bytes` with `indices` in the layout of `type`; false (and `bytes` empty) when an index does not fit the layout:
	// for UINT16 every index must be below the restart value. ChooseIndexType guarantees it when the indices are in range of the
	// vertex count it was given, so a false answer means corrupt mesh data. Checked in release builds too: a truncated index
	// would silently draw the wrong vertex.
	inline bool TryPackIndices(const std::vector<u32>& indices, IndexType type, std::vector<u8>& bytes)
	{
		bytes.clear();

		if (type == IndexType::UINT32)
		{
			bytes.resize(indices.size() * IndexBytes(type));

			if (!bytes.empty())
			{
				std::memcpy(bytes.data(), indices.data(), bytes.size());
			}

			return true;
		}

		for (const u32 index : indices)
		{
			if (index >= RESTART_INDEX_16_BIT)
			{
				return false;
			}
		}

		bytes.resize(indices.size() * IndexBytes(type));

		for (size_t i = 0; i < indices.size(); ++i)
		{
			const u16 narrowIndex = static_cast<u16>(indices[i]);
			std::memcpy(bytes.data() + i * sizeof(u16), &narrowIndex, sizeof(u16));
		}

		return true;
	}

	// The buffer contents of `indices` in the layout of `type`; empty for an index list that does not fit it (see TryPackIndices,
	// which tells that apart from an empty list).
	inline std::vector<u8> PackIndices(const std::vector<u32>& indices, IndexType type)
	{
		std::vector<u8> bytes;
		MARK_UNUSED(TryPackIndices(indices, type, bytes));

		return bytes;
	}

	// True when every index is below the 16-bit restart value, so it can be stored in 16 bits.
	[[nodiscard]] inline bool AreIndicesBelowRestart(std::span<const u32> indices)
	{
		for (const u32 index : indices)
		{
			if (index >= RESTART_INDEX_16_BIT)
			{
				return false;
			}
		}

		return true;
	}

	// The same bytes as the vector version, into `bytes` (an array of the caller's allocator, replaced). False when an index
	// does not fit the 16-bit layout or when the allocator is out of memory; the array is then unchanged. Every byte of the
	// first `count` is written.
	[[nodiscard]] inline bool TryPackIndices(std::span<const u32> indices, IndexType type, core::Array<u8>& bytes)
	{
		if (type == IndexType::UINT16)
		{
			const bool isRangeValid = AreIndicesBelowRestart(indices);

			if (!isRangeValid)
			{
				return false;
			}
		}

		if (!core::SetCount(bytes, indices.size() * IndexBytes(type)))
		{
			return false;
		}

		if (type == IndexType::UINT32)
		{
			if (!indices.empty())
			{
				std::memcpy(bytes.m_Items, indices.data(), bytes.m_Count);
			}

			return true;
		}

		for (size_t i = 0; i < indices.size(); ++i)
		{
			const u16 narrowIndex = static_cast<u16>(indices[i]);
			std::memcpy(bytes.m_Items + i * sizeof(u16), &narrowIndex, sizeof(u16));
		}

		return true;
	}
} // namespace render
