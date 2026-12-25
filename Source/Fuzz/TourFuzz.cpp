// Source/Fuzz/TourFuzz.cpp
// --app.tour-path: any tour file. A tour that reads must write and read back, and play forward, back and forward again on
// a fresh document without a crash (a step may refuse with an error message).

#include <memory>
#include <string>
#include <string_view>

#include "Fuzz/EditorFuzzSupport.h"

#include "Editor/DocumentFile.h"
#include "Editor/Tour.h"

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::string_view text(reinterpret_cast<const char*>(data), size);
	editor::TourFile file;
	std::string error;

	if (!editor::ReadTourText(fuzz::EditorRegistry(), text, file, &error))
	{
		return 0;
	}

	const std::string written = editor::WriteTourText(fuzz::EditorRegistry(), file);
	editor::TourFile again;
	FUZZ_REQUIRE(editor::ReadTourText(fuzz::EditorRegistry(), written, again, &error), error + "\n" + written);
	FUZZ_REQUIRE(editor::WriteTourText(fuzz::EditorRegistry(), again) == written, "tour write, read, write differs");

	static const editor::DocumentFile emptyFile;
	const std::unique_ptr<editor::MaterialDocument> document = editor::BuildDocumentFromFile(emptyFile, "fuzzed", &error);
	FUZZ_REQUIRE(document != nullptr, error);
	editor::TourRun run;

	if (editor::StartTour(run, file, false) != editor::TourStatus::READY)
	{
		return 0;
	}

	editor::BeginTour(run, *document);

	for (u32 pass = 0; pass < 2; ++pass)
	{
		while (run.m_Status == editor::TourStatus::RUNNING)
		{
			if (!editor::TourNext(run, *document))
			{
				break;
			}

			document->Update();
		}

		while (editor::TourBack(run, *document))
		{
			document->Update();
		}
	}

	return 0;
}
