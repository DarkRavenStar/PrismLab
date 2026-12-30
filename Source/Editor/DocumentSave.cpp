// Source/Editor/DocumentSave.cpp

#include "Editor/DocumentSave.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#include "Core/ErrorText.h"
#include "Core/Log.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/FileHandling.h"
#include "Editor/Workspace.h"
#include "Platform/ContentURI.h"
#include "Platform/FilePath.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Platform/ProcessNumber.h"

namespace
{
	// True when no slot of the pool was ever freed: the live slots are 0..count-1, every one in its first generation, and none is
	// retired (an undone addition: redo revives it, but a rebuilt graph hands it out as free). Only then does a graph rebuilt from
	// the file (slots handed out in file order) hold the same handles as the live one.
	template <typename Tag>
	bool IsPoolCompact(const core::HandlePool<Tag>& pool)
	{
		const core::SlotTable& slots = pool.m_Slots;

		for (u32 slot = 0; slot < slots.m_Capacity; ++slot)
		{
			const bool isInUse = core::IsSlotInUse(slots, slot);
			const bool isRetired = slots.m_Rows[slot].m_NextFreeOrState == core::SLOT_STATE_RETIRED;

			const u32 generation = core::GetSlotGeneration(slots, slot);

			if (isRetired || isInUse != (slot < slots.m_Count) || generation != 1)
			{
				return false;
			}
		}

		return true;
	}

	// An undo history targets graph slots and generations, which only a compact graph reproduces on load (see SaveUndoFile).
	bool IsGraphLayoutReproducible(const graph::Graph& graph)
	{
		const bool areNodesCompact = IsPoolCompact(graph.m_Nodes.m_Pool);

		if (!areNodesCompact)
		{
			return false;
		}

		const bool areSocketsCompact = IsPoolCompact(graph.m_Sockets.m_Pool);

		if (!areSocketsCompact)
		{
			return false;
		}

		const bool areLinksCompact = IsPoolCompact(graph.m_Links.m_Pool);

		return areLinksCompact;
	}

	// False when the socket table of this compact graph grew while a few of its slots were still free. The older slot
	// order gave the new slots out before those, so a file written with it has other slots for the same sockets.
	bool HasSocketOrderOfOlderBuilds(const graph::Graph& graph)
	{
		const u32 nodeCount = graph.m_Nodes.m_Pool.m_Slots.m_Count;
		u32 capacity = graph::GraphDesc{}.m_SocketCapacity;
		u32 socketCount = 0;

		for (u32 node = 0; node < nodeCount; ++node)
		{
			const u32 usedBefore = socketCount;

			for (u32 socket = graph.m_Nodes.m_FirstSocket[node]; socket != graph::INVALID_SLOT_INDEX;
				 socket = graph.m_Sockets.m_NextSocket[socket])
			{
				++socketCount;
			}

			const bool isGrown = socketCount > capacity;

			if (isGrown && usedBefore != capacity)
			{
				return false;
			}

			// as ReserveFreeSlots grows a full table
			capacity = isGrown ? std::max(capacity * 2, socketCount) : capacity;
		}

		return true;
	}

	// What this build can load from an undo file of a material document.
	undo::UndoFileContext MakeMaterialUndoContext
	(
		const reflect::Registry& registry,
		const graph::Graph& graph,
		u64 documentHash
	)
	{
		static const undo::ChangeDomain* const DOMAINS[] =
		{
			&graph::GRAPH_CHANGES,
			&editor::GRAPH_DOCUMENT_CHANGES,
		};

		const bool isOrderKept = HasSocketOrderOfOlderBuilds(graph);

		return
		{
			.m_Domains = DOMAINS,
			.m_Registry = &registry,
			.m_DocumentHash = documentHash,
			.m_Version = isOrderKept ? undo::UNDO_FILE_VERSION : undo::UNDO_FILE_VERSION_GROWN_TABLE,
		};
	}

	// The text of the document's file; false with `error` set when it must not be written.
	bool SerializeDocument
	(
		const reflect::Registry& registry,
		const editor::MaterialDocument& document,
		std::string& text,
		std::string* error
	)
	{
		const editor::DocumentFile file = editor::DescribeDocumentFile(document);

		// a file that Open would refuse is not written: it would replace one that opens
		if (!editor::ValidateDocumentFile(file, error))
		{
			return false;
		}

		text = editor::WriteDocumentText(registry, file);

		if (text.empty())
		{
			core::SetErrorText(error, "editor::DocumentFile is not registered");

			return false;
		}

		return true;
	}

	// After a save that failed: puts the backup back as it was. When the old backup cannot be renamed back, `error` also says
	// where it is.
	void RestoreBackup
	(
		editor::BackupRestoreOp restore,
		const std::string& backupPath,
		const std::string& setAsidePath,
		std::string* error
	)
	{
		if (restore == editor::BackupRestoreOp::REMOVE_NEW_BACKUP)
		{
			std::error_code ignored; // the save has failed already, and its error says why
			std::filesystem::remove(platform::MakeFilePath(backupPath), ignored);

			return;
		}

		if (restore != editor::BackupRestoreOp::RESTORE_SET_ASIDE_BACKUP)
		{
			return;
		}

		const bool isRestored = platform::RenameFile(setAsidePath, backupPath);

		if (isRestored || error == nullptr)
		{
			return;
		}

		*error += "; the previous backup is at " + setAsidePath;
	}

	// How long ago the file was written; 0 when that is not known or its time lies in the future.
	u64 FileAgeMilliseconds(const std::string& path)
	{
		std::error_code error;
		const std::filesystem::file_time_type written = std::filesystem::last_write_time(platform::MakeFilePath(path), error);

		if (error)
		{
			return 0;
		}

		const auto age = std::filesystem::file_time_type::clock::now() - written;
		const i64 milliseconds = static_cast<i64>(std::chrono::duration_cast<std::chrono::milliseconds>(age).count());

		return static_cast<u64>(std::max<i64>(milliseconds, 0));
	}

	// For a path that has an extension: true when the text after the last dot is part of the name and not a file type, as in
	// "rust 1.2", "rust v1.2b", "rust 1.2 dark".
	bool IsDotInsideName(const std::filesystem::path& path)
	{
		constexpr size_t FIRST_CHARACTER = 1; // behind the dot
		const std::filesystem::path extension = path.extension();
		const std::filesystem::path::string_type& text = extension.native();
		const bool isDotLast = text.size() <= FIRST_CHARACTER;

		if (isDotLast)
		{
			return true;
		}

		const bool startsWithDigit = text[FIRST_CHARACTER] >= '0' && text[FIRST_CHARACTER] <= '9';
		const bool hasSpace = std::ranges::find(text, std::filesystem::path::value_type(' ')) != text.end();

		return startsWithDigit || hasSpace;
	}

	// False when the recent file at `path` is gone: it leaves the list, and the log says so. `path` must not be an
	// entry of that list.
	bool CheckRecentFileExists(editor::Workspace& workspace, const char* path)
	{
		if (!editor::IsFileMissing(path))
		{
			return true;
		}

		LogToWorkspace(workspace, editor::LogLevel::WARN, "Not there any more, removed from the recent files: %s", path);

		editor::RemoveRecentFile(workspace.m_RecentFiles, path);

		return false;
	}
} // namespace

namespace editor
{
	bool WriteDocumentFile
	(
		const reflect::Registry& registry,
		const editor::MaterialDocument& document,
		const char* path,
		platform::FailedReplaceOp failedReplace,
		std::string* error,
		platform::FileStamp* stamp
	)
	{
		std::string text;

		if (!SerializeDocument(registry, document, text, error))
		{
			return false;
		}

		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::PlatformStatus status = platform::WriteFileAtomically(path, bytes, failedReplace);

		if (status != platform::PlatformStatus::OK)
		{
			core::SetErrorText
			(
				error,
				std::string("cannot write ") + path + " (" + platform::GetPlatformStatusName(status) + ")"
			);

			return false;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		return true;
	}

	std::string UndoFilePath(const char* documentPath)
	{
		return std::string(documentPath) + UNDO_FILE_SUFFIX;
	}

	bool SaveUndoFile
	(
		const undo::UndoHistory& history,
		const undo::UndoFileContext& context,
		const char* documentPath,
		std::string* error
	)
	{
		std::vector<u8> bytes;
		const undo::UndoFileStatus written = undo::WriteHistory(history, context, bytes);

		if (written != undo::UndoFileStatus::OK)
		{
			core::SetErrorText
			(
				error,
				std::string("cannot save the undo history (") + undo::GetUndoFileStatusName(written) + ")"
			);

			return false;
		}

		const std::string path = UndoFilePath(documentPath);
		const platform::PlatformStatus status = platform::WriteFileAtomically(path.c_str(), bytes);

		if (status != platform::PlatformStatus::OK)
		{
			core::SetErrorText(error, "cannot write " + path + " (" + platform::GetPlatformStatusName(status) + ")");

			return false;
		}

		return true;
	}

	bool LoadUndoFile
	(
		undo::UndoHistory& history,
		const undo::UndoFileContext& context,
		const char* documentPath,
		std::string* error
	)
	{
		const std::string path = UndoFilePath(documentPath);
		std::vector<u8> bytes;

		if (platform::ReadWholeFile(path.c_str(), bytes, MAXIMUM_UNDO_FILE_BYTES) != platform::PlatformStatus::OK)
		{
			core::SetErrorText(error, "cannot read " + path);

			return false;
		}

		undo::UndoFileContext agedContext = context;
		agedContext.m_FileAgeMs = FileAgeMilliseconds(path);
		const undo::UndoFileStatus status = undo::ReadHistory(bytes, agedContext, history);

		if (status != undo::UndoFileStatus::OK)
		{
			core::SetErrorText(error, path + ": " + undo::GetUndoFileStatusName(status));

			return false;
		}

		return true;
	}

	// Step 1 of a save: moves the old backup, if there is one, to `setAsidePath`. `hasOldBackup` tells whether there was one.
	static bool SetAsideOldBackup
	(
		const std::string& backupPath,
		const std::string& setAsidePath,
		bool& hasOldBackup,
		std::string* error
	)
	{
		std::error_code statusError; // the type below says all that is needed
		const std::filesystem::file_type backupType =
			std::filesystem::status(platform::MakeFilePath(backupPath), statusError).type();

		hasOldBackup = backupType == std::filesystem::file_type::regular;

		if (!hasOldBackup && backupType != std::filesystem::file_type::not_found)
		{
			core::SetErrorText(error, "cannot write " + backupPath + ": what is there is not a file that can be replaced");

			return false;
		}

		// Nothing has changed if the old backup cannot be moved.
		bool isSetAside = true; // with no old backup there is nothing to move

		if (hasOldBackup)
		{
			isSetAside = platform::RenameFile(backupPath, setAsidePath);
		}

		if (!isSetAside)
		{
			core::SetErrorText(error, "cannot write " + backupPath + ": the old backup cannot be moved to " + setAsidePath);

			return false;
		}

		return true;
	}

	// After the file was replaced: keeps both what the save read (`previous`) and what another program wrote since. When the
	// backup differs from `previous`, another program wrote it, and the next save would replace it. So the backup moves to a
	// file of its own, whose path `otherWritePath` receives, and `previous` becomes the backup. When the backup cannot be moved
	// it stays, `otherWritePath` receives its path and `previous` is not kept.
	static void KeepReplacedContent
	(
		const char* path,
		const std::string& backupPath,
		const std::vector<u8>& previous,
		bool hasNewBackup,
		std::string* otherWritePath
	)
	{
		const bool isBackupMissing = !hasNewBackup && IsFileMissing(backupPath.c_str());

		// the file was gone by the time it was replaced: what the save read is what there is to keep
		if (isBackupMissing)
		{
			const platform::PlatformStatus kept =
				platform::WriteFileAtomically(backupPath.c_str(), previous, platform::FailedReplaceOp::REMOVE_TEMPORARY);

			if (kept != platform::PlatformStatus::OK)
			{
				CORE_LOG_WARNING("cannot write %s", backupPath.c_str());
			}

			return;
		}

		std::vector<u8> replaced;
		const platform::PlatformStatus read = platform::ReadWholeFile(backupPath.c_str(), replaced);

		if (read != platform::PlatformStatus::OK)
		{
			CORE_LOG_WARNING
			(
				"cannot read %s back to see whether another program wrote %s during the save",
				backupPath.c_str(),
				path
			);

			return;
		}

		if (replaced == previous)
		{
			return;
		}

		std::string keptPath = editor::FreeReplacedFilePath(path);
		// a move, not a copy: a program that still writes to the file it holds open writes to what is kept
		const bool isKept = !keptPath.empty() && platform::RenameFile(backupPath, keptPath);

		if (isKept)
		{
			const platform::PlatformStatus restored =
				platform::WriteFileAtomically(backupPath.c_str(), previous, platform::FailedReplaceOp::REMOVE_TEMPORARY);

			if (restored != platform::PlatformStatus::OK)
			{
				CORE_LOG_WARNING("cannot write %s: what %s held before the save is not kept", backupPath.c_str(), path);
			}

			// The new backup is no more open to others than the file it held. Some file systems have no permissions.
			std::error_code permissionError;
			const std::filesystem::perms permissions =
				std::filesystem::status(platform::MakeFilePath(keptPath), permissionError).permissions();

			if (!permissionError)
			{
				std::filesystem::permissions(platform::MakeFilePath(backupPath), permissions, permissionError);
			}
		}

		if (otherWritePath != nullptr)
		{
			// what could not move is in the backup
			*otherWritePath = isKept ? std::move(keptPath) : backupPath;
		}
	}

	bool SaveDocumentFile
	(
		const reflect::Registry& registry,
		const editor::MaterialDocument& document,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp,
		std::string* otherWritePath,
		const SaveStep& beforeReplace
	)
	{
		if (otherWritePath != nullptr)
		{
			otherWritePath->clear();
		}

		// An Android SAF URI cannot take a sibling .bak file: the document is written without a backup.
		if (platform::IsContentURI(path))
		{
			return WriteDocumentFile(registry, document, path, platform::FailedReplaceOp::REMOVE_TEMPORARY, error, stamp);
		}

		std::vector<u8> previous;
		const platform::PlatformStatus readStatus = platform::ReadWholeFile(path, previous);

		if (readStatus == platform::PlatformStatus::NOT_FOUND) // a new file: there is nothing to keep
		{
			return WriteDocumentFile(registry, document, path, platform::FailedReplaceOp::KEEP_TEMPORARY, error, stamp);
		}

		if (readStatus != platform::PlatformStatus::OK)
		{
			core::SetErrorText
			(
				error,
				std::string("cannot read ") + path + " to back it up (" + platform::GetPlatformStatusName(readStatus) + ")"
			);

			return false;
		}

		std::string text;

		if (!SerializeDocument(registry, document, text, error))
		{
			return false;
		}

		const std::string backupPath = std::string(path) + BACKUP_FILE_SUFFIX;
		// Each process sets the backup aside under a name of its own: two editors saving one file cannot take each other's.
		const std::string setAsidePath =
			std::string(path) + SET_ASIDE_BACKUP_SUFFIX + "." + std::to_string(platform::CurrentProcessNumber());

		bool hasOldBackup = false;

		if (!SetAsideOldBackup(backupPath, setAsidePath, hasOldBackup, error))
		{
			return false;
		}

		if (beforeReplace.m_Run != nullptr)
		{
			beforeReplace.m_Run(beforeReplace.m_UserData);
		}

		// Step 2: the new content takes the place of the file, which becomes the backup.
		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::BackupWriteResult written = platform::WriteFileAtomicallyWithBackup(path, bytes, backupPath.c_str());

		if (written.m_Status != platform::PlatformStatus::OK)
		{
			const std::string refused = written.m_IsBackupRefused ? backupPath : std::string(path);
			core::SetErrorText
			(
				error,
				"cannot write " + refused + " (" + platform::GetPlatformStatusName(written.m_Status) + ")"
			);

			RestoreBackup(ChooseBackupRestore(hasOldBackup, written.m_HasBackup), backupPath, setAsidePath, error);

			return false;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		KeepReplacedContent(path, backupPath, previous, written.m_HasBackup, otherWritePath);

		if (hasOldBackup)
		{
			// the save has succeeded: a file that cannot be removed only stays behind
			std::error_code ignored;
			std::filesystem::remove(platform::MakeFilePath(setAsidePath), ignored);
		}

		return true;
	}

	std::unique_ptr<editor::MaterialDocument> LoadDocumentFile
	(
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		u32* skippedLinkCount,
		platform::FileStamp* stamp
	)
	{
		if (skippedLinkCount != nullptr)
		{
			*skippedLinkCount = 0;
		}

		std::string text;

		if (!platform::TryReadWholeFile(path, text, MAXIMUM_DOCUMENT_FILE_BYTES))
		{
			core::SetErrorText(error, std::string("cannot read ") + path);

			return nullptr;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		editor::DocumentFile file;

		if (!ReadDocumentText(registry, text, file, error))
		{
			return nullptr;
		}

		return BuildDocumentFromFile(file, nullptr, error, skippedLinkCount);
	}

	const editor::MaterialDocument* AsMaterialDocument(const editor::Workspace& workspace)
	{
		const editor::IDocument* document = workspace.m_Document.get();

		if (document == nullptr)
		{
			return nullptr;
		}

		const bool isMaterial = std::strcmp(document->TypeName(), DOCUMENT_TYPE_MATERIAL) == 0;

		return isMaterial ? static_cast<const editor::MaterialDocument*>(document) : nullptr;
	}

	editor::MaterialDocument* AsMaterialDocument(editor::Workspace& workspace)
	{
		const editor::Workspace& constWorkspace = workspace;

		return const_cast<editor::MaterialDocument*>(AsMaterialDocument(constWorkspace));
	}

	bool CanSaveDocument(const editor::Workspace& workspace)
	{
		const bool hasRegistry = workspace.m_Engine.m_Registry != nullptr;
		const bool hasMaterialDocument = AsMaterialDocument(workspace) != nullptr;

		return hasRegistry && hasMaterialDocument;
	}

	// Why a save leaves what stands at `path` as it is: a file of the user's, or one that cannot be read. Null when a save
	// may write there: nothing there, an empty file or an undo history.
	static const char* ReasonToKeepUndoFile(const std::string& path)
	{
		std::vector<u8> bytes;
		const platform::PlatformStatus status = platform::ReadWholeFile(path.c_str(), bytes, MAXIMUM_UNDO_FILE_BYTES);
		const bool isReadable = status == platform::PlatformStatus::OK;
		const size_t size = bytes.size();
		const bool isMissing = status == platform::PlatformStatus::NOT_FOUND;

		if (isMissing || (isReadable && size == 0))
		{
			return nullptr;
		}

		if (!isReadable)
		{
			return "cannot be read";
		}

		u32 magic = 0;

		if (size >= sizeof(magic))
		{
			std::memcpy(&magic, bytes.data(), sizeof(magic));
		}

		return magic == undo::UNDO_FILE_MAGIC ? nullptr : "is not an undo history";
	}

	// Writes the undo tree beside the saved file, so the history survives a restart. The hash is of the document as saved: an
	// edit made outside the editor makes the file stale and the next Open refuses it. Once something was deleted from a graph,
	// a graph rebuilt from the file has other slots, so the history is not saved (and an older undo file is removed).
	static void SaveUndoBesideDocument(editor::Workspace& workspace, const editor::MaterialDocument& document, const char* path)
	{
		// The user granted access to the picked document alone: Android refuses the URI of a file beside it with an exception.
		if (platform::IsContentURI(path))
		{
			return;
		}

		const reflect::Registry& registry = *workspace.m_Engine.m_Registry;
		const std::string undoPath = UndoFilePath(path);

		if (const char* const reason = ReasonToKeepUndoFile(undoPath))
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Save: %s %s and is left as it is; no history is kept",
				undoPath.c_str(),
				reason
			);

			return;
		}

		if (!IsGraphLayoutReproducible(document.Graph()))
		{
			std::error_code ignored;
			std::filesystem::remove(platform::MakeFilePath(undoPath), ignored);

			return;
		}

		const u64 hash = HashDocumentState(registry, editor::DescribeDocumentFile(document));
		const undo::UndoFileContext context = MakeMaterialUndoContext(registry, document.Graph(), hash);
		std::string error;

		if (!SaveUndoFile(document.Graph().m_History, context, path, &error))
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Save: undo history not kept: %s", error.c_str());
		}
	}

	// Restores the undo tree saved beside `path` into a document just built from that file. Silent when there is none; a stale or
	// foreign file is reported and the document keeps its empty history.
	static void LoadUndoBesideDocument(editor::Workspace& workspace, editor::MaterialDocument& document, const char* path)
	{
		if (platform::IsContentURI(path)) // no undo file was written beside it (see SaveUndoBesideDocument)
		{
			return;
		}

		std::error_code existsError;
		const bool hasUndoFile = std::filesystem::exists(platform::MakeFilePath(UndoFilePath(path)), existsError);

		if (!hasUndoFile && !existsError)
		{
			return;
		}

		const reflect::Registry& registry = *workspace.m_Engine.m_Registry;
		const u64 hash = HashDocumentState(registry, editor::DescribeDocumentFile(document));
		const undo::UndoFileContext context = MakeMaterialUndoContext(registry, document.Graph(), hash);
		std::string error;

		if (!LoadUndoFile(document.RestorableHistory(), context, path, &error))
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Open: undo history not restored: %s", error.c_str());
		}
	}

	std::string AddMissingExtension(const std::string& path, const char* extension)
	{
		const bool isEmptyPath = path.empty();
		const bool isContentURI = platform::IsContentURI(path.c_str());
		const std::filesystem::path name = platform::MakeFilePath(path);
		const bool hasExtension = name.has_extension() && !IsDotInsideName(name);

		if (isEmptyPath || isContentURI || hasExtension)
		{
			return path;
		}

		const std::string longer = path + extension;
		std::error_code error;
		const bool isTaken = std::filesystem::exists(platform::MakeFilePath(longer), error);
		const bool isUnknown = static_cast<bool>(error);

		return isTaken || isUnknown ? path : longer;
	}

	bool SaveDocumentToPath(editor::Workspace& workspace, const char* path)
	{
		const editor::MaterialDocument* document = AsMaterialDocument(workspace);

		if (document == nullptr || workspace.m_Engine.m_Registry == nullptr)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Save: the open document is not a material graph (File > New: Material scene)"
			);

			return false;
		}

		std::string error;
		platform::FileStamp stamp;
		std::string otherWritePath;

		if (!SaveDocumentFile(*workspace.m_Engine.m_Registry, *document, path, &error, &stamp, &otherWritePath))
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Save: %s", error.c_str());

			return false;
		}

		// the undo tree remembers the saved state: IsModified() is false until the next edit
		workspace.m_Document->MarkSaved();
		LogToWorkspace(workspace, editor::LogLevel::OK, "Saved %s", path);

		if (!otherWritePath.empty())
		{
			const bool isInBackup = otherWritePath == std::string(path) + BACKUP_FILE_SUFFIX;

			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Save: another program wrote %s while it was being saved; what it wrote is kept in %s%s",
				path,
				otherWritePath.c_str(),
				isInBackup ? " until the next save" : ""
			);
		}

		SaveUndoBesideDocument(workspace, *document, path);
		// Last: `path` may be the text of m_DocumentPath itself.
		workspace.m_DocumentPath = std::string(path);
		workspace.m_DocumentStamp = stamp;
		workspace.m_IsOverwriteQuestionOpen = false;
		// The save answers a waiting question about unsaved changes, also when it was started before the question was asked.
		workspace.m_IsDiscardWaitingForSave = workspace.m_PendingDiscard != DiscardAction::NONE;
		AddRecentFile(workspace.m_RecentFiles, workspace.m_DocumentPath);
		// The changes are in a file of the user's now: nothing is left to recover, whether the autosave file goes or not.
		RemoveOwnRecoveryRecord(workspace, FindWrittenAutosave(workspace.m_Autosave, workspace.m_DocumentSerial));

		const std::string autosavePath =
			TakeAutosaveToRemove(workspace.m_Autosave, workspace.m_DocumentSerial, workspace.m_DocumentPath);

		if (!autosavePath.empty())
		{
			RemoveAutosaveFile(workspace, autosavePath);
		}

		return true;
	}

	bool OpenDocumentFromPath(editor::Workspace& workspace, const char* path)
	{
		if (workspace.m_Engine.m_Registry == nullptr)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Open: the workspace has no reflection registry");

			return false;
		}

		std::string error;
		u32 skippedLinkCount = 0;
		platform::FileStamp stamp;
		std::unique_ptr<editor::MaterialDocument> document =
			LoadDocumentFile(*workspace.m_Engine.m_Registry, path, &error, &skippedLinkCount, &stamp);

		if (!document)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Open %s: %s", path, error.c_str());

			return false;
		}

		if (skippedLinkCount > 0)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Open %s: %u link(s) were left out because the graph refuses them (type rule); saving would drop them",
				path,
				static_cast<u32>(skippedLinkCount)
			);
		}

		// Copied first: `path` may be the text of m_DocumentPath, which ReplaceDocument clears.
		const std::string openedPath = path;
		LoadUndoBesideDocument(workspace, *document, openedPath.c_str());
		ReplaceDocument(workspace, std::move(document));
		LogToWorkspace(workspace, editor::LogLevel::OK, "Opened %s", openedPath.c_str());
		AddRecentFile(workspace.m_RecentFiles, openedPath);

		if (skippedLinkCount == 0)
		{
			workspace.m_DocumentPath = openedPath;
			workspace.m_DocumentStamp = stamp;
		}
		else
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Save asks for a file name, so that this file stays complete");
		}

		return true;
	}

	// Another program changed the document's file: the popup asks what to do. Nobody answers it in an unattended run, which
	// leaves the file alone and fails.
	static void AskBeforeOverwrite(editor::Workspace& workspace)
	{
		if (!editor::IsUnattendedRun(workspace))
		{
			workspace.m_IsOverwriteQuestionOpen = true;

			return;
		}

		LogToWorkspace
		(
			workspace,
			editor::LogLevel::ERR,
			"Save: another program changed %s since this editor read or wrote it; nothing was written",
			workspace.m_DocumentPath.c_str()
		);

		if (workspace.m_StartupFailure.empty())
		{
			workspace.m_StartupFailure = workspace.m_Log.back().m_Text;
		}
	}

	void SaveOpenDocument(editor::Workspace& workspace)
	{
		const bool hasPath = !workspace.m_DocumentPath.empty();

		if (hasPath)
		{
			const bool isFileChanged = platform::HasFileChanged(workspace.m_DocumentPath.c_str(), workspace.m_DocumentStamp);

			if (isFileChanged)
			{
				AskBeforeOverwrite(workspace);

				return;
			}

			const bool isSaved = SaveDocumentToPath(workspace, workspace.m_DocumentPath.c_str());

			if (isSaved)
			{
				return;
			}
		}

		workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT;
	}

	void AnswerOverwriteQuestion(editor::Workspace& workspace, editor::OverwriteAnswer answer)
	{
		if (!workspace.m_IsOverwriteQuestionOpen)
		{
			return;
		}

		workspace.m_IsOverwriteQuestionOpen = false;

		switch (answer)
		{
			case editor::OverwriteAnswer::OVERWRITE:
			{
				const bool isSaved = SaveDocumentToPath(workspace, workspace.m_DocumentPath.c_str());

				if (!isSaved)
				{
					workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT; // as SaveOpenDocument does after a failed write
				}

				break;
			}
			case editor::OverwriteAnswer::SAVE_AS: workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT; break;
			case editor::OverwriteAnswer::CANCEL: workspace.m_IsDiscardWaitingForSave = false; break;
		}
	}

	void RequestOpenRecentDocument(editor::Workspace& workspace, const char* path)
	{
		const std::string recentPath = path; // `path` may be an entry of the list the check changes

		if (CheckRecentFileExists(workspace, recentPath.c_str()))
		{
			RequestDiscard(workspace, DiscardAction::OPEN_RECENT_DOCUMENT, recentPath.c_str());
		}
	}

	bool OpenRecentDocument(editor::Workspace& workspace, const char* path)
	{
		const std::string recentPath = path;
		const bool isRecentPresent = CheckRecentFileExists(workspace, recentPath.c_str());

		if (!isRecentPresent)
		{
			return false;
		}

		const bool isOpened = OpenDocumentFromPath(workspace, recentPath.c_str());

		return isOpened;
	}
} // namespace editor
