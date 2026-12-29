// Source/Editor/FileHandling.h
// The decisions of the editor's file handling over plain data.
//
// What it decides:
//   - Which file command the keyboard asks for.
//   - The list of recent files.
//   - How a save keeps its backup.
//
// And for saving and recovery:
//   - When and where an autosave is written.
//   - Which autosaves a start offers to recover.
//
// Data:
//   - Paths are UTF-8.
//   - Plain structs and free functions, no state of its own.
//
// Who calls it:
//   - The workspace (Workspace.cpp, WorkspaceMenus.cpp, DocumentQuestions.cpp, DocumentSave.cpp, DocumentRecovery.cpp).
//   - Tests.

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Platform/FileStamp.h"

namespace editor
{
	// ---- Keyboard -----------------------------------------------------------------------------------------------------------
	enum class FileShortcut : u8
	{
		NONE,
		NEW_DOCUMENT, // Ctrl+N
		OPEN_DOCUMENT, // Ctrl+O
		SAVE_DOCUMENT, // Ctrl+S
	};

	// The keys of one frame that can name a file command, and what stands in their way.
	struct FileShortcutKeys
	{
		bool m_IsControlDown = false;
		bool m_IsShiftDown = false;
		bool m_IsAltDown = false; // AltGr arrives as Ctrl+Alt: it types a character
		bool m_WasNewPressed = false; // N went down in this frame
		bool m_WasOpenPressed = false; // O
		bool m_WasSavePressed = false; // S
		bool m_IsTextInputActive = false; // a text field has the keyboard
		bool m_IsQuestionOpen = false; // a popup asks about unsaved changes
	};

	// The file command the keys ask for: Ctrl alone with N, O or S, and none while a text field has the keyboard or a
	// question is open. Keys pressed in one frame are taken in the order save, open, new.
	FileShortcut ChooseFileShortcut(const FileShortcutKeys& keys);

	// ---- Paths --------------------------------------------------------------------------------------------------------------
	// `path` from the root of the file system, so that a later run finds it from any working folder. Empty and
	// content:// URIs stay as-is.
	std::string MakeAbsolutePathText(const std::string& path);

	// True when two absolute path texts name the same file, whatever separators, "." and ".." they are written with. The C++
	// library of some platforms joins the working folder and a relative path without changing the text of either.
	bool IsSamePathText(const std::string& first, const std::string& second);

	// ---- Recent files -------------------------------------------------------------------------------------------------------
	inline constexpr u32 RECENT_FILE_CAPACITY = 10;

	// Whether two paths are spelled as the same file. On Windows both separators are one and ASCII letters have no case;
	// elsewhere the text must be equal. Links and relative steps are not resolved.
	bool IsSameFilePath(std::string_view first, std::string_view second);

	// Puts `path` first (newest), drops its older entry and cuts the list to RECENT_FILE_CAPACITY. An empty path changes
	// nothing. `path` may be an entry of the list.
	void AddRecentFile(std::vector<std::string>& recentFiles, std::string_view path);

	// Removes every matching entry using IsSameFilePath; `path` may refer to an entry in the list.
	void RemoveRecentFile(std::vector<std::string>& recentFiles, std::string_view path);

	// A list as a settings file gave it: without empty and repeated entries, cut to the capacity, in the same order.
	void CleanRecentFiles(std::vector<std::string>& recentFiles);

	// True when there is no file at `path`. A file that cannot be read for another reason is not missing.
	bool IsFileMissing(const char* path);

	// ---- Save backup --------------------------------------------------------------------------------------------------------
	// A save over a file keeps the previous content beside it. The older backup is set aside under another name until the new
	// backup and the new file are both written, so a save that fails can put it back.
	// BACKUP_FILE_SUFFIX is appended to the document path: "wall.prismdoc.bak".
	inline constexpr const char* BACKUP_FILE_SUFFIX = ".bak";
	// Appended to the document path while a save runs, followed by "." and the number of the saving process.
	inline constexpr const char* SET_ASIDE_BACKUP_SUFFIX = ".bak.previous";

	// What a failed save does to the backup.
	enum class BackupRestoreOp : u8
	{
		NONE, // the save did not change it
		RESTORE_SET_ASIDE_BACKUP, // the older backup that was set aside takes its name again
		REMOVE_NEW_BACKUP, // there was no older backup: the one this save wrote is removed
	};

	BackupRestoreOp ChooseBackupRestore(bool isOldBackupSetAside, bool isNewBackupWritten);

	// Appended to the document path for what another program wrote while a save ran. No save replaces such a file.
	inline constexpr const char* REPLACED_FILE_SUFFIX = ".replaced";
	// names FreeReplacedFilePath tries before it gives up
	inline constexpr u32 REPLACED_NAME_ATTEMPTS = 100;

	// "<path>.replaced", or "<path>.replaced-<n>" when that is taken; empty when all REPLACED_NAME_ATTEMPTS are.
	std::string FreeReplacedFilePath(std::string_view path);

	// ---- Autosave -----------------------------------------------------------------------------------------------------------
	// A copy of the unsaved changes in a file of its own, written on a timer. It never takes the place of the document's
	// file and does not count as a save.
	inline constexpr u32 AUTOSAVE_OFF = 0; // an interval: no timed writes
	inline constexpr u32 DEFAULT_AUTOSAVE_INTERVAL_SECONDS = 2 * 60; // a common default
	inline constexpr u32 MINIMUM_AUTOSAVE_INTERVAL_SECONDS = 10;
	inline constexpr const char* DOCUMENT_FILE_EXTENSION = "prismdoc"; // of a material document
	// ends the file name, before the extension
	inline constexpr const char* AUTOSAVE_NAME_SUFFIX = "_autosave";
	// names FreeAutosaveFilePath tries before it gives up
	inline constexpr u32 AUTOSAVE_NAME_ATTEMPTS = 1000;
	// appended to the path of an autosave file
	inline constexpr const char* RECOVERY_RECORD_SUFFIX = ".recovery";

	// An autosave that a run left without closing cleanly, as the editor offers it.
	struct RecoveryOffer
	{
		std::string m_AutosavePath;
		// The document's file, which the autosave holds changes of; empty for a document that was never saved. For an
		// Outliner scene: its model, empty for the built-in one.
		std::string m_DocumentPath;
		bool m_IsOutlinerScene = false; // else a material document
		std::string m_ScenePath; // of an Outliner scene: OutlinerPanel::m_ScenePath
		platform::FileStamp m_DocumentStamp; // what that file held when the lost run last read or wrote it
		i64 m_AutosaveTime = 0; // its last write, in the file system's clock
		bool m_IsDocumentSavedSince = false; // the document's file no longer holds what the lost run knew of it
	};

	struct AutosaveState
	{
		std::string m_Folder; // where autosave files go; empty: none is written
		u64 m_SessionId = 0; // part of the file names: tells the files of two runs apart
		u32 m_DocumentSerial = 0; // the document the fields below are about
		u32 m_WrittenRevision = 0; // its revision in the autosave file
		bool m_HasWritten = false; // m_WrittenRevision is on disk
		bool m_IsWrittenUnattended = false; // a test's switch: scripted runs write none otherwise
		f32 m_WaitedSeconds = 0.0f; // time with changes that no file holds
		// the autosave file of this document; empty: there is none to remove
		std::string m_WrittenPath;
		// autosave files this run wrote a recovery record for
		std::vector<std::string> m_RecordedAutosaves;
		std::vector<RecoveryOffer> m_RecoveryOffers; // not answered yet, newest first
	};

	// What the timer needs to know about the open document.
	struct AutosaveDocument
	{
		u32 m_Serial = 0; // Workspace::m_DocumentSerial
		u32 m_Revision = 0;
		bool m_IsModified = false;
	};

	// An interval as a settings file gave it: off stays off, anything shorter than the minimum becomes the minimum.
	u32 ValidAutosaveInterval(u32 seconds);

	// Adds `elapsedSeconds` and returns true when an autosave is due: the interval has passed while the document had
	// unsaved changes that the autosave file does not hold. The wait then starts again.
	bool AdvanceAutosaveTimer(AutosaveState& state, const AutosaveDocument& document, u32 intervalSeconds, f32 elapsedSeconds);

	// What a successful autosave leaves behind.
	void RecordAutosave(AutosaveState& state, const AutosaveDocument& document, std::string_view path);

	// "<folder>/<document name or untitled>_<session>-<serial>_autosave.<extension>", and with a `repeat` above 0
	// "..._<session>-<serial>-<repeat>_autosave.<extension>".
	std::string AutosaveFilePath
	(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial,
		u32 repeat = 0,
		std::string_view extension = DOCUMENT_FILE_EXTENSION
	);

	// The first of those paths, `repeat` counting up, where there is no file: an autosave never takes the place of a file
	// that is there already, such as one of an earlier run. Empty when all AUTOSAVE_NAME_ATTEMPTS are taken.
	std::string FreeAutosaveFilePath
	(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial,
		std::string_view extension = DOCUMENT_FILE_EXTENSION
	);

	// After a save of the document `documentSerial` to `savedPath`: the autosave file to remove, which the state then
	// forgets. Empty when that document has none, or when the save went to the autosave file itself.
	std::string TakeAutosaveToRemove(AutosaveState& state, u32 documentSerial, std::string_view savedPath);

	// ---- Recovery -----------------------------------------------------------------------------------------------------------
	// Each autosave file has a record beside it that says which document it is of and which run wrote it. A save of that
	// document, an undo back to its saved state, another document in its place, Discard on the offer and a clean exit
	// remove the record; the record of a run that crashed stays.

	// What the file system and the process list say about one record.
	struct RecoveryFacts
	{
		bool m_IsOfThisRun = false;
		bool m_IsWriterRunning = false; // another process that wrote it is still open
		bool m_HasAutosaveFile = false;
		bool m_HasDocumentFile = false; // false too for a document that was never saved
		// The document's file holds the same document as the autosave: there is nothing to recover. The contents say so and
		// not the times of the files, which a copy, an archive or another clock changes.
		bool m_IsAutosaveInDocument = false;
	};

	// True when the run that wrote the autosave is gone and the document's file is missing or lacks something the autosave
	// holds. A document file that was saved again since does not prevent the offer: the offer says so, and recovering leaves
	// that file alone.
	bool ShouldOfferRecovery(const RecoveryFacts& facts);

	// Appends RECOVERY_RECORD_SUFFIX to the autosave path.
	std::string RecoveryRecordPath(std::string_view autosavePath);

	// The autosave file a record path belongs to: a part of `recordPath`. Empty when that is not the path of a record.
	std::string_view AutosavePathOfRecord(std::string_view recordPath);

	// The autosave file of the document `documentSerial`; empty: it has none.
	std::string FindWrittenAutosave(const AutosaveState& state, u32 documentSerial);

	// Notes that this run wrote the record of `autosavePath`.
	void RememberRecoveryRecord(AutosaveState& state, std::string_view autosavePath);

	// Drops that note and returns whether there was one: only then is the record this run's to remove.
	bool ForgetRecoveryRecord(AutosaveState& state, std::string_view autosavePath);

	// When the process under `processNumber` started, in the system's own units (Windows: its creation time; Linux and
	// Android: clock ticks since the boot), so only equal or not means anything. 0 when it cannot be read.
	u64 ProcessStartTime(u32 processNumber);

	enum class ProcessAccess : u8
	{
		NOT_RUNNING,
		ALLOWED,
		DENIED, // it runs, and belongs to another user or to the system
	};

	// Whether the process found under a recorded number is the one that was recorded. The system reuses the numbers of
	// processes that are gone, so two known start times (0: unknown) that differ mean another process. A process that denies
	// access and also hides its start time (a service on Windows, another app on Android) is another one too: the editor's
	// own processes hide neither from each other.
	bool IsRecordedProcess(ProcessAccess access, u64 startTime, u64 recordedStartTime);

	// Whether the process recorded with this number and start time (ProcessStartTime; 0: unknown) still runs and is not this
	// process. Applies IsRecordedProcess to the process that has the number now.
	bool IsOtherProcessRunning(u32 processNumber, u64 recordedStartTime);
} // namespace editor
