// engine/profile/tests/profile_tests.cpp
// Writes a Chrome-trace file with zones, a frame mark and a plot, then checks the JSON text.
#include <cstdio>
#include <string>

#include <profile/profile.h>
#include <test/test.h>

namespace
{
std::string ReadFile(const char* path)
{
    std::string text;
    if (std::FILE* file = std::fopen(path, "rb"))
    {
        char buffer[512];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
        {
            text.append(buffer, n);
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
    TEST_REQUIRE(profile::Begin(path, 64));
    TEST_CHECK(profile::IsActive());
    {
        PROFILE_ZONE("Outer");
        Work();
        PROFILE_PLOT("Items", 12);
        PROFILE_FRAME();
    }
    TEST_REQUIRE(profile::End());
    TEST_CHECK(!profile::IsActive());
    const std::string json = ReadFile(path);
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
    TEST_CHECK(!profile::End());
    TEST_REQUIRE(profile::Begin("engine_profile_test_full.json", 2));
    for (int i = 0; i < 5; ++i)
    {
        PROFILE_ZONE("Spin");
    }
    TEST_CHECK(profile::DroppedEvents() == 3);
    TEST_CHECK(profile::End());
    std::remove("engine_profile_test_full.json");
}
