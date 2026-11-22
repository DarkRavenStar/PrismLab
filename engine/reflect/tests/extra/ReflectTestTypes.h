// engine/reflect/tests/extra/ReflectTestTypes.h
// Same file name as ../ReflectTestTypes.h on purpose: metagen and metagen_target name both outputs after their
// include path (reflect_test_types.meta.cpp, extra_reflect_test_types.meta.cpp) instead of failing.
#pragma once

#include "core/BasicTypes.h"
#include "reflect/MetaTags.h"

namespace reflect_test::extra
{
META_STRUCT()
struct Tag
{
    u32 m_Id = 0;
};
} // namespace reflect_test::extra
