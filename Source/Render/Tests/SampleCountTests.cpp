// Source/Render/Tests/SampleCountTests.cpp
// Host-free tests of the multisample count rules (SampleCount.h): which counts exist, which one a view gets from the counts a
// device supports, and the values the --msaa option takes.

#include <initializer_list>

#include "doctest/doctest.h"

#include "Render/SampleCount.h"

namespace rg = render;

namespace
{
	// Supported-count masks as the devices report them (a count's bit is the count itself).
	constexpr u32 ONLY_SINGLE_SAMPLE = 1u;
	constexpr u32 UP_TO_FOUR_SAMPLES = 1u | 2u | 4u; // the Vulkan required limits
	constexpr u32 UP_TO_EIGHT_SAMPLES = 1u | 2u | 4u | 8u;
	constexpr u32 SINGLE_AND_FOUR = 1u | 4u; // a device that skips 2
	constexpr u32 MISSING_SINGLE_BIT = 4u; // never reported, but one sample stays possible
	constexpr u32 ABOVE_MAXIMUM = 16u;
} // namespace

TEST_CASE("OnlyPowersOfTwoUpToTheMaximumAreSampleCounts")
{
	CHECK(rg::IsValidSampleCount(1));
	CHECK(rg::IsValidSampleCount(2));
	CHECK(rg::IsValidSampleCount(4));
	CHECK(rg::IsValidSampleCount(rg::MAX_SAMPLE_COUNT));
	CHECK_FALSE(rg::IsValidSampleCount(0));
	CHECK_FALSE(rg::IsValidSampleCount(3));
	CHECK_FALSE(rg::IsValidSampleCount(6));
	CHECK_FALSE(rg::IsValidSampleCount(ABOVE_MAXIMUM));
}

TEST_CASE("TheDefaultViewCountIsOneEveryVulkanDeviceSupports")
{
	CHECK(rg::IsValidSampleCount(rg::DEFAULT_VIEW_SAMPLE_COUNT));
	CHECK(rg::ChooseSampleCount(rg::DEFAULT_VIEW_SAMPLE_COUNT, UP_TO_FOUR_SAMPLES) == rg::DEFAULT_VIEW_SAMPLE_COUNT);
}

TEST_CASE("ChooseSampleCountTakesTheLargestSupportedCountNotAboveTheRequest")
{
	CHECK(rg::ChooseSampleCount(4, UP_TO_EIGHT_SAMPLES) == 4);
	CHECK(rg::ChooseSampleCount(8, UP_TO_EIGHT_SAMPLES) == 8);
	CHECK(rg::ChooseSampleCount(8, UP_TO_FOUR_SAMPLES) == 4); // the device has fewer
	CHECK(rg::ChooseSampleCount(4, SINGLE_AND_FOUR) == 4);
	CHECK(rg::ChooseSampleCount(2, SINGLE_AND_FOUR) == 1); // 2 is missing: never rounded up to 4
	CHECK(rg::ChooseSampleCount(3, UP_TO_FOUR_SAMPLES) == 2); // between two counts: the lower one
	CHECK(rg::ChooseSampleCount(ABOVE_MAXIMUM, UP_TO_EIGHT_SAMPLES) == rg::MAX_SAMPLE_COUNT);
}

TEST_CASE("ChooseSampleCountFallsBackToOneSample")
{
	CHECK(rg::ChooseSampleCount(4, ONLY_SINGLE_SAMPLE) == rg::SINGLE_SAMPLE);
	CHECK(rg::ChooseSampleCount(0, UP_TO_EIGHT_SAMPLES) == rg::SINGLE_SAMPLE);
	CHECK(rg::ChooseSampleCount(1, UP_TO_EIGHT_SAMPLES) == rg::SINGLE_SAMPLE);
	CHECK(rg::ChooseSampleCount(2, 0u) == rg::SINGLE_SAMPLE);
	CHECK(rg::ChooseSampleCount(2, MISSING_SINGLE_BIT) == rg::SINGLE_SAMPLE);
}

TEST_CASE("ParseSampleCountTakesTheValuesOfTheMsaaOption")
{
	u32 count = 0;
	CHECK((rg::ParseSampleCount("1", count) && count == 1));
	CHECK((rg::ParseSampleCount("2", count) && count == 2));
	CHECK((rg::ParseSampleCount("4", count) && count == 4));
	CHECK((rg::ParseSampleCount("8", count) && count == 8));
}

TEST_CASE("ParseSampleCountRefusesEverythingElseAndKeepsTheCount")
{
	constexpr u32 KEPT = 4;
	u32 count = KEPT;

	for (const char* text : { "0", "3", "16", "-4", " 4", "4x", "", "four" })
	{
		CHECK_MESSAGE(!rg::ParseSampleCount(text, count), text);
		CHECK(count == KEPT);
	}

	CHECK_FALSE(rg::ParseSampleCount(nullptr, count));
	CHECK(count == KEPT);
}
