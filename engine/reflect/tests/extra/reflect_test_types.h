// engine/reflect/tests/extra/reflect_test_types.h
// Same file name as ../reflect_test_types.h on purpose: metagen and metagen_target name both outputs after their
// include path (reflect_test_types.meta.cpp, extra_reflect_test_types.meta.cpp) instead of failing.
#pragma once

#include <core/types.h>
#include <reflect/meta.h>

namespace rt::extra
{
META_STRUCT()
struct Tag
{
    u32 m_Id = 0;
};
} // namespace rt::extra
