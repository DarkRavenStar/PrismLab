// Source/Render/Tests/RenderDocCaptureTests.cpp
// Host-free tests of RenderDocCapture.h: without RenderDoc the capture switch is a no-op. No device, no window, no RenderDoc
// needed (the library is looked up by a name that does not exist).

#include <cstring>

#include "doctest/doctest.h"

#include "Render/RenderDocCapture.h"

namespace
{
	constexpr const char* MISSING_LIBRARY = "prismlab_no_such_renderdoc_library";
} // namespace

TEST_CASE("ACaptureThatWasNeverOpenedDoesNothing")
{
	render::RenderDocCapture capture;

	CHECK_FALSE(render::IsRenderDocOpen(capture));
	render::BeginRenderDocFrame(capture);
	CHECK_FALSE(capture.m_IsCapturing);
	CHECK_FALSE(render::EndRenderDocFrame(capture));
	CHECK(capture.m_CaptureCount == 0);
	CHECK(capture.m_LastPath[0] == '\0');
}

TEST_CASE("AMissingLibraryLeavesTheCaptureClosedAndEveryCallANoOp")
{
	render::RenderDocCapture capture;

	CHECK
	(
		render::OpenRenderDocCapture(capture, MISSING_LIBRARY, "unused_capture_prefix") ==
		render::RenderDocStatus::LIBRARY_NOT_FOUND
	);

	CHECK_FALSE(render::IsRenderDocOpen(capture));
	CHECK(capture.m_Api == nullptr);

	render::BeginRenderDocFrame(capture);
	CHECK_FALSE(capture.m_IsCapturing);
	CHECK_FALSE(render::EndRenderDocFrame(capture));
	CHECK(capture.m_CaptureCount == 0);
}

TEST_CASE("AFailedOpenClosesACaptureThatWasOpenBefore")
{
	render::RenderDocCapture capture;
	// a state as an earlier successful open leaves it, without needing RenderDoc: only the fields a caller can see
	capture.m_CaptureCount = 3;
	std::strcpy(capture.m_LastPath, "old.rdc");

	CHECK(render::OpenRenderDocCapture(capture, MISSING_LIBRARY, nullptr) != render::RenderDocStatus::OK);
	CHECK(capture.m_Api == nullptr);
	CHECK(capture.m_CaptureCount == 0);
	CHECK(capture.m_LastPath[0] == '\0');
}

TEST_CASE("EveryStatusHasADistinctReadableName")
{
	const render::RenderDocStatus statuses[] =
	{
		render::RenderDocStatus::OK,
		render::RenderDocStatus::LIBRARY_NOT_FOUND,
		render::RenderDocStatus::ENTRY_POINT_NOT_FOUND,
		render::RenderDocStatus::API_NOT_SUPPORTED,
	};

	for (const render::RenderDocStatus first : statuses)
	{
		CHECK(std::strlen(render::GetRenderDocStatusName(first)) > 0);

		for (const render::RenderDocStatus second : statuses)
		{
			if (first != second)
			{
				CHECK(std::strcmp(render::GetRenderDocStatusName(first), render::GetRenderDocStatusName(second)) != 0);
			}
		}
	}

	CHECK(std::strlen(render::DefaultRenderDocLibraryName()) > 0);
}
