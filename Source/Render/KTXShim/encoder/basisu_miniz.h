// Source/Render/KTXShim/encoder/basisu_miniz.h
// Build glue for libktx: its zlib wrapper (ThirdParty/libktx/lib/miniz_wrapper.cpp) includes "Encoder/basisu_miniz.h" and
// expects the miniz functions in a namespace buminiz (Basis Universal's copy). PrismLab does not use Basis Universal, so this
// header maps those names onto the vendored miniz (ThirdParty/miniz). It is only on libktx's include path.

#pragma once

#include "miniz.h"

namespace buminiz
{
	using ::mz_compress2;
	using ::mz_compressBound;
	using ::mz_ulong;
	using ::mz_uncompress;
} // namespace buminiz
