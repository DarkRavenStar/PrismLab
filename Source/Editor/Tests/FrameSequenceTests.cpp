// Source/Editor/Tests/FrameSequenceTests.cpp
// The parallel PNG sequence writer of --tour-frames and --selftest-frames (FrameSequence.h): every numbered file is
// written, the repeated copies hold the same picture, the alpha is dropped, and the job path matches the inline one.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"

#include "Editor/FrameSequence.h"
#include "Editor/Screenshot.h"
#include "Jobs/JobSystem.h"

TEST_CASE("FrameSequenceFailureSurvivesLazyInitialization")
{
	editor::FrameSequenceWriter writer;
	CHECK_FALSE(editor::QueueSequenceFrame(writer, nullptr, "", 1, 1));
	SDL_Surface* surface = SDL_CreateSurface(1, 1, SDL_PIXELFORMAT_RGBA32);
	REQUIRE(surface != nullptr);
	CHECK_FALSE(editor::QueueSequenceSurface(writer, surface, "frame_sequence_failure_", 1, 1));
	CHECK_FALSE(editor::FinishFrameSequence(writer));
}

namespace
{
	constexpr int PICTURE_WIDTH = 64;
	constexpr int PICTURE_HEIGHT = 32;
	constexpr u32 PICTURE_COUNT = 40; // more than the ring holds, so slots are reused
	constexpr u32 COPIES_PER_PICTURE = 3;
	constexpr u32 TEST_WORKER_COUNT = 4;
	constexpr u8 HALF_ALPHA = 128;
	// The pixel read back from every written file: its green and blue channels hold its own x and y (see MakePicture).
	constexpr int PROBE_X = 7;
	constexpr int PROBE_Y = 5;

	// A picture whose red channel names it (picture index) and whose alpha is not opaque (the writer drops it).
	SDL_Surface* MakePicture(u32 index)
	{
		SDL_Surface* surface = SDL_CreateSurface(PICTURE_WIDTH, PICTURE_HEIGHT, SDL_PIXELFORMAT_RGBA32);

		REQUIRE(surface != nullptr);

		for (int y = 0; y < PICTURE_HEIGHT; ++y)
		{
			u8* row = static_cast<u8*>(surface->pixels) + y * surface->pitch;

			for (int x = 0; x < PICTURE_WIDTH; ++x)
			{
				row[x * 4 + 0] = static_cast<u8>(index);
				row[x * 4 + 1] = static_cast<u8>(x);
				row[x * 4 + 2] = static_cast<u8>(y);
				row[x * 4 + 3] = HALF_ALPHA;
			}
		}

		return surface;
	}

	std::string FramePath(const std::string& prefix, u32 number)
	{
		char name[32];
		std::snprintf(name, sizeof(name), "%06u.png", number);

		return prefix + name;
	}

	// Writes PICTURE_COUNT pictures, COPIES_PER_PICTURE files each, and checks every file.
	void WriteAndCheckSequence(jobs::JobSystem* jobs, const char* folderName)
	{
		const std::filesystem::path folder = std::filesystem::temp_directory_path() / folderName;
		std::filesystem::remove_all(folder);
		std::filesystem::create_directories(folder);
		const std::string prefix = (folder / "frame_").string();

		editor::FrameSequenceWriter writer;
		editor::InitializeFrameSequenceWriter(writer, jobs);

		for (u32 picture = 0; picture < PICTURE_COUNT; ++picture)
		{
			REQUIRE(editor::QueueSequenceSurface
			(
				writer,
				MakePicture(picture),
				prefix,
				1 + picture * COPIES_PER_PICTURE,
				COPIES_PER_PICTURE
			));
		}

		REQUIRE(editor::FinishFrameSequence(writer));
		CHECK(writer.m_WrittenFileCount == PICTURE_COUNT * COPIES_PER_PICTURE);

		for (u32 number = 1; number <= PICTURE_COUNT * COPIES_PER_PICTURE; ++number)
		{
			SDL_Surface* loaded = SDL_LoadPNG(FramePath(prefix, number).c_str());
			REQUIRE_MESSAGE(loaded != nullptr, FramePath(prefix, number));
			SDL_Surface* rgba = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
			SDL_DestroySurface(loaded);
			REQUIRE(rgba != nullptr);
			CHECK(rgba->w == PICTURE_WIDTH);
			CHECK(rgba->h == PICTURE_HEIGHT);
			const u8* pixel = static_cast<const u8*>(rgba->pixels) + PROBE_Y * rgba->pitch + PROBE_X * 4;
			CHECK(pixel[0] == static_cast<u8>((number - 1) / COPIES_PER_PICTURE));
			CHECK(pixel[1] == PROBE_X);
			CHECK(pixel[2] == PROBE_Y);
			CHECK(pixel[3] == 255); // the alpha is dropped, as in a screenshot
			SDL_DestroySurface(rgba);
		}

		CHECK_FALSE(std::filesystem::exists(FramePath(prefix, PICTURE_COUNT * COPIES_PER_PICTURE + 1)));

		std::filesystem::remove_all(folder);
	}
} // namespace

namespace
{
	// A folder holding `name` with the text "old" and a second name for that same file, "keep.png". A writer that writes
	// into the file changes both; one that writes a new file and renames it over `name` leaves "keep.png" as it was.
	std::filesystem::path MakeFolderWithOldFile(const char* folderName, const char* name)
	{
		const std::filesystem::path folder = std::filesystem::temp_directory_path() / folderName;
		std::filesystem::remove_all(folder);
		std::filesystem::create_directories(folder);
		std::ofstream(folder / name, std::ios::binary) << "old";
		std::filesystem::create_hard_link(folder / name, folder / "keep.png");

		return folder;
	}

	std::string ReadText(const std::filesystem::path& path)
	{
		std::ifstream file(path, std::ios::binary);

		return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	}
} // namespace

TEST_CASE("frame sequence: an existing picture is replaced whole, never written into")
{
	const std::filesystem::path folder = MakeFolderWithOldFile("prismlab_frame_sequence_replace", "p000001.png");
	editor::FrameSequenceWriter writer;
	editor::InitializeFrameSequenceWriter(writer, nullptr);
	CHECK(editor::QueueSequenceSurface(writer, MakePicture(0), (folder / "p").string(), 1, 1));
	CHECK(editor::FinishFrameSequence(writer));
	CHECK(ReadText(folder / "keep.png") == "old");
	CHECK(ReadText(folder / "p000001.png") != "old");

	std::filesystem::remove_all(folder);
}

TEST_CASE("screenshot: an existing picture is replaced whole, never written into")
{
	const std::filesystem::path folder = MakeFolderWithOldFile("prismlab_screenshot_replace", "shot.png");
	SDL_Surface* picture = MakePicture(0);
	CHECK(editor::SavePNGFile(picture, (folder / "shot.png").string().c_str()));
	SDL_DestroySurface(picture);
	CHECK(ReadText(folder / "keep.png") == "old");
	CHECK(ReadText(folder / "shot.png") != "old");

	std::filesystem::remove_all(folder);
}

TEST_CASE("frame sequence: every numbered copy is written, on the caller")
{
	WriteAndCheckSequence(nullptr, "prismlab_frame_sequence_inline");
}

TEST_CASE("frame sequence: every numbered copy is written, on job workers")
{
	jobs::JobSystem system(TEST_WORKER_COUNT);
	WriteAndCheckSequence(&system, "prismlab_frame_sequence_jobs");
}

TEST_CASE("frame sequence: a folder with a non-ASCII name takes the files")
{
	const std::filesystem::path folder = std::filesystem::temp_directory_path() / u8"prismlab_frames_\u00e9\u4e16";
	std::filesystem::remove_all(folder);
	std::filesystem::create_directories(folder);
	const std::u8string prefixText = (folder / "frame_").u8string();
	const std::string prefix(prefixText.begin(), prefixText.end());

	editor::FrameSequenceWriter writer;
	editor::InitializeFrameSequenceWriter(writer, nullptr);

	CHECK(editor::QueueSequenceSurface(writer, MakePicture(0), prefix, 1, 1));
	CHECK(editor::FinishFrameSequence(writer));
	CHECK(std::filesystem::exists(folder / "frame_000001.png"));

	std::filesystem::remove_all(folder);
}

TEST_CASE("frame sequence: a file that cannot be written fails the sequence")
{
	jobs::JobSystem system(TEST_WORKER_COUNT);
	editor::FrameSequenceWriter writer;
	editor::InitializeFrameSequenceWriter(writer, &system);
	const std::filesystem::path missingFolder = std::filesystem::temp_directory_path() / "prismlab_no_such_folder";
	REQUIRE_FALSE(std::filesystem::exists(missingFolder));
	const std::string prefix = (missingFolder / "sub" / "frame_").string();

	for (u32 picture = 0; picture < PICTURE_COUNT; ++picture)
	{
		if (!editor::QueueSequenceSurface(writer, MakePicture(picture), prefix, 1 + picture, 1))
		{
			break;
		}
	}

	CHECK_FALSE(editor::FinishFrameSequence(writer));
}
