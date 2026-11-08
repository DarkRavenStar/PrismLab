// engine/ui/tests/UiReflectionTests.cpp
// The canvas statistics and the text types are in the registry, and the canvas statistics carry the plot tags the editor reads.
#include <string>

#include <reflect/ProfileStats.h>
#include <reflect/Registry.h>
#include <test/TestFramework.h>
#include <ui/Canvas.h>
#include <ui/UiReflection.h>

TEST_CASE(CanvasStatsAreReflectedAndPlotted)
{
    reflect::Registry registry = reflect::MakeRegistry();
    TEST_REQUIRE(ui::RegisterUiReflection(registry));
    std::string errors;
    TEST_REQUIRE(reflect::FinalizeRegistry(registry, &errors));
    const reflect::TypeInfo* stats = reflect::FindType(registry, "ui::CanvasStats");
    TEST_REQUIRE(stats != nullptr);
    TEST_CHECK(stats->m_FieldCount == 5);
    TEST_CHECK(reflect::FindType(registry, "ui::TextStyle") != nullptr);
    // Two fields carry `plot`: they become profile series; the other three do not.
    reflect::PlotNames names;
    ui::CanvasStats value;
    value.m_VisibleNodeCount = 7;
    value.m_CpuMilliseconds = 1.5f;
    TEST_CHECK(reflect::PlotStats(names, *stats, &value) == 2);
    TEST_CHECK(names.m_Names.size() == 2);
}
