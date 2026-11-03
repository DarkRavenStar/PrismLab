// engine/profile/tests/ProfileTests.cpp
// Writes a Chrome-trace file with zones, a frame mark and a plot, then checks the JSON text.
#include <cstdio>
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
