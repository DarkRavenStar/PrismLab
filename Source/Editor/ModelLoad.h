// Source/Editor/ModelLoad.h

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "Jobs/JobSystem.h"
#include "Render/GLTFImport.h"
#include "Render/TextureCache.h"
#include "Render/TextureCompression.h"

namespace editor
{
	enum class ModelLoadStage : u8
	{
		IDLE,
		IMPORTING,
		PREPARING,
		READY,
		FAILED,
	};

	struct ModelLoadSettings
	{
		std::string m_CacheDirectory;
		render::TextureCodecSupport m_Support;
		render::CompressionQuality m_Quality = render::CompressionQuality::BALANCED;
	};

	using ModelImportFunction =
		bool (*)(const char* path, render::ModelAsset& model, render::GLTFReport& report, void* userData);

	// Keep at a stable address until shutdown has waited for all queued jobs.
	struct ModelLoad
	{
		ModelLoadStage m_Stage = ModelLoadStage::IDLE;
		std::string m_Path;
		std::string m_PendingPath;
		bool m_HasPending = false;
		ModelLoadSettings m_PendingSettings;
		ModelLoadSettings m_Settings;
		std::atomic<bool> m_IsCanceled{ false };
		jobs::Counter m_Counter;
		render::ModelAsset m_Model;
		render::GLTFReport m_Report;
		std::vector<render::TextureRole> m_Roles;
		std::vector<render::PreparedModelImage> m_Prepared;
		// the mip levels of the images that the texture slots of a graph show (render::PrepareGraphImage), by image;
		// level 0 stays in m_Model
		std::vector<render::PreparedModelImage> m_GraphPrepared;
		u32 m_NextImage = 0;
		bool m_IsImported = false;
		std::atomic<bool> m_IsOutOfMemory{ false }; // an image preparation job could not get its memory
		ModelImportFunction m_Import = nullptr;
		void* m_ImportUserData = nullptr;
		bool m_IsImportQueued = false;
		bool m_IsAbandoned = false; // CancelModelLoad: nothing replaces this load, and it is discarded once its jobs are over
		// The job system the last update left work pending on (null when none was): the shutdown given none waits on it.
		jobs::JobSystem* m_QueuedOn = nullptr;
	};

	// Supersedes an in-flight request; only the latest pending request is retained. A null path becomes empty.
	void RequestModelLoad(ModelLoad& load, const char* path, const ModelLoadSettings& settings);

	// Call repeatedly to advance the load; work may run on the caller if no background lane exists.
	void UpdateModelLoad(ModelLoad& load, jobs::JobSystem& system);

	// After consuming the model and report, clear them and return to idle; a no-op before ready or failed.
	void TakeModelLoadResult(ModelLoad& load);

	// True while a queued or running job may still write into the load (the import or the image preparation).
	[[nodiscard]] bool IsModelLoadInFlight(const ModelLoad& load);

	// For a load nobody wants any more, with no other to take its place: its running work is told to stop, and the updates
	// after it has stopped leave the load idle with no result. Never waits; does nothing when no load is in flight.
	void CancelModelLoad(ModelLoad& load);

	// Cancel and wait for queued work before releasing the load or its job system.
	void ShutdownModelLoad(ModelLoad& load, jobs::JobSystem& system);

	// The same, for a caller that has no job system at hand (the exit path): waits on the system the load has jobs pending on,
	// so a job never outlives the load it points at. A load with no job pending has nothing to wait for and never touches the
	// system, which may be gone by then.
	void ShutdownModelLoad(ModelLoad& load);
} // namespace editor
