// Engine/Ui/Tests/UiReflectionTests.cpp
// The canvas statistics and the text types are in the registry, and the canvas statistics carry the plot tags the editor reads.
#include <string>

#include "doctest/doctest.h"

#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Ui/Canvas.h"
#include "Ui/UiReflection.h"

TEST_CASE("CanvasStatsAreReflectedAndPlotted")
{
    reflect::Registry registry = reflect::MakeRegistry();
    REQUIRE(ui::RegisterUiReflection(registry));
    std::string errors;
    REQUIRE(reflect::FinalizeRegistry(registry, &errors));
    const reflect::TypeInfo* stats = reflect::FindType(registry, "ui::CanvasStats");
    REQUIRE(stats != nullptr);
    CHECK(stats->m_FieldCount == 5);
    CHECK(reflect::FindType(registry, "ui::TextStyle") != nullptr);
    // Two fields carry `plot`: they become profile series; the other three do not.
    reflect::PlotNames names;
    ui::CanvasStats value;
    value.m_VisibleNodeCount = 7;
    value.m_CpuMilliseconds = 1.5f;
    CHECK(reflect::PlotStats(names, *stats, &value) == 2);
    CHECK(names.m_Names.size() == 2);
}
