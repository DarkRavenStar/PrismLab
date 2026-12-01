// Source/Render/HalfFloat.h
// IEEE half precision for data the GPU reads as 16-bit floats: half-float textures (Ibl.h), packed vertices (PackedVertex.h)
// and the packed instance record (RenderTables.h InstancePackedGpu).
#pragma once

#include "Core/BasicTypes.h"

namespace render
{
	// Round to nearest even, saturates to infinity, flushes values below the smallest half to zero.
	u16 FloatToHalf(f32 value);
} // namespace render
