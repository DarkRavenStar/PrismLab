// Source/Editor/SceneRecovery.h
// Autosave and recovery of the Outliner scene: the edits that only its Save button writes. It uses the interval, the folder,
// the recovery record and the "Recover last session" question of the material document (DocumentRecovery.h, FileHandling.h);
// the autosave file is an ordinary scene file (Scene/SceneJSON.h).

#pragma once

#include <string>

#include "Core/BasicTypes.h"

namespace editor
{
	struct Workspace;

	// ends the name of a scene's autosave file
	inline constexpr const char* SCENE_AUTOSAVE_EXTENSION = "scene.json";

	// A scene the user chose to recover. Its nodes link to instances of one model, so it opens when that model is shown.
	struct SceneToRecover
	{
		std::string m_AutosavePath; // empty: none waits
		std::string m_ModelKey; // OutlinerPanel::m_ModelKey of it
		std::string m_ScenePath; // OutlinerPanel::m_ScenePath of it; empty: the record does not say
		bool m_IsModelChosen = false; // the Model Viewer was asked for that model
	};

	// Part of UpdateAutosave. Writes the scene when it has had unsaved edits for the autosave interval; once they are saved,
	// undone or discarded, removes the file and its record.
	void UpdateSceneAutosave(Workspace& workspace, f32 elapsedSeconds);

	// Answers the first recovery offer, one of an Outliner scene: from here on UpdateSceneRecovery opens it.
	bool RecoverSceneAutosave(Workspace& workspace);

	// Every frame: chooses the model of the scene that waits, once, and opens the scene as unsaved edits when that model is
	// shown and nothing else is unsaved in the Outliner. The file and record of the lost run go only after this run has
	// written its own; until then the next start offers the scene again.
	void UpdateSceneRecovery(Workspace& workspace);
} // namespace editor
