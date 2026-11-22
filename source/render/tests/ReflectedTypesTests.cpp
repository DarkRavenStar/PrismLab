// source/render/tests/ReflectedTypesTests.cpp
// The renderer's settings and statistics types are in the application's registry: the inspector, the JSON files, the
// command line and the profile plots read them from there.
#include <string>

#include "doctest/doctest.h"

#include "reflect/Registry.h"
#include "render/Cull.h"
#include "render/Lights.h"
#include "render/RenderReflection.h"
#include "render/StressScene.h"
#include "render/framegraph/FrameGraph.h"

using namespace render;

TEST_CASE("RendererTypesAreRegisteredAndFinalize")
{
    reflect::Registry registry = reflect::MakeRegistry();
    REQUIRE(RegisterRenderReflection(registry));
    std::string errors;
    const bool isFinalized = reflect::FinalizeRegistry(registry, &errors);
    CHECK_MESSAGE(isFinalized, errors.c_str());
    REQUIRE(isFinalized);
    const reflect::TypeInfo* frameStats = reflect::FindType(registry, "render::FrameStats");
    const reflect::TypeInfo* graphStats = reflect::FindType(registry, "render::FrameGraphStats");
    const reflect::TypeInfo* stressDesc = reflect::FindType(registry, "render::StressDesc");
    const reflect::TypeInfo* shadow = reflect::FindType(registry, "render::ShadowSettings");
    REQUIRE((frameStats != nullptr && graphStats != nullptr && stressDesc != nullptr && shadow != nullptr));
    CHECK(reflect::FindField(*frameStats, "m_InstancesOccluded") != nullptr);  // every FrameStats member is a field: adding one needs no table edit
    CHECK(reflect::FindField(*frameStats, "m_CpuMs") != nullptr);
    const reflect::FieldInfo* cpu = reflect::FindField(*frameStats, "m_CpuMs");
    REQUIRE(cpu != nullptr);
    CHECK(reflect::FindAttribute(cpu->m_Attributes, cpu->m_AttributeCount, "plot") != nullptr);
    CHECK(reflect::FindAttribute(frameStats->m_Attributes, frameStats->m_AttributeCount, "stats") != nullptr);
    CHECK(reflect::FindField(*graphStats, "m_AttachmentBytes") != nullptr);
    CHECK(reflect::FindField(*stressDesc, "m_InstanceCount") != nullptr);
    const reflect::TypeInfo* iblDesc = reflect::FindType(registry, "render::IblDesc");
    REQUIRE(iblDesc != nullptr);
    CHECK((iblDesc->m_FieldCount == 5 && reflect::FindField(*iblDesc, "m_SpecularSampleCount") != nullptr));
}
