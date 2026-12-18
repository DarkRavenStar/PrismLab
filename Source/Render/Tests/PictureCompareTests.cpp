// Source/Render/Tests/PictureCompareTests.cpp
// The picture comparison every GPU test uses: it must say "different" when a readback is empty or of another size.

#include <vector>

#include "doctest/doctest.h"

#include "GPUTestSupport.h"

namespace
{
	constexpr u32 TEST_PIXEL_COUNT = 4;
	constexpr u32 BAD_THRESHOLD = 2;
	constexpr u8 SAMPLE_VALUE = 100;

	std::vector<u8> MakePicture(u32 pixelCount, u8 value)
	{
		return std::vector<u8>(static_cast<size_t>(pixelCount) * 4, value);
	}
} // namespace

TEST_CASE("ComparePicturesAcceptsEqualPictures")
{
	const std::vector<u8> picture = MakePicture(TEST_PIXEL_COUNT, SAMPLE_VALUE);
	const render::gputest::PictureDifference difference = render::gputest::ComparePictures(picture, picture, BAD_THRESHOLD);

	CHECK(difference.m_Mean == 0.0);
	CHECK(difference.m_BadFraction == 0.0);
	CHECK(difference.m_MaxDifference == 0);
}

TEST_CASE("ComparePicturesCountsAChangedPixel")
{
	const std::vector<u8> first = MakePicture(TEST_PIXEL_COUNT, SAMPLE_VALUE);
	std::vector<u8> second = first;
	second[0] = static_cast<u8>(SAMPLE_VALUE + 10);
	const render::gputest::PictureDifference difference = render::gputest::ComparePictures(first, second, BAD_THRESHOLD);

	CHECK(difference.m_MaxDifference == 10);
	CHECK(difference.m_BadFraction == doctest::Approx(1.0 / TEST_PIXEL_COUNT));
}

TEST_CASE("ComparePicturesRefusesEmptyAndMismatchedPictures")
{
	const std::vector<u8> empty;
	const std::vector<u8> picture = MakePicture(TEST_PIXEL_COUNT, SAMPLE_VALUE);
	const std::vector<u8> shorter = MakePicture(TEST_PIXEL_COUNT - 1, SAMPLE_VALUE);

	for (const std::vector<u8>* other : { &empty, &shorter })
	{
		const render::gputest::PictureDifference difference = render::gputest::ComparePictures(picture, *other, BAD_THRESHOLD);

		CHECK(difference.m_BadFraction == 1.0);
		CHECK(difference.m_Mean == render::gputest::MAXIMUM_CHANNEL_DIFFERENCE);
		CHECK(difference.m_MaxDifference == 255);
	}

	const render::gputest::PictureDifference bothEmpty = render::gputest::ComparePictures(empty, empty, BAD_THRESHOLD);

	CHECK(bothEmpty.m_BadFraction == 1.0);
}
