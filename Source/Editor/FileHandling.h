// Source/Editor/FileHandling.h
// The decisions of the editor's file handling over plain data: which file command the keyboard asks for, the list of
// recent files, and when and where an autosave is written. Paths are UTF-8.
// Paradigm: DOD. Plain structs and free functions, no state of its own.
// Who calls it: the workspace (Workspace.cpp, DocumentFile.cpp), tests.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"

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

	// ---- Recent files -------------------------------------------------------------------------------------------------------
	constexpr u32 RECENT_FILE_CAPACITY = 10;

	// Whether two paths are spelled as the same file. On Windows both separators are one and ASCII letters have no case;
	// elsewhere the text must be equal. Links and relative steps are not resolved.
	bool IsSameFilePath(std::string_view first, std::string_view second);
	// Puts `path` first (newest), drops its older entry and cuts the list to RECENT_FILE_CAPACITY. An empty path changes
	// nothing. `path` may be an entry of the list.
	void AddRecentFile(std::vector<std::string>& recentFiles, std::string_view path);
	void RemoveRecentFile(std::vector<std::string>& recentFiles, std::string_view path);
	// A list as a settings file gave it: without empty and repeated entries, cut to the capacity, in the same order.
	void CleanRecentFiles(std::vector<std::string>& recentFiles);
	// True when there is no file at `path`. A file that cannot be read for another reason is not missing.
	bool IsFileMissing(const char* path);

	// ---- Autosave -----------------------------------------------------------------------------------------------------------
	// A copy of the unsaved changes in a file of its own, written on a timer. It never takes the place of the document's
	// file and does not count as a save.
	constexpr u32 AUTOSAVE_OFF = 0; // an interval: write none
	constexpr u32 DEFAULT_AUTOSAVE_INTERVAL_SECONDS = 2 * 60; // Blender's default
	constexpr u32 MINIMUM_AUTOSAVE_INTERVAL_SECONDS = 10;
	constexpr const char* AUTOSAVE_NAME_SUFFIX = "_autosave"; // ends the file name, before the extension
	constexpr u32 AUTOSAVE_NAME_ATTEMPTS = 1000; // names FreeAutosaveFilePath tries before it gives up

	struct AutosaveState
	{
		std::string m_Folder; // where autosave files go; empty: none is written
		u64 m_SessionId = 0; // part of the file names: tells the files of two runs apart
		u32 m_DocumentSerial = 0; // the document the fields below are about
		u32 m_WrittenRevision = 0; // its revision in the autosave file
		bool m_HasWritten = false; // m_WrittenRevision is on disk
		f32 m_WaitedSeconds = 0.0f; // time with changes that no file holds
		std::string m_WrittenPath; // the autosave file of this document; empty: there is none to remove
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
	bool AdvanceAutosaveTimer(
		AutosaveState& state,
		const AutosaveDocument& document,
		u32 intervalSeconds,
		f32 elapsedSeconds
	);
	// What a successful autosave leaves behind.
	void RecordAutosave(AutosaveState& state, const AutosaveDocument& document, std::string_view path);
	// "<folder>/<document name or untitled>_<session>-<serial>_autosave.prismdoc", and with a `repeat` above 0
	// "..._<session>-<serial>-<repeat>_autosave.prismdoc".
	std::string AutosaveFilePath(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial,
		u32 repeat = 0
	);
	// The first of those paths, `repeat` counting up, where there is no file: an autosave never takes the place of a file
	// that is there already, such as one of an earlier run. Empty when all AUTOSAVE_NAME_ATTEMPTS are taken.
	std::string FreeAutosaveFilePath(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial
	);
	// After a save of the document `documentSerial` to `savedPath`: the autosave file to remove, which the state then
	// forgets. Empty when that document has none, or when the save went to the autosave file itself.
	std::string TakeAutosaveToRemove(AutosaveState& state, u32 documentSerial, std::string_view savedPath);
} // namespace editor
