// engine/profile/tests/ProfileTests.cpp
// Writes a Chrome-trace file with zones, a frame mark and a plot, then checks the JSON text.
#include <cstdio>
#include <cstring>
#include <string>

#include <profile/Profile.h>
#include <test/TestFramework.h>

namespace
{
std::string ReadFileContents(const char* path)
{
    std::string text;
    if (std::FILE* file = std::fopen(path, "rb"))
    {
        char buffer[512];
        std::size_t readSize;
        while ((readSize = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
        {
            text.append(buffer, readSize);
        }
        std::fclose(file);
    }
    return text;
}

void Work()
{
    PROFILE_ZONE("Work");
}
}  // namespace

TEST_CASE(ProfileWritesChromeTrace)
{
    const char* path = "engine_profile_test_trace.json";
    TEST_REQUIRE(profile::BeginCapture(path, 64));
    TEST_CHECK(profile::IsCapturing());
    {
        PROFILE_ZONE("Outer");
        Work();
        PROFILE_PLOT("Items", 12);
        PROFILE_FRAME();
    }
    TEST_REQUIRE(profile::EndCapture());
    TEST_CHECK(!profile::IsCapturing());
    const std::string json = ReadFileContents(path);
    std::remove(path);
    TEST_CHECK(json.find("\"traceEvents\"") != std::string::npos);
    TEST_CHECK(json.find("\"name\":\"Outer\",\"ph\":\"X\"") != std::string::npos);
    TEST_CHECK(json.find("\"name\":\"Work\",\"ph\":\"X\"") != std::string::npos);
    TEST_CHECK(json.find("\"name\":\"Items\",\"ph\":\"C\"") != std::string::npos);
    TEST_CHECK(json.find("\"ph\":\"i\"") != std::string::npos);
}

TEST_CASE(ProfileDropsWhenFullAndIdleIsFree)
{
    {
        PROFILE_ZONE("NotRecorded");  // inactive: nothing happens
    }
    TEST_CHECK(!profile::EndCapture());
    TEST_REQUIRE(profile::BeginCapture("engine_profile_test_full.json", 2));
    for (int i = 0; i < 5; ++i)
    {
        PROFILE_ZONE("Spin");
    }
    TEST_CHECK(profile::DroppedEventCount() == 3);
    TEST_CHECK(profile::EndCapture());
    std::remove("engine_profile_test_full.json");
}

// Known durations in, exact numbers out; the same name in a second array must merge with the first.
TEST_CASE(ProfileSummarizesZonesPerName)
{
    const char* path = "engine_profile_test_summary.json";
    TEST_REQUIRE(profile::BeginCapture(path, 256));
    constexpr u64 SHORT_DURATIONS[] = { 7, 1, 3, 9, 5 };
    for (u64 duration : SHORT_DURATIONS)
    {
        profile::RecordZone("Short", 100, duration);
    }
    profile::RecordZone("Long", 100, 1000);
    profile::RecordZone("Long", 100, 2000);
    static const char anotherShortName[] = "Short";
    profile::RecordZone(anotherShortName, 100, 11);
    PROFILE_PLOT("NotAZone", 3);
    PROFILE_FRAME();

    profile::ZoneSummary lines[4];
    const u32 nameCount = profile::SummarizeZones(lines, 4);
    TEST_REQUIRE(nameCount == 2);
    TEST_CHECK(std::strcmp(lines[0].m_Name, "Long") == 0);  // most total time first
    TEST_CHECK(lines[0].m_Count == 2);
    TEST_CHECK(lines[0].m_TotalMicroseconds == 3000);
    TEST_CHECK(lines[0].m_MinMicroseconds == 1000);
    TEST_CHECK(lines[0].m_MaxMicroseconds == 2000);
    TEST_CHECK(lines[0].m_MedianMicroseconds == 1000);  // lower middle of an even count
    TEST_CHECK(lines[0].m_P99Microseconds == 2000);
    TEST_CHECK(std::strcmp(lines[1].m_Name, "Short") == 0);
    TEST_CHECK(lines[1].m_Count == 6);
    TEST_CHECK(lines[1].m_TotalMicroseconds == 36);
    TEST_CHECK(lines[1].m_MinMicroseconds == 1);
    TEST_CHECK(lines[1].m_MedianMicroseconds == 5);
    TEST_CHECK(lines[1].m_P99Microseconds == 11);
    TEST_CHECK(lines[1].m_MaxMicroseconds == 11);

    profile::ZoneSummary oneLine;
    TEST_CHECK(profile::SummarizeZones(&oneLine, 1) == 2);  // the count of names, not of lines filled
    TEST_CHECK(std::strcmp(oneLine.m_Name, "Long") == 0);
    TEST_CHECK(profile::SummarizeZones(nullptr, 0) == 2);

    const char* summaryPath = "engine_profile_test_summary.txt";
    TEST_REQUIRE(profile::WriteZoneSummary(summaryPath));
    TEST_REQUIRE(profile::EndCapture());
    const std::string table = ReadFileContents(summaryPath);
    std::remove(summaryPath);
    std::remove(path);
    TEST_CHECK(table.find("Long\t2\t3000\t1000\t1000\t2000\t2000\n") != std::string::npos);
    TEST_CHECK(table.find("Short\t6\t36\t1\t5\t11\t11\n") != std::string::npos);
    TEST_CHECK(table.find("NotAZone") == std::string::npos);
    TEST_CHECK(profile::SummarizeZones(nullptr, 0) == 0);  // not capturing any more
}
