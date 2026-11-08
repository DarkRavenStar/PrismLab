// source/render/ktx_shim/encoder/basisu_miniz.h
// Build glue for libktx: its zlib wrapper (thirdparty/libktx/lib/miniz_wrapper.cpp) includes "encoder/basisu_miniz.h" and
// expects the miniz functions in a namespace buminiz (Basis Universal's copy). PrismLab does not use Basis Universal, so this
// header maps those names onto the vendored miniz (thirdparty/miniz). It is only on libktx's include path.
#pragma once

#include <miniz.h>

namespace buminiz
{
    using ::mz_compress2;
    using ::mz_compressBound;
    using ::mz_uncompress;
    using ::mz_ulong;
}  // namespace buminiz
