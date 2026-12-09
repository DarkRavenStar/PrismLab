// Source/Render/BufferGrowth.h
// GrowBuffer: the device side of buffer growth. The capacity rule and the result enum are device-free and live in
// Core/BufferGrowth.h (core::BufferGrowth, core::ComputeGrownCapacity); this header only adds the call that creates the buffer.

#pragma once

#include "Device.h"

#include "Core/BasicTypes.h"
#include "Core/BufferGrowth.h"

namespace render
{
	// Makes `handle` a buffer of at least `bytes` bytes; `capacityBytes` is its current size (0 for none).
	core::BufferGrowth GrowBuffer
	(
		Device& device,
		BufferHandle& handle,
		u32& capacityBytes,
		u64 bytes,
		u32 usage,
		const char* name
	);
} // namespace render
