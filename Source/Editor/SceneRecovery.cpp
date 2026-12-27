// Source/Editor/SceneRecovery.cpp

#include "Editor/SceneRecovery.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <utility>

#include "Editor/DocumentRecovery.h"
#include "Editor/FileHandling.h"
#include "Editor/Workspace.h"
#include "Platform/FilePath.h"
#include "Platform/FileWrite.h"
#include "Scene/SceneJSON.h"

namespace
{
	// AutosaveDocument::m_Serial of every scene. One value is enough: a newly loaded model or scene has no unsaved edits, and
	// the autosave file of the scene before it is then removed.
	constexpr u32 SCENE_SERIAL = 0;

	editor::AutosaveDocument DescribeScene(const editor::OutlinerPanel& panel)
	{
		return
		{
			.m_Serial = SCENE_SERIAL,
			.m_Revision = static_cast<u32>(panel.m_Scene.m_Runtime.m_Version),
			.m_IsModified = panel.m_HasUnsavedEdits,
		};
	}

	// The model as a later run finds it from any working folder. The built-in model and the files of an app package have no
	// path of their own on the disk and keep their names.
	std::string RecordedModelKey(const std::string& modelKey)
	{
		std::error_code error;
		const bool isFile = std::filesystem::is_regular_file(platform::MakeFilePath(modelKey), error);

		return isFile ? editor::MakeAbsolutePathText(modelKey) : modelKey;
	}

	// A recorded model with an absolute path was a file on the disk. The files of an app package have relative names that no
	// file holds, so they never count as missing.
	bool IsModelFileMissing(const std::string& modelKey)
	{
		const std::filesystem::path path(reinterpret_cast<const char8_t*>(modelKey.c_str()));

		const bool isFileName = path.is_absolute();
		const bool isGone = editor::IsFileMissing(modelKey.c_str());

		return isFileName && isGone;
	}

	// The user loaded or saved this file in the Outliner: it is their scene file now.
	bool HasUserTakenFile(const editor::OutlinerPanel& panel, const std::string& path)
	{
		const std::filesystem::path wanted = platform::MakeFilePath(path);

		return std::ranges::any_of
		(
			panel.m_OwnSceneFiles,
			[&wanted](const editor::OwnSceneFile& file)
			{
				const std::filesystem::path own = platform::MakeFilePath(file.m_Path);
				std::error_code error;

				return std::filesystem::equivalent(own, wanted, error);
			}
		);
	}

	// Says why a recovered scene has not opened. Without its model file it cannot open by itself: the message then names the
	// autosave file, an ordinary scene file that Load opens.
	void ReportWaitingScene(editor::Workspace& workspace)
	{
		const editor::SceneToRecover& waiting = workspace.m_SceneToRecover;
		std::string& status = workspace.m_OutlinerPanel.m_Status;

		if (!IsModelFileMissing(waiting.m_ModelKey))
		{
			status = "the recovered scene opens when the Model Viewer shows " + waiting.m_ModelKey;

			return;
		}

		status = "the model is missing: enter this file in the Outliner and press Load: " + waiting.m_AutosavePath +
			" (model: " + waiting.m_ModelKey + ")";
		LogToWorkspace(workspace, editor::LogLevel::WARN, "Outliner scene: %s", status.c_str());
	}

	// Writes the scene and its record now; false, with the reason in the log, when one of them cannot be written.
	bool WriteSceneAutosave(editor::Workspace& workspace)
	{
		editor::AutosaveState& state = workspace.m_SceneAutosave;
		editor::OutlinerPanel& panel = workspace.m_OutlinerPanel;
		const editor::AutosaveState& run = workspace.m_Autosave;
		std::string path = state.m_WrittenPath; // a scene keeps the file it wrote last

		if (path.empty())
		{
			path = editor::FreeAutosaveFilePath
			(
				run.m_Folder,
				panel.m_ModelKey,
				run.m_SessionId,
				SCENE_SERIAL,
				editor::SCENE_AUTOSAVE_EXTENSION
			);
		}

		if (path.empty())
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: no free file name in %s", run.m_Folder.c_str());

			return false;
		}

		const std::string text = scene::SceneToJSON(panel.m_Scene, *panel.m_Registry, true);
		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::PlatformStatus status = text.empty()
			? platform::PlatformStatus::INVALID_ARGUMENT
			: platform::WriteFileAtomically(path.c_str(), bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		if (status != platform::PlatformStatus::OK)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Autosave of the Outliner scene: cannot write %s (%s)",
				path.c_str(),
				platform::GetPlatformStatusName(status)
			);

			return false;
		}

		RecordAutosave(state, DescribeScene(panel), path); // SceneToJSON may have moved the version on

		const editor::RecoveryRecord record
		{
			.m_DocumentPath = RecordedModelKey(panel.m_ModelKey),
			.m_IsOutlinerScene = true,
			.m_ScenePath = panel.m_ScenePath,
		};

		if (!WriteRecoveryRecord(workspace, path, record))
		{
			state.m_HasWritten = false; // the next interval writes the file and its record again

			return false;
		}

		LogToWorkspace(workspace, editor::LogLevel::INFO, "Autosaved the Outliner scene to %s", path.c_str());

		return true;
	}

	// The edits are saved, undone or discarded: their file goes, unless the user made it the scene file.
	void RemoveSceneAutosave(editor::Workspace& workspace)
	{
		editor::AutosaveState& state = workspace.m_SceneAutosave;
		RemoveOwnRecoveryRecord(workspace, state.m_WrittenPath);
		const std::string useless = TakeAutosaveToRemove(state, SCENE_SERIAL, OutlinerSceneFile(workspace.m_OutlinerPanel));

		if (!useless.empty())
		{
			RemoveAutosaveFile(workspace, useless);
		}
	}
} // namespace

namespace editor
{
	void UpdateSceneAutosave(Workspace& workspace, f32 elapsedSeconds)
	{
		AutosaveState& state = workspace.m_SceneAutosave;
		const bool isUnattended = IsUnattendedRun(workspace);

		const bool hasFolder = !workspace.m_Autosave.m_Folder.empty();

		if (isUnattended || !hasFolder || workspace.m_OutlinerPanel.m_Registry == nullptr)
		{
			return;
		}

		const AutosaveDocument scene = DescribeScene(workspace.m_OutlinerPanel);

		const bool hasFile = !state.m_WrittenPath.empty();

		if (hasFile && !scene.m_IsModified)
		{
			RemoveSceneAutosave(workspace);
		}

		if (AdvanceAutosaveTimer(state, scene, workspace.m_AutosaveIntervalSeconds, elapsedSeconds))
		{
			WriteSceneAutosave(workspace); // a failed write is tried again after the next interval
		}
	}

	bool RecoverSceneAutosave(Workspace& workspace)
	{
		std::vector<RecoveryOffer>& offers = workspace.m_Autosave.m_RecoveryOffers;
		const bool isSceneOffered = !offers.empty() && offers.front().m_IsOutlinerScene;

		if (!isSceneOffered)
		{
			return false;
		}

		workspace.m_SceneToRecover =
		{
			.m_AutosavePath = offers.front().m_AutosavePath,
			.m_ModelKey = offers.front().m_DocumentPath,
			.m_ScenePath = offers.front().m_ScenePath,
		};

		// one scene can be open: the records of the others stay for the next start
		std::erase_if
		(
			offers,
			[](const RecoveryOffer& other) { return other.m_IsOutlinerScene; }
		);

		UpdateSceneRecovery(workspace);

		if (!workspace.m_SceneToRecover.m_AutosavePath.empty())
		{
			ReportWaitingScene(workspace);
		}

		return true;
	}

	void UpdateSceneRecovery(Workspace& workspace)
	{
		SceneToRecover& waiting = workspace.m_SceneToRecover;
		OutlinerPanel& panel = workspace.m_OutlinerPanel;

		if (waiting.m_AutosavePath.empty())
		{
			return;
		}

		if (HasUserTakenFile(panel, waiting.m_AutosavePath))
		{
			// The file is the user's scene file now: it is not opened over their work, not removed and not offered again.
			RemoveRecoveryRecord(workspace, std::exchange(waiting, {}).m_AutosavePath);

			return;
		}

		const bool isModelShown = IsSamePathText(RecordedModelKey(panel.m_ModelKey), waiting.m_ModelKey);

		if (!isModelShown)
		{
			// the first look through the model folder resets the choice
			if (!waiting.m_IsModelChosen && workspace.m_ModelViewerPanel.m_IsScanned)
			{
				ModelViewerPanel& viewer = workspace.m_ModelViewerPanel;
				ChooseModel(viewer, ListedModelPath(viewer, waiting.m_ModelKey));
				waiting.m_IsModelChosen = true;
			}

			return;
		}

		if (panel.m_HasUnsavedEdits)
		{
			return;
		}

		const SceneToRecover taken = std::exchange(waiting, {});
		bool isMigrated = false;
		const bool isOpened = OutlinerRecover(panel, taken.m_AutosavePath.c_str(), &isMigrated);

		if (!isOpened)
		{
			// The record stays: the next start offers it again.
			LogToWorkspace
			(
				workspace,
				LogLevel::ERR,
				"Outliner scene %s: %s",
				taken.m_AutosavePath.c_str(),
				panel.m_Status.c_str()
			);

			return;
		}

		if (!taken.m_ScenePath.empty())
		{
			// Save goes to the file the scene had. It asks first when that file exists: this run has not read it.
			std::snprintf(panel.m_ScenePath, sizeof panel.m_ScenePath, "%s", taken.m_ScenePath.c_str());
		}

		LogToWorkspace(workspace, LogLevel::OK, "Recovered the Outliner scene %s", taken.m_AutosavePath.c_str());

		if (WriteSceneAutosave(workspace))
		{
			RemoveRecoveryRecord(workspace, taken.m_AutosavePath);

			if (isMigrated)
			{
				// the fields the new layout lacks are only in that file
				LogToWorkspace
				(
					workspace,
					LogLevel::WARN,
					"Written with another layout; the file as it was is kept: %s",
					taken.m_AutosavePath.c_str()
				);
			}
			else
			{
				RemoveAutosaveFile(workspace, taken.m_AutosavePath);
			}
		}
	}
} // namespace editor
