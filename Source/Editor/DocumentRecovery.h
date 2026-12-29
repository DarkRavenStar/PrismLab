// Source/Editor/DocumentRecovery.h
// What a crash leaves behind.
//
// What that is:
//   - The timed autosave of the open document.
//   - The record beside each autosave file.
//   - The offer of a later start to recover or discard it.
//
// Elsewhere:
//   - The decisions over plain data are in FileHandling.h.
//   - The Outliner's scene is in SceneRecovery.h.
//
// Who calls it:
//   - The workspace and the host (Workspace.cpp, DocumentQuestions.cpp, EditorHost.cpp).
//   - DocumentSave.cpp, SceneRecovery.cpp, tests.

#pragma once

#include <string>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace editor
{
	struct Workspace;

	// A record holds the paths and numbers below; a larger file is not read.
	inline constexpr u64 MAXIMUM_RECOVERY_FILE_BYTES = 64ull << 20;
	inline constexpr u32 RECOVERY_RECORD_VERSION = 1;

	// The file beside an autosave file (RecoveryRecordPath): what a later start needs to offer it.
	META_STRUCT(document)

	struct RecoveryRecord
	{
		u32 m_Version = RECOVERY_RECORD_VERSION;
		// absolute; empty: a document that was never saved. Of an Outliner scene: OutlinerPanel::m_ModelKey.
		std::string m_DocumentPath;
		bool m_IsOutlinerScene = false; // the autosave file is a scene of the Outliner (SceneRecovery.h), not a document
		std::string m_ScenePath; // of an Outliner scene: OutlinerPanel::m_ScenePath, the file its Save writes
		u64 m_SessionId = 0; // AutosaveState::m_SessionId of the run that wrote it
		// the process of that run: while it is open, its autosave files are not offered
		u32 m_ProcessNumber = 0;
		// ProcessStartTime of that process, since a later process can get the same number; 0: unknown
		u64 m_ProcessStartTime = 0;
		// Workspace::m_DocumentStamp: what the document's file held when that run last read or wrote it
		u64 m_DocumentHash = 0;
		u64 m_DocumentSize = 0;
		bool m_IsDocumentKnown = false;
	};

	// Timed autosave (FileHandling.h).
	//
	// EnableAutosave:
	//   - Names the folder of the autosave files, which must exist, and logs it.
	//   - Without that call nothing is written.
	//
	// UpdateAutosave runs every frame:
	//   - When an autosave is due it writes the open material graph there, atomically and on the calling thread.
	//   - The document's file stays as it is and the document stays modified.
	//
	// Files:
	//   - A successful save removes the autosave file.
	//   - Scripted runs write nothing.
	//   - The Outliner scene is written the same way, in a file of its own (SceneRecovery.h).
	void EnableAutosave(Workspace& workspace, const char* folder, u64 sessionId);

	void UpdateAutosave(Workspace& workspace, f32 elapsedSeconds);

	// Writes the autosave and recovery files now, also when autosave is off: for every moment after which the run may end
	// without a question (a lost graphics device, an app that goes to the background or is low on memory).
	void WriteRecoveryFilesNow(Workspace& workspace);

	// Recovery of the work of a run that did not close cleanly (FileHandling.h).
	//
	// FindRecoveryOffers:
	//   - Called once after EnableAutosave.
	//   - Fills AutosaveState::m_RecoveryOffers from the records in the autosave folder.
	//   - Scripted runs find none.
	//   - An offer whose document was saved again since says so (RecoveryOffer::m_IsDocumentSavedSince).
	//
	// RecoverAutosave and DiscardRecoveryOffer:
	//   - They answer the first offer.
	//   - One for an Outliner scene goes to RecoverSceneAutosave (SceneRecovery.h).
	//
	// RecoverAutosave:
	//   - Opens the autosave file as an unsaved change of its document's file.
	//   - Renames the file to a name of this run and leaves the other offers for the next start.
	//   - When the graph refuses links, the file and its record stay as they are.
	//   - A document file written after the autosave is not made the file of Save.
	//   - False when the autosave file does not open or cannot be renamed (another editor took it): the open document stays.
	//
	// Removing records:
	//   - DiscardRecoveryOffer removes the record and keeps the autosave file.
	//   - RemoveRecoveryRecords is for a clean exit: it removes the records this run wrote.
	void FindRecoveryOffers(Workspace& workspace);

	bool RecoverAutosave(Workspace& workspace);

	void DiscardRecoveryOffer(Workspace& workspace);

	// The step of a recovery that gives the autosave file the name it has in this run. Its record is copied first: a run
	// that ends right after leaves a record that names the file. False when the file cannot be moved.
	bool MoveAutosaveWithRecord(const std::string& autosavePath, const std::string& takenPath);

	void RemoveRecoveryRecords(Workspace& workspace);

	// Writes the record beside the autosave file at `autosavePath` and fills in the fields of `record` that name this run.
	// False, with the reason in the log, when it cannot: without the record a later start offers nothing.
	bool WriteRecoveryRecord(Workspace& workspace, const std::string& autosavePath, RecoveryRecord record);

	// Removes the record of the autosave file at `autosavePath`, whichever run wrote it.
	void RemoveRecoveryRecord(Workspace& workspace, const std::string& autosavePath);

	// Removes an autosave file whose content is saved or in a newer one.
	void RemoveAutosaveFile(Workspace& workspace, const std::string& path);

	// The last thing a run does with its document. A clean exit removes the recovery records. A run that ends without asking
	// about unsaved changes (the graphics device is gone for good) writes the autosave first, for the next start to offer.
	void EndDocumentSession(Workspace& workspace);

	// For changes that are not to be offered any more, because they were saved, discarded or undone: removes the record of
	// the autosave file at `autosavePath` when this run wrote it, and does nothing otherwise. The autosave file stays.
	void RemoveOwnRecoveryRecord(Workspace& workspace, const std::string& autosavePath);
} // namespace editor
