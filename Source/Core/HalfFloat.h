// Source/Core/HalfFloat.h
// IEEE half precision for data the GPU reads as 16-bit floats: half-float textures (IBL.h), packed vertices (PackedVertex.h)
// and the packed instance record (RenderTables.h InstancePackedGPU).

#pragma once

#include "Core/BasicTypes.h"

namespace core
{
	// Round to nearest even, saturates to infinity, flushes values below the smallest half to zero.
	u16 FloatToHalf(f32 value);
} // namespace core
