// Source/Editor/FileHandling.cpp
#include "Editor/FileHandling.h"

#include <algorithm>
#include <utility>

#include "Editor/DocumentFile.h"
#include "Platform/FileRead.h"

namespace
{
#if defined(_WIN32)
	constexpr std::string_view PATH_SEPARATORS = "/\\";
#else
	constexpr std::string_view PATH_SEPARATORS = "/";
#endif
	constexpr std::string_view UNNAMED_DOCUMENT = "untitled"; // in the autosave name of a document without a file

	// The file name of `path` without its folder and extension.
	std::string_view FileStem(std::string_view path)
	{
		const std::size_t separator = path.find_last_of(PATH_SEPARATORS);
		const std::string_view name = separator == std::string_view::npos ? path : path.substr(separator + 1);
		const std::size_t dot = name.find_last_of('.');
		return dot == std::string_view::npos || dot == 0 ? name : name.substr(0, dot);
	}

	// A character as paths compare it.
	char ComparablePathCharacter(char character)
	{
#if defined(_WIN32)
		if (character == '\\')
		{
			return '/';
		}

		if (character >= 'A' && character <= 'Z')
		{
			return static_cast<char>(character - 'A' + 'a');
		}
#endif
		return character;
	}
} // namespace

namespace editor
{
	FileShortcut ChooseFileShortcut(const FileShortcutKeys& keys)
	{
		if (keys.m_IsTextInputActive || keys.m_IsQuestionOpen)
		{
			return FileShortcut::NONE;
		}

		if (!keys.m_IsControlDown || keys.m_IsShiftDown || keys.m_IsAltDown)
		{
			return FileShortcut::NONE;
		}

		if (keys.m_WasSavePressed)
		{
			return FileShortcut::SAVE_DOCUMENT;
		}

		if (keys.m_WasOpenPressed)
		{
			return FileShortcut::OPEN_DOCUMENT;
		}

		return keys.m_WasNewPressed ? FileShortcut::NEW_DOCUMENT : FileShortcut::NONE;
	}

	bool IsSameFilePath(std::string_view first, std::string_view second)
	{
		return std::ranges::equal(first, second, {}, ComparablePathCharacter, ComparablePathCharacter);
	}

	void AddRecentFile(std::vector<std::string>& recentFiles, std::string_view path)
	{
		if (path.empty())
		{
			return;
		}

		const std::string added(path); // `path` may be an entry of the list
		RemoveRecentFile(recentFiles, added);
		recentFiles.insert(recentFiles.begin(), added);

		if (recentFiles.size() > RECENT_FILE_CAPACITY)
		{
			recentFiles.resize(RECENT_FILE_CAPACITY);
		}
	}

	void RemoveRecentFile(std::vector<std::string>& recentFiles, std::string_view path)
	{
		const std::string removed(path); // `path` may be an entry of the list
		std::erase_if(recentFiles, [&removed](const std::string& entry) { return IsSameFilePath(entry, removed); });
	}

	void CleanRecentFiles(std::vector<std::string>& recentFiles)
	{
		std::vector<std::string> cleaned;
		for (const std::string& entry : recentFiles)
		{
			const bool isKnown = std::ranges::any_of
			(
				cleaned,
				[&entry](const std::string& kept) { return IsSameFilePath(kept, entry); }
			);
			if (!entry.empty() && !isKnown && cleaned.size() < RECENT_FILE_CAPACITY)
			{
				cleaned.push_back(entry);
			}
		}

		recentFiles = std::move(cleaned);
	}

	bool IsFileMissing(const char* path)
	{
		std::vector<u8> bytes;
		return platform::ReadWholeFile(path, bytes) == platform::PlatformStatus::NOT_FOUND;
	}

	u32 ValidAutosaveInterval(u32 seconds)
	{
		return seconds == AUTOSAVE_OFF ? AUTOSAVE_OFF : std::max(seconds, MINIMUM_AUTOSAVE_INTERVAL_SECONDS);
	}

	bool AdvanceAutosaveTimer(
		AutosaveState& state,
		const AutosaveDocument& document,
		u32 intervalSeconds,
		f32 elapsedSeconds
	)
	{
		if (document.m_Serial != state.m_DocumentSerial)
		{
			// The file of the document before stays: it may be the only copy of changes that were discarded.
			state.m_DocumentSerial = document.m_Serial;
			state.m_WrittenRevision = 0;
			state.m_HasWritten = false;
			state.m_WaitedSeconds = 0.0f;
			state.m_WrittenPath.clear();
		}

		const bool isOnDisk = state.m_HasWritten && document.m_Revision == state.m_WrittenRevision;
		if (intervalSeconds == AUTOSAVE_OFF || !document.m_IsModified || isOnDisk)
		{
			state.m_WaitedSeconds = 0.0f;
			return false;
		}

		state.m_WaitedSeconds += elapsedSeconds;
		if (state.m_WaitedSeconds < static_cast<f32>(intervalSeconds))
		{
			return false;
		}

		state.m_WaitedSeconds = 0.0f;
		return true;
	}

	void RecordAutosave(AutosaveState& state, const AutosaveDocument& document, std::string_view path)
	{
		state.m_DocumentSerial = document.m_Serial;
		state.m_WrittenRevision = document.m_Revision;
		state.m_HasWritten = true;
		state.m_WrittenPath = path;
	}

	std::string AutosaveFilePath(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial,
		u32 repeat
	)
	{
		const std::string_view stem = FileStem(documentPath);
		std::string path(folder);
		if (!path.empty() && PATH_SEPARATORS.find(path.back()) == std::string_view::npos)
		{
			path += '/';
		}

		path += stem.empty() ? UNNAMED_DOCUMENT : stem;
		path += '_' + std::to_string(sessionId) + '-' + std::to_string(documentSerial);
		if (repeat > 0)
		{
			path += '-' + std::to_string(repeat);
		}

		path += AUTOSAVE_NAME_SUFFIX;
		path += '.';
		path += DOCUMENT_FILE_EXTENSION;
		return path;
	}

	std::string FreeAutosaveFilePath(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial
	)
	{
		for (u32 repeat = 0; repeat < AUTOSAVE_NAME_ATTEMPTS; ++repeat)
		{
			std::string path = AutosaveFilePath(folder, documentPath, sessionId, documentSerial, repeat);
			if (IsFileMissing(path.c_str()))
			{
				return path;
			}
		}

		return "";
	}

	std::string TakeAutosaveToRemove(AutosaveState& state, u32 documentSerial, std::string_view savedPath)
	{
		if (documentSerial != state.m_DocumentSerial || state.m_WrittenPath.empty())
		{
			return "";
		}

		std::string path = std::exchange(state.m_WrittenPath, std::string());
		state.m_HasWritten = false;
		if (IsSameFilePath(path, savedPath))
		{
			return ""; // the user saved over it: it is their file now
		}

		return path;
	}
} // namespace editor
