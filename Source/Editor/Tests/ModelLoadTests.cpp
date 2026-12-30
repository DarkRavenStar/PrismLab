// Source/Editor/Tests/ModelLoadTests.cpp

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <new>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/ModelLoad.h"
#include "Render/Renderer.h"

namespace
{
	struct ImportGate
	{
		std::atomic<bool> m_IsStarted{ false };
		std::atomic<bool> m_IsOpen{ false };
		std::atomic<bool> m_ShouldSucceed{ true };
		std::atomic<bool> m_HasTimedOut{ false };
		std::atomic<bool> m_HasFinished{ false }; // the import functor returned
	};

	// The longest a test waits for a job thread before it fails instead of hanging until the test timeout.
	constexpr std::chrono::seconds GATE_WAIT_LIMIT{ 10 };
	// The longest a test polls UpdateModelLoad for a load to end.
	constexpr std::chrono::seconds UPDATE_WAIT_LIMIT{ 5 };

	bool GatedImport(const char*, render::ModelAsset&, render::GLTFReport&, void* userData)
	{
		ImportGate& gate = *static_cast<ImportGate*>(userData);
		gate.m_IsStarted.store(true, std::memory_order_release);
		const auto deadline = std::chrono::steady_clock::now() + GATE_WAIT_LIMIT;

		while (!gate.m_IsOpen.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		const bool hasTimedOut = !gate.m_IsOpen.load(std::memory_order_acquire);
		gate.m_HasTimedOut.store(hasTimedOut, std::memory_order_release);
		gate.m_HasFinished.store(true, std::memory_order_release);

		// a gate that was never opened fails the import, so a stalled test cannot pass on an import that went on alone
		return !hasTimedOut && gate.m_ShouldSucceed.load(std::memory_order_acquire);
	}

	void WaitForImportStart(const ImportGate& gate)
	{
		const auto deadline = std::chrono::steady_clock::now() + GATE_WAIT_LIMIT;

		while (!gate.m_IsStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		REQUIRE(gate.m_IsStarted.load(std::memory_order_acquire));
	}

#if defined(__cpp_exceptions)
	// An import that runs out of memory, as a huge file would make it.
	bool OutOfMemoryImport(const char*, render::ModelAsset&, render::GLTFReport&, void*)
	{
		throw std::bad_alloc();
	}
#endif

	// An import that gives one image more than a graph has texture slots.
	bool SmallImagesImport(const char*, render::ModelAsset& model, render::GLTFReport&, void*)
	{
		constexpr u32 SIDE = 4;
		render::ModelImage image = { .m_Width = SIDE, .m_Height = SIDE };
		image.m_Rgba.assign(SIDE * SIDE * 4, 128);
		model.m_Images.assign(render::MATERIAL_TEXTURE_SLOT_COUNT + 1, image);

		return true;
	}

	// A sanitizer build stops at the request itself instead of throwing.
#if defined(__cpp_exceptions) && !defined(PRISMLAB_SANITIZE_BUILD)
	constexpr u32 HUGE_IMAGE_SIDE = 1u << 20; // the first mip level below it alone takes a terabyte

	// An import that succeeds with an image whose preparation cannot get its memory.
	bool HugeImageImport(const char*, render::ModelAsset& model, render::GLTFReport&, void*)
	{
		model.m_Images.push_back
		(
			{
				.m_Width = HUGE_IMAGE_SIDE,
				.m_Height = HUGE_IMAGE_SIDE,
				.m_Rgba = std::vector<u8>(4),
			}
		);

		return true;
	}
#endif

	// One triangle, its positions inside the file.
	constexpr char TRIANGLE_GLTF[] =
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
		R"("meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],)"
		R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],)"
		R"("bufferViews":[{"buffer":0,"byteLength":36}],"buffers":[{"byteLength":36,"uri":)"
		R"("data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}]})";

	void UpdateUntilTerminal(editor::ModelLoad& load, jobs::JobSystem& system)
	{
		const auto deadline = std::chrono::steady_clock::now() + UPDATE_WAIT_LIMIT;

		while (load.m_Stage != editor::ModelLoadStage::READY &&
			load.m_Stage != editor::ModelLoadStage::FAILED &&
			std::chrono::steady_clock::now() < deadline)
		{
			editor::UpdateModelLoad(load, system);
			std::this_thread::yield();
		}
	}
} // namespace

TEST_CASE("a model load is in flight while it imports or prepares, and not before or after")
{
	editor::ModelLoad load;

	for (const editor::ModelLoadStage stage :
		 { editor::ModelLoadStage::IDLE, editor::ModelLoadStage::READY, editor::ModelLoadStage::FAILED })
	{
		load.m_Stage = stage;
		CHECK_FALSE(editor::IsModelLoadInFlight(load));
	}

	for (const editor::ModelLoadStage stage : { editor::ModelLoadStage::IMPORTING, editor::ModelLoadStage::PREPARING })
	{
		load.m_Stage = stage;
		CHECK(editor::IsModelLoadInFlight(load));
	}
}

TEST_CASE("model load update does not wait for a held import")
{
	jobs::JobSystem system(2);
	ImportGate gate;
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "held.gltf", {});
	editor::UpdateModelLoad(load, system);
	WaitForImportStart(gate);
	editor::UpdateModelLoad(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::IMPORTING);
	gate.m_IsOpen.store(true, std::memory_order_release);
	editor::ShutdownModelLoad(load, system);
	CHECK(!gate.m_HasTimedOut.load(std::memory_order_acquire));
}

// Quitting, or choosing another model, waits for the running import: the import must stop then and not build the whole model.
TEST_CASE("a canceled model load stops its import")
{
	const char* const path = "canceled_model_load.gltf";
	std::ofstream(path, std::ios::binary) << TRIANGLE_GLTF;
	jobs::JobSystem system(2);

	for (const bool isCanceled : { false, true })
	{
		editor::ModelLoad load;
		editor::RequestModelLoad(load, path, {});
		load.m_IsCanceled.store(isCanceled, std::memory_order_release);
		UpdateUntilTerminal(load, system);
		CAPTURE(isCanceled);
		CHECK(load.m_IsImported != isCanceled);
		editor::ShutdownModelLoad(load, system);
	}

	std::error_code error;
	std::filesystem::remove(path, error);
}

// The exit path of the model viewer passes no job system; the load must still wait for its jobs before it is freed.
TEST_CASE("model load shutdown without a job system waits for the system it queued on")
{
	jobs::JobSystem system(2);
	ImportGate gate;
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "held.gltf", {});
	editor::UpdateModelLoad(load, system);
	WaitForImportStart(gate);
	gate.m_IsOpen.store(true, std::memory_order_release);
	editor::ShutdownModelLoad(load);
	CHECK(gate.m_HasFinished.load(std::memory_order_acquire));
	CHECK(jobs::IsCounterDone(load.m_Counter));
	CHECK(load.m_Stage == editor::ModelLoadStage::IDLE);
}

// A finished load keeps no reference to the system it ran on: the system may be gone when the load is shut down.
TEST_CASE("model load shutdown without a job system never touches a system that is gone")
{
	editor::ModelLoad load;
	ImportGate gate;
	gate.m_IsOpen.store(true, std::memory_order_release);
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;

	{
		jobs::JobSystem system(2);
		editor::RequestModelLoad(load, "done.gltf", {});
		UpdateUntilTerminal(load, system);
		CHECK(load.m_Stage == editor::ModelLoadStage::READY);
		CHECK(load.m_QueuedOn == nullptr);
	}

	editor::ShutdownModelLoad(load);
	CHECK(load.m_Stage == editor::ModelLoadStage::IDLE);
}

// The system a load remembers is the one its pending jobs were queued on. When the jobs of a stage are over before the next
// update, the next stage queues on the system of that update, and a shutdown given no system must wait on that one.
TEST_CASE("a model load whose jobs are over forgets the job system before its next stage queues on another")
{
	jobs::JobSystem firstSystem(2);
	jobs::JobSystem secondSystem(2);
	ImportGate gate;
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "first.gltf", {});
	editor::UpdateModelLoad(load, firstSystem);
	WaitForImportStart(gate);
	CHECK(load.m_QueuedOn == &firstSystem);

	// the first import ends with no update in between: the newer request is still waiting
	editor::RequestModelLoad(load, "second.gltf", {});
	gate.m_IsOpen.store(true, std::memory_order_release);
	const auto deadline = std::chrono::steady_clock::now() + UPDATE_WAIT_LIMIT;

	while (!jobs::IsCounterDone(load.m_Counter) && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::yield();
	}

	REQUIRE(jobs::IsCounterDone(load.m_Counter));

	// the second import is held again
	gate.m_IsStarted.store(false, std::memory_order_release);
	gate.m_IsOpen.store(false, std::memory_order_release);
	gate.m_HasFinished.store(false, std::memory_order_release);
	editor::UpdateModelLoad(load, secondSystem);
	WaitForImportStart(gate);
	CHECK(load.m_Path == "second.gltf");
	CHECK(load.m_QueuedOn == &secondSystem);

	gate.m_IsOpen.store(true, std::memory_order_release);
	editor::ShutdownModelLoad(load);
	CHECK(gate.m_HasFinished.load(std::memory_order_acquire));
	CHECK(jobs::IsCounterDone(load.m_Counter));
	CHECK(load.m_Stage == editor::ModelLoadStage::IDLE);
}

TEST_CASE("a newer model load request replaces a held import")
{
	jobs::JobSystem system(2);
	ImportGate gate;
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "first.gltf", {});
	editor::UpdateModelLoad(load, system);
	WaitForImportStart(gate);
	editor::RequestModelLoad(load, "second.gltf", {});
	CHECK(load.m_Stage == editor::ModelLoadStage::IMPORTING);
	gate.m_IsOpen.store(true, std::memory_order_release);
	UpdateUntilTerminal(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::READY);
	CHECK(load.m_Path == "second.gltf");
	editor::ShutdownModelLoad(load, system);
	CHECK(!gate.m_HasTimedOut.load(std::memory_order_acquire));
}

TEST_CASE("model load shutdown waits for its held import")
{
	jobs::JobSystem system(2);
	ImportGate gate;
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "held.gltf", {});
	editor::UpdateModelLoad(load, system);
	WaitForImportStart(gate);
	// The other worker opens the gate while shutdown waits for the held import.
	jobs::Counter opened;
	ImportGate* const held = &gate;
	jobs::Submit
	(
		system,
		"open the gate",
		&opened,
		[held] { held->m_IsOpen.store(true, std::memory_order_release); }
	);

	editor::ShutdownModelLoad(load, system);
	// shutdown returned only after the held import did: a shutdown that stopped waiting would leave this false
	CHECK(gate.m_HasFinished.load(std::memory_order_acquire));
	CHECK(!gate.m_HasTimedOut.load(std::memory_order_acquire));
	jobs::Wait(system, opened);
	CHECK(load.m_Stage == editor::ModelLoadStage::IDLE);
}

TEST_CASE("a failed model import gives a failed load")
{
	jobs::JobSystem system(2);
	ImportGate gate;
	gate.m_ShouldSucceed.store(false, std::memory_order_release);
	gate.m_IsOpen.store(true, std::memory_order_release);
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "broken.gltf", {});
	UpdateUntilTerminal(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::FAILED);
	editor::ShutdownModelLoad(load, system);
}

TEST_CASE("a model load finishes in inline mode with zero workers")
{
	jobs::JobSystem system(0);
	ImportGate gate;
	gate.m_IsOpen.store(true, std::memory_order_release);
	editor::ModelLoad load;
	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "inline.gltf", {});
	UpdateUntilTerminal(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::READY);
	editor::ShutdownModelLoad(load, system);
}

TEST_CASE("a model load makes the mip levels of the images that a graph can show")
{
	jobs::JobSystem system(2);
	editor::ModelLoad load;
	load.m_Import = SmallImagesImport;
	editor::RequestModelLoad(load, "images.gltf", {});
	UpdateUntilTerminal(load, system);
	REQUIRE(load.m_Stage == editor::ModelLoadStage::READY);
	REQUIRE(load.m_GraphPrepared.size() == render::MATERIAL_TEXTURE_SLOT_COUNT);

	for (const render::PreparedModelImage& prepared : load.m_GraphPrepared)
	{
		REQUIRE(prepared.m_MipChain.m_Levels.size() == 3); // 4, 2 and 1 texels wide
		CHECK(prepared.m_MipChain.m_Levels[0].empty()); // no second copy of the image while the load waits
		CHECK(prepared.m_MipChain.m_Levels[1].size() == prepared.m_MipChain.m_Widths[1] * prepared.m_MipChain.m_Heights[1] * 4);
	}

	editor::TakeModelLoadResult(load);
	CHECK(load.m_GraphPrepared.empty());
	editor::ShutdownModelLoad(load, system);
}

#if defined(__cpp_exceptions)
TEST_CASE("a model import that runs out of memory gives a failed load")
{
	jobs::JobSystem system(2);
	editor::ModelLoad load;
	load.m_Import = OutOfMemoryImport;
	editor::RequestModelLoad(load, "huge.gltf", {});
	UpdateUntilTerminal(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::FAILED);
	CHECK(load.m_Report.m_Error == "out of memory");
	editor::ShutdownModelLoad(load, system);
}
#endif

#if defined(__cpp_exceptions) && !defined(PRISMLAB_SANITIZE_BUILD)
TEST_CASE("an image preparation that runs out of memory gives a failed load, and the next load works")
{
	jobs::JobSystem system(2);
	ImportGate gate;
	gate.m_IsOpen.store(true, std::memory_order_release);
	editor::ModelLoad load;
	load.m_Import = HugeImageImport;
	editor::RequestModelLoad(load, "huge.gltf", {});
	UpdateUntilTerminal(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::FAILED);
	CHECK(load.m_Report.m_Error == "out of memory");

	load.m_Import = GatedImport;
	load.m_ImportUserData = &gate;
	editor::RequestModelLoad(load, "small.gltf", {});
	UpdateUntilTerminal(load, system);
	CHECK(load.m_Stage == editor::ModelLoadStage::READY);
	editor::ShutdownModelLoad(load, system);
}
#endif
