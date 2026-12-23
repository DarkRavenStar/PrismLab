// Source/Editor/SceneRecovery.cpp

#include "Editor/SceneRecovery.h"

#include <algorithm>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <utility>

#include "Editor/DocumentFile.h"
#include "Editor/FileHandling.h"
#include "Editor/Workspace.h"
#include "Platform/FileWrite.h"
#include "Scene/SceneJSON.h"

namespace
{
	// AutosaveDocument::m_Serial of every scene: another model or a loaded scene has no unsaved edits, which ends the old file.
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
		const std::filesystem::path path(reinterpret_cast<const char8_t*>(modelKey.c_str()));
		std::error_code error;
		const bool isFile = std::filesystem::is_regular_file(path, error);

		return isFile ? editor::MakeAbsolutePathText(modelKey) : modelKey;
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

		const editor::RecoveryRecord record{ .m_DocumentPath = RecordedModelKey(panel.m_ModelKey), .m_IsOutlinerScene = true };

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
			workspace.m_OutlinerPanel.m_Status =
				"the recovered scene opens when the Model Viewer shows " + workspace.m_SceneToRecover.m_ModelKey;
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

		if (RecordedModelKey(panel.m_ModelKey) != waiting.m_ModelKey)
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
		const bool isOpened = OutlinerRecover(panel, taken.m_AutosavePath.c_str());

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

		LogToWorkspace(workspace, LogLevel::OK, "Recovered the Outliner scene %s", taken.m_AutosavePath.c_str());

		if (WriteSceneAutosave(workspace))
		{
			RemoveRecoveryRecord(workspace, taken.m_AutosavePath);
			RemoveAutosaveFile(workspace, taken.m_AutosavePath);
		}
	}
} // namespace editor
