// Source/Editor/FileHandling.cpp

#include "Editor/FileHandling.h"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

#include "Platform/ContentURI.h"
#include "Platform/FilePath.h"
#include "Platform/FileRead.h"
#include "Platform/ProcessNumber.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <limits>

#include <signal.h>
#include <unistd.h>
#endif

namespace
{
#if defined(_WIN32)
	constexpr std::string_view PATH_SEPARATORS = "/\\";
#else
	constexpr std::string_view PATH_SEPARATORS = "/";
#endif
	// Stands for the document's name in the autosave name of a document without a file.
	constexpr std::string_view UNNAMED_DOCUMENT = "untitled";
	// The most bytes of the document's name that go into the autosave name. With the run, the numbers and the suffixes added,
	// the whole name stays well under the 255 bytes a file name may have.
	constexpr std::size_t MAX_AUTOSAVE_STEM_BYTES = 100;

	// The file name of `path` without its folder and extension.
	std::string_view FileStem(std::string_view path)
	{
		const std::size_t separator = path.find_last_of(PATH_SEPARATORS);
		const std::string_view name = separator == std::string_view::npos ? path : path.substr(separator + 1);

		const std::size_t dot = name.find_last_of('.');

		const bool isWithoutExtension = dot == std::string_view::npos || dot == 0;

		if (isWithoutExtension)
		{
			return name;
		}

		return name.substr(0, dot);
	}

	// What an autosave file is named after: the document's name, shortened only when it is too long for that. The last
	// segment of an Android document's URI holds its folders too, percent-encoded, so those are dropped first; a name still
	// too long is cut at the start of a character. Two names cut alike get different files: FreeAutosaveFilePath counts up.
	std::string_view AutosaveStem(std::string_view documentPath)
	{
		std::string_view stem = FileStem(documentPath);

		if (stem.size() <= MAX_AUTOSAVE_STEM_BYTES)
		{
			return stem;
		}

		const std::size_t folderEnd = stem.rfind("%2F");

		if (folderEnd != std::string_view::npos)
		{
			stem.remove_prefix(folderEnd + 3);
		}

		if (stem.size() <= MAX_AUTOSAVE_STEM_BYTES)
		{
			return stem;
		}

		std::size_t cut = MAX_AUTOSAVE_STEM_BYTES;

		while (cut > 0 && (stem[cut] & 0xC0) == 0x80)
		{
			--cut;
		}

		return stem.substr(0, cut);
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

	// Whether a process runs under the number, and whether this one may touch it.
	editor::ProcessAccess AccessOfProcess(u32 processNumber)
	{
#if defined(_WIN32)
		const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, processNumber);

		if (process == nullptr)
		{
			return GetLastError() == ERROR_ACCESS_DENIED ? editor::ProcessAccess::DENIED : editor::ProcessAccess::NOT_RUNNING;
		}

		const bool isRunning = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
		CloseHandle(process);

		return isRunning ? editor::ProcessAccess::ALLOWED : editor::ProcessAccess::NOT_RUNNING;
#else
		// A larger number would turn negative, which names a group of processes.
		if (processNumber > static_cast<u32>(std::numeric_limits<pid_t>::max()))
		{
			return editor::ProcessAccess::NOT_RUNNING;
		}

		// Signal 0 sends nothing: it only asks whether the process is there.
		if (kill(static_cast<pid_t>(processNumber), 0) == 0)
		{
			return editor::ProcessAccess::ALLOWED;
		}

		return errno == EPERM ? editor::ProcessAccess::DENIED : editor::ProcessAccess::NOT_RUNNING;
#endif
	}

#if !defined(_WIN32)
	// /proc/<number>/stat holds the process number, the program's name in brackets and then one field after another.
	constexpr u32 FIRST_FIELD_AFTER_NAME = 3; // as the fields are numbered, from 1
	constexpr u32 START_TIME_FIELD = 22;
	// bytes: more than the fields up to the start time take
	constexpr std::size_t PROCESS_STAT_CAPACITY = 1024;

	// The start time field of that file; 0 when there is none to read.
	u64 ReadProcessStatStartTime(u32 processNumber)
	{
		const std::string path = "/proc/" + std::to_string(processNumber) + "/stat";
		// Read here and not with platform::ReadWholeFile: the fields wanted fit a small buffer, so nothing is allocated.
		std::FILE* file = std::fopen(path.c_str(), "rb");

		if (file == nullptr)
		{
			return 0;
		}

		char text[PROCESS_STAT_CAPACITY];
		const std::string_view line(text, std::fread(text, 1, sizeof text, file));
		std::fclose(file);

		// The name may hold spaces and brackets itself: the fields are counted from the last ')'.
		std::size_t space = line.rfind(')');

		for (u32 field = FIRST_FIELD_AFTER_NAME; field <= START_TIME_FIELD && space != std::string_view::npos; ++field)
		{
			space = line.find(' ', space + 1);
		}

		if (space == std::string_view::npos)
		{
			return 0;
		}

		u64 startTime = 0;
		const std::from_chars_result result = std::from_chars(line.data() + space + 1, line.data() + line.size(), startTime);

		return result.ec == std::errc() ? startTime : 0;
	}
#endif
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

	std::string MakeAbsolutePathText(const std::string& path)
	{
		const bool isEmptyPath = path.empty();
		const bool isContentURI = platform::IsContentURI(path.c_str());

		if (isEmptyPath || isContentURI)
		{
			return path;
		}

		std::error_code error;
		const std::filesystem::path givenPath(reinterpret_cast<const char8_t*>(path.c_str())); // the result is stored and shown
		const std::filesystem::path absolutePath = std::filesystem::absolute(givenPath, error);

		return error ? path : platform::MakePathText(absolutePath);
	}

	bool IsSamePathText(const std::string& first, const std::string& second)
	{
		const std::filesystem::path firstPath(reinterpret_cast<const char8_t*>(first.c_str()));
		const std::filesystem::path secondPath(reinterpret_cast<const char8_t*>(second.c_str()));

		return firstPath.lexically_normal().generic_u8string() == secondPath.lexically_normal().generic_u8string();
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
		std::erase_if
		(
			recentFiles,
			[&removed](const std::string& entry) { return IsSameFilePath(entry, removed); }
		);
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

			const bool hasEntry = !entry.empty();
			const std::size_t keptCount = cleaned.size();

			if (hasEntry && !isKnown && keptCount < RECENT_FILE_CAPACITY)
			{
				cleaned.push_back(entry);
			}
		}

		recentFiles = std::move(cleaned);
	}

	bool IsFileMissing(const char* path)
	{
		if (path == nullptr || path[0] == '\0')
		{
			return false;
		}

		// A content:// URI is not a file system path: only its handler can say whether it exists.
		if (platform::IsContentURI(path))
		{
			std::vector<u8> bytes;

			return platform::ReadWholeFile(path, bytes) == platform::PlatformStatus::NOT_FOUND;
		}

#if defined(_WIN32)
		// No file can be named by text that is not UTF-8 (a settings file saved in another code page holds such text), and
		// the path conversion below throws on it.
		const bool isUTF8 = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0) > 0;

		if (!isUTF8)
		{
			return true;
		}
#endif

		// A status call, not a read: the file is not loaded just to learn that it exists.
		std::error_code error;
		const std::filesystem::file_status status = std::filesystem::status(platform::MakeFilePath(path), error);

		return status.type() == std::filesystem::file_type::not_found;
	}

	std::string FreeReplacedFilePath(std::string_view path)
	{
		const std::string first = std::string(path) + REPLACED_FILE_SUFFIX;

		for (u32 attempt = 1; attempt <= REPLACED_NAME_ATTEMPTS; ++attempt)
		{
			std::string candidate = attempt == 1 ? first : first + '-' + std::to_string(attempt);

			if (IsFileMissing(candidate.c_str()))
			{
				return candidate;
			}
		}

		return "";
	}

	BackupRestoreOp ChooseBackupRestore(bool isOldBackupSetAside, bool isNewBackupWritten)
	{
		if (isOldBackupSetAside)
		{
			return BackupRestoreOp::RESTORE_SET_ASIDE_BACKUP;
		}

		return isNewBackupWritten ? BackupRestoreOp::REMOVE_NEW_BACKUP : BackupRestoreOp::NONE;
	}

	u32 ValidAutosaveInterval(u32 seconds)
	{
		return seconds == AUTOSAVE_OFF
			? AUTOSAVE_OFF
			: std::max(seconds, MINIMUM_AUTOSAVE_INTERVAL_SECONDS);
	}

	bool AdvanceAutosaveTimer(AutosaveState& state, const AutosaveDocument& document, u32 intervalSeconds, f32 elapsedSeconds)
	{
		if (document.m_Serial != state.m_DocumentSerial)
		{
			// The autosave file of the previous document stays: it may be the only copy of changes that were discarded.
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

	std::string AutosaveFilePath
	(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial,
		u32 repeat,
		std::string_view extension
	)
	{
		const std::string_view stem = AutosaveStem(documentPath);
		std::string path(folder);

		const bool hasFolder = !path.empty();

		if (hasFolder)
		{
			const bool endsWithSeparator = PATH_SEPARATORS.find(path.back()) != std::string_view::npos;

			if (!endsWithSeparator)
			{
				path += '/';
			}
		}

		path += stem.empty() ? UNNAMED_DOCUMENT : stem;
		path += '_' + std::to_string(sessionId) + '-' + std::to_string(documentSerial);

		if (repeat > 0)
		{
			path += '-' + std::to_string(repeat);
		}

		path += AUTOSAVE_NAME_SUFFIX;
		path += '.';
		path += extension;

		return path;
	}

	std::string FreeAutosaveFilePath
	(
		std::string_view folder,
		std::string_view documentPath,
		u64 sessionId,
		u32 documentSerial,
		std::string_view extension
	)
	{
		for (u32 repeat = 0; repeat < AUTOSAVE_NAME_ATTEMPTS; ++repeat)
		{
			std::string path = AutosaveFilePath(folder, documentPath, sessionId, documentSerial, repeat, extension);

			if (IsFileMissing(path.c_str()))
			{
				return path;
			}
		}

		return "";
	}

	std::string TakeAutosaveToRemove(AutosaveState& state, u32 documentSerial, std::string_view savedPath)
	{
		const bool hasWrittenPath = !state.m_WrittenPath.empty();

		if (documentSerial != state.m_DocumentSerial || !hasWrittenPath)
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

	bool ShouldOfferRecovery(const RecoveryFacts& facts)
	{
		if (facts.m_IsOfThisRun || facts.m_IsWriterRunning || !facts.m_HasAutosaveFile)
		{
			return false;
		}

		return !facts.m_HasDocumentFile || !facts.m_IsAutosaveInDocument;
	}

	std::string RecoveryRecordPath(std::string_view autosavePath)
	{
		return std::string(autosavePath) + RECOVERY_RECORD_SUFFIX;
	}

	std::string_view AutosavePathOfRecord(std::string_view recordPath)
	{
		const std::string_view suffix = RECOVERY_RECORD_SUFFIX;

		const std::size_t recordLength = recordPath.size();
		const std::size_t suffixLength = suffix.size();
		const bool hasSuffix = recordPath.ends_with(suffix);

		if (recordLength <= suffixLength || !hasSuffix)
		{
			return {};
		}

		return recordPath.substr(0, recordLength - suffixLength);
	}

	std::string FindWrittenAutosave(const AutosaveState& state, u32 documentSerial)
	{
		return documentSerial == state.m_DocumentSerial ? state.m_WrittenPath : std::string();
	}

	void RememberRecoveryRecord(AutosaveState& state, std::string_view autosavePath)
	{
		const std::string added(autosavePath); // `autosavePath` may be an entry of the list
		ForgetRecoveryRecord(state, added);
		state.m_RecordedAutosaves.push_back(added);
	}

	bool ForgetRecoveryRecord(AutosaveState& state, std::string_view autosavePath)
	{
		const std::string forgotten(autosavePath); // `autosavePath` may be an entry of the list
		const std::size_t erasedCount = std::erase_if
		(
			state.m_RecordedAutosaves,
			[&forgotten](const std::string& recorded) { return IsSameFilePath(recorded, forgotten); }
		);

		return erasedCount > 0;
	}

	u64 ProcessStartTime(u32 processNumber)
	{
#if defined(_WIN32)
		const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processNumber);

		if (process == nullptr)
		{
			return 0;
		}

		FILETIME creationTime = {};
		FILETIME exitTime = {};
		FILETIME kernelTime = {};
		FILETIME userTime = {};
		const BOOL isRead = GetProcessTimes(process, &creationTime, &exitTime, &kernelTime, &userTime);

		CloseHandle(process);

		if (isRead == FALSE)
		{
			return 0;
		}

		return (static_cast<u64>(creationTime.dwHighDateTime) << 32) | creationTime.dwLowDateTime;
#else
		return ReadProcessStatStartTime(processNumber);
#endif
	}

	bool IsRecordedProcess(ProcessAccess access, u64 startTime, u64 recordedStartTime)
	{
		if (access == ProcessAccess::NOT_RUNNING)
		{
			return false;
		}

		if (startTime == 0)
		{
			return access == ProcessAccess::ALLOWED;
		}

		return recordedStartTime == 0 || startTime == recordedStartTime;
	}

	bool IsOtherProcessRunning(u32 processNumber, u64 recordedStartTime)
	{
		const u32 ownProcessNumber = platform::CurrentProcessNumber();

		if (processNumber == 0 || processNumber == ownProcessNumber)
		{
			return false;
		}

		const u64 startTime = ProcessStartTime(processNumber); // first: a process that ends in between is not running

		return IsRecordedProcess(AccessOfProcess(processNumber), startTime, recordedStartTime);
	}
} // namespace editor
