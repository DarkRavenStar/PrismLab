// Source/Editor/ModelLoad.cpp

#include "Editor/ModelLoad.h"

#include <algorithm>
#include <new>

#include "Editor/BundledModel.h"
#include "Render/ModelViewer.h"

namespace
{
	// short enough for the string's own buffer: saying it takes no memory
	constexpr const char* OUT_OF_MEMORY_ERROR = "out of memory";

	void ResetForRequest(editor::ModelLoad& load, const std::string& path, const editor::ModelLoadSettings& settings)
	{
		load.m_Model = {};
		load.m_Report = {};
		load.m_Roles.clear();
		load.m_Prepared.clear();
		load.m_GraphPrepared.clear();
		load.m_NextImage = 0;
		load.m_IsImported = false;
		load.m_IsImportQueued = false;
		load.m_IsAbandoned = false;
		load.m_IsOutOfMemory.store(false, std::memory_order_release);
		load.m_Path = path;
		load.m_Settings = settings;
		load.m_IsCanceled.store(false, std::memory_order_release);
		load.m_Stage = editor::ModelLoadStage::IMPORTING;
	}

	// Queues background work; false when the lane refused it (the caller retries later). Without a lane the work runs on the caller.
	template <typename Function>
	bool SubmitBackgroundWork(jobs::JobSystem& system, const char* name, jobs::Counter& counter, Function work)
	{
		if (system.m_BackgroundLane == nullptr)
		{
			jobs::SubmitBackground(system, name, &counter, std::move(work));

			return true;
		}

		return jobs::TrySubmitBackground(system, name, &counter, std::move(work));
	}

	// Runs a job's work; false when it ran out of memory. An exception that leaves a job ends the process.
	template <typename Function>
	bool RunWithinMemory(Function work)
	{
#if defined(__cpp_exceptions)
		try
		{
			work();
		}
		catch (const std::bad_alloc&)
		{
			return false;
		}
#else
		work();
#endif

		return true;
	}

	// The import job's work.
	void ImportModel(editor::ModelLoad& load)
	{
		const char* const path = load.m_Path.c_str();
		const render::GLTFImportOptions options{ .m_Cancel = &load.m_IsCanceled };

		if (load.m_Import != nullptr)
		{
			load.m_IsImported = load.m_Import(path, load.m_Model, load.m_Report, load.m_ImportUserData);
		}
		else
		{
			load.m_IsImported = editor::ImportBundledGLTF(path, load.m_Model, load.m_Report, options);
		}

		if (load.m_IsImported)
		{
			load.m_Roles = render::ClassifyModelImages(load.m_Model);
		}
	}

	// One image preparation job's work.
	void PrepareImage(editor::ModelLoad& load, u32 imageIndex)
	{
		load.m_Prepared[imageIndex] = render::PrepareModelImage
		(
			load.m_Settings.m_CacheDirectory,
			load.m_Model.m_Images[imageIndex],
			load.m_Roles[imageIndex],
			load.m_Settings.m_Support,
			{ .m_Quality = load.m_Settings.m_Quality, .m_Cancel = &load.m_IsCanceled }
		);

		if (imageIndex < load.m_GraphPrepared.size())
		{
			const render::ModelImage& image = load.m_Model.m_Images[imageIndex];
			const render::CompressOptions options = { .m_Cancel = &load.m_IsCanceled };
			// Without memory for the levels the graph shows no image in this slot; the model itself is loaded.
			RunWithinMemory([&]() { load.m_GraphPrepared[imageIndex] = render::PrepareGraphImage(image, options); });
		}
	}
} // namespace

namespace editor
{
	void RequestModelLoad(ModelLoad& load, const char* path, const ModelLoadSettings& settings)
	{
		const std::string requestedPath = path != nullptr ? path : "";

		if (load.m_Stage == ModelLoadStage::IDLE ||
			load.m_Stage == ModelLoadStage::READY ||
			load.m_Stage == ModelLoadStage::FAILED)
		{
			ResetForRequest(load, requestedPath, settings);

			return;
		}

		load.m_IsCanceled.store(true, std::memory_order_release);
		load.m_PendingPath = requestedPath;
		load.m_PendingSettings = settings;
		load.m_HasPending = true;
		load.m_IsAbandoned = false;
	}

	static void UpdateImportStage(ModelLoad& load, jobs::JobSystem& system)
	{
		if (!load.m_IsImportQueued)
		{
			auto importWork = [loadPointer = &load]()
			{
				ModelLoad& jobLoad = *loadPointer;
				const bool hasMemory = RunWithinMemory([&jobLoad]() { ImportModel(jobLoad); });

				if (!hasMemory)
				{
					jobLoad.m_IsImported = false;
					jobLoad.m_Report.m_Error = OUT_OF_MEMORY_ERROR;
				}
			};

			load.m_IsImportQueued = SubmitBackgroundWork(system, "model import", load.m_Counter, std::move(importWork));

			if (!load.m_IsImportQueued)
			{
				return;
			}
		}

		if (!jobs::IsCounterDone(load.m_Counter))
		{
			return;
		}

		if (!load.m_IsImported)
		{
			load.m_Stage = ModelLoadStage::FAILED;

			return;
		}

		const std::size_t imageCount = load.m_Model.m_Images.size();
		load.m_Prepared.resize(imageCount);
		load.m_GraphPrepared.resize(std::min<std::size_t>(imageCount, render::MATERIAL_TEXTURE_SLOT_COUNT));
		load.m_NextImage = 0;
		load.m_Stage = ModelLoadStage::PREPARING;
	}

	// How many jobs of the load have not finished.
	static i32 CountPendingJobs(const ModelLoad& load)
	{
		return load.m_Counter.m_PendingCount.load(std::memory_order_acquire);
	}

	static void UpdatePrepareStage(ModelLoad& load, jobs::JobSystem& system)
	{
		if (load.m_HasPending)
		{
			// superseded: submit nothing more, and never report it ready; the next load starts when idle
			return;
		}

		const render::ModelAsset& model = load.m_Model;
		const std::size_t imageCount = model.m_Images.size();

		for (;;)
		{
			const i32 pendingCount = CountPendingJobs(load);

			const bool isOutOfMemory = load.m_IsOutOfMemory.load(std::memory_order_acquire);

			if (isOutOfMemory || load.m_NextImage >= imageCount || pendingCount >= 2)
			{
				break;
			}

			const u32 imageIndex = load.m_NextImage;
			auto prepareWork = [loadPointer = &load, imageIndex]()
			{
				ModelLoad& jobLoad = *loadPointer;
				const bool hasMemory = RunWithinMemory([&jobLoad, imageIndex]() { PrepareImage(jobLoad, imageIndex); });

				if (!hasMemory)
				{
					jobLoad.m_IsOutOfMemory.store(true, std::memory_order_release);
				}
			};

			if (!SubmitBackgroundWork(system, "model image preparation", load.m_Counter, std::move(prepareWork)))
			{
				return;
			}

			++load.m_NextImage;
		}

		const bool isCounterDone = jobs::IsCounterDone(load.m_Counter);

		if (!isCounterDone)
		{
			return;
		}

		// read after the counter: the last job may have just set it
		const bool hasRunOutOfMemory = load.m_IsOutOfMemory.load(std::memory_order_acquire);

		if (hasRunOutOfMemory)
		{
			load.m_Report.m_Error = OUT_OF_MEMORY_ERROR;
			load.m_Stage = ModelLoadStage::FAILED;
		}
		else if (load.m_NextImage == imageCount)
		{
			load.m_Stage = ModelLoadStage::READY;
		}
	}

	// Leaves a load nobody takes the result of idle. No job of it may be pending.
	static void DiscardModelLoad(ModelLoad& load)
	{
		load.m_HasPending = false;
		load.m_PendingPath.clear();
		load.m_IsAbandoned = false;
		load.m_Stage = ModelLoadStage::FAILED; // a stage TakeModelLoadResult releases
		TakeModelLoadResult(load);
		load.m_QueuedOn = nullptr;
	}

	static void AdvanceModelLoad(ModelLoad& load, jobs::JobSystem& system)
	{
		const bool isDone = jobs::IsCounterDone(load.m_Counter);
		const i32 pendingCount = CountPendingJobs(load);

		if (!isDone && (load.m_Stage != ModelLoadStage::PREPARING || pendingCount >= 2))
		{
			return;
		}

		if (load.m_IsAbandoned)
		{
			// submit nothing more; discard when the jobs still running are over
			if (isDone)
			{
				DiscardModelLoad(load);
			}

			return;
		}

		if (isDone && load.m_HasPending)
		{
			const std::string pendingPath = load.m_PendingPath;
			const ModelLoadSettings settings = load.m_PendingSettings;
			load.m_HasPending = false;
			load.m_PendingPath.clear();
			ResetForRequest(load, pendingPath, settings);
		}

		if (load.m_Stage == ModelLoadStage::IMPORTING)
		{
			UpdateImportStage(load, system);
		}

		if (load.m_Stage == ModelLoadStage::PREPARING)
		{
			UpdatePrepareStage(load, system);
		}
	}

	void UpdateModelLoad(ModelLoad& load, jobs::JobSystem& system)
	{
		// Jobs finished before this update are over: the stage advanced below may queue its jobs on this system instead.
		if (jobs::IsCounterDone(load.m_Counter))
		{
			load.m_QueuedOn = nullptr;
		}

		AdvanceModelLoad(load, system);
		// Remembered only while jobs are pending (they point at the load): a finished load keeps no reference to the system.
		const bool hasPendingJobs = !jobs::IsCounterDone(load.m_Counter);

		if (!hasPendingJobs)
		{
			load.m_QueuedOn = nullptr;
		}
		else if (load.m_QueuedOn == nullptr)
		{
			load.m_QueuedOn = &system; // the system that queued them; a later update on another one does not take them over
		}
	}

	void TakeModelLoadResult(ModelLoad& load)
	{
		if (load.m_Stage != ModelLoadStage::READY && load.m_Stage != ModelLoadStage::FAILED)
		{
			return;
		}

		load.m_Model = {};
		load.m_Report = {};
		load.m_Roles.clear();
		load.m_Prepared.clear();
		load.m_GraphPrepared.clear();
		load.m_Path.clear();
		load.m_NextImage = 0;
		load.m_IsImported = false;
		load.m_IsImportQueued = false;
		load.m_Stage = ModelLoadStage::IDLE;
	}

	bool IsModelLoadInFlight(const ModelLoad& load)
	{
		const bool isImporting = load.m_Stage == ModelLoadStage::IMPORTING;
		const bool isPreparing = load.m_Stage == ModelLoadStage::PREPARING;

		return isImporting || isPreparing;
	}

	void CancelModelLoad(ModelLoad& load)
	{
		if (!IsModelLoadInFlight(load))
		{
			return;
		}

		load.m_IsCanceled.store(true, std::memory_order_release);
		load.m_HasPending = false;
		load.m_PendingPath.clear();
		load.m_IsAbandoned = true;
	}

	void ShutdownModelLoad(ModelLoad& load, jobs::JobSystem& system)
	{
		load.m_IsCanceled.store(true, std::memory_order_release);
		jobs::Wait(system, load.m_Counter);
		DiscardModelLoad(load);
	}

	// The system is only touched while a job is pending, and then it must be alive: the job is its.
	void ShutdownModelLoad(ModelLoad& load)
	{
		load.m_IsCanceled.store(true, std::memory_order_release);

		bool hasPendingJobs = false;

		if (load.m_QueuedOn != nullptr)
		{
			hasPendingJobs = !jobs::IsCounterDone(load.m_Counter);
		}

		if (hasPendingJobs)
		{
			jobs::Wait(*load.m_QueuedOn, load.m_Counter);
		}

		DiscardModelLoad(load);
	}
} // namespace editor
