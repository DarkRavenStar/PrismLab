// Source/Editor/ModelLoad.h

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "Jobs/JobSystem.h"
#include "Render/GltfImport.h"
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
		render::CompressionQuality m_Quality;
	};

	using ModelImportFunction = bool (*)(
		const char* path,
		render::ModelAsset& model,
		render::GltfReport& report,
		void* userData
	);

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
		render::GltfReport m_Report;
		std::vector<render::TextureRole> m_Roles;
		std::vector<render::PreparedModelImage> m_Prepared;
		u32 m_NextImage = 0;
		bool m_IsImported = false;
		ModelImportFunction m_Import = nullptr;
		void* m_ImportUserData = nullptr;
		bool m_IsImportQueued = false;
	};

	void RequestModelLoad(ModelLoad& load, const char* path, const ModelLoadSettings& settings);

	void UpdateModelLoad(ModelLoad& load, jobs::JobSystem& system);

	void TakeModelLoadResult(ModelLoad& load);

	void ShutdownModelLoad(ModelLoad& load, jobs::JobSystem& system);
} // namespace editor
