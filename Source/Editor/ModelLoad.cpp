// Source/Editor/ModelLoad.cpp

#include "Editor/ModelLoad.h"

#include "Editor/BundledModel.h"

namespace
{
	bool ImportWithDefaultOptions(const char* path, render::ModelAsset& model, render::GLTFReport& report, void*)
	{
		return editor::ImportBundledGLTF(path, model, report);
	}

	void ResetForRequest(editor::ModelLoad& load, const std::string& path, const editor::ModelLoadSettings& settings)
	{
		load.m_Model = {};
		load.m_Report = {};
		load.m_Roles.clear();
		load.m_Prepared.clear();
		load.m_NextImage = 0;
		load.m_IsImported = false;
		load.m_IsImportQueued = false;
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
} // namespace

namespace editor
{
	void RequestModelLoad(ModelLoad& load, const char* path, const ModelLoadSettings& settings)
	{
		const std::string requestedPath = path != nullptr ? path : "";

		if (load.m_Stage == ModelLoadStage::IDLE || load.m_Stage == ModelLoadStage::READY ||
			load.m_Stage == ModelLoadStage::FAILED)
		{
			ResetForRequest(load, requestedPath, settings);

			return;
		}

		load.m_IsCanceled.store(true, std::memory_order_release);
		load.m_PendingPath = requestedPath;
		load.m_PendingSettings = settings;
		load.m_HasPending = true;
	}

	static void UpdateImportStage(ModelLoad& load, jobs::JobSystem& system)
	{
		if (!load.m_IsImportQueued)
		{
			auto importWork = [loadPointer = &load]()
			{
				ModelLoad& jobLoad = *loadPointer;
				const ModelImportFunction importFunction =
					jobLoad.m_Import != nullptr ? jobLoad.m_Import : ImportWithDefaultOptions;
				jobLoad.m_IsImported =
					importFunction(jobLoad.m_Path.c_str(), jobLoad.m_Model, jobLoad.m_Report, jobLoad.m_ImportUserData);

				if (jobLoad.m_IsImported)
				{
					jobLoad.m_Roles = render::ClassifyModelImages(jobLoad.m_Model);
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

		load.m_Prepared.resize(load.m_Model.m_Images.size());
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

			if (load.m_NextImage >= imageCount || pendingCount >= 2)
			{
				break;
			}

			const u32 imageIndex = load.m_NextImage;
			auto prepareWork = [loadPointer = &load, imageIndex]()
			{
				ModelLoad& jobLoad = *loadPointer;
				jobLoad.m_Prepared[imageIndex] = render::PrepareModelImage
				(
					jobLoad.m_Settings.m_CacheDirectory,
					jobLoad.m_Model.m_Images[imageIndex],
					jobLoad.m_Roles[imageIndex],
					jobLoad.m_Settings.m_Support,
					{ .m_Quality = jobLoad.m_Settings.m_Quality,
						.m_Cancel = &jobLoad.m_IsCanceled }
				);
			};

			if (!SubmitBackgroundWork(system, "model image preparation", load.m_Counter, std::move(prepareWork)))
			{
				return;
			}

			++load.m_NextImage;
		}

		const bool isCounterDone = jobs::IsCounterDone(load.m_Counter);

		if (load.m_NextImage == imageCount && isCounterDone)
		{
			load.m_Stage = ModelLoadStage::READY;
		}
	}

	static void AdvanceModelLoad(ModelLoad& load, jobs::JobSystem& system)
	{
		const bool isDone = jobs::IsCounterDone(load.m_Counter);
		const i32 pendingCount = CountPendingJobs(load);

		if (!isDone && (load.m_Stage != ModelLoadStage::PREPARING || pendingCount >= 2))
		{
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

	// What a shutdown leaves behind once no job is pending.
	static void ResetAfterShutdown(ModelLoad& load)
	{
		load.m_HasPending = false;
		load.m_PendingPath.clear();
		load.m_Stage = ModelLoadStage::FAILED; // a stage TakeModelLoadResult releases
		TakeModelLoadResult(load);
		load.m_QueuedOn = nullptr;
	}

	void ShutdownModelLoad(ModelLoad& load, jobs::JobSystem& system)
	{
		load.m_IsCanceled.store(true, std::memory_order_release);
		jobs::Wait(system, load.m_Counter);
		ResetAfterShutdown(load);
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

		ResetAfterShutdown(load);
	}
} // namespace editor
