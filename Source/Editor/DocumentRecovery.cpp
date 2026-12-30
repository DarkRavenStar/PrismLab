// Source/Editor/DocumentRecovery.cpp

#include "Editor/DocumentRecovery.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#include "Core/Log.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/SceneRecovery.h"
#include "Editor/Workspace.h"
#include "Platform/FilePath.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Platform/ProcessNumber.h"
#include "Reflect/JSON.h"

namespace
{
	// Takes the place of the document serial in the name a recovered autosave file moves to. No document has this serial, so
	// the name is never that of a document's own autosave.
	constexpr u32 RECOVERED_AUTOSAVE_SERIAL = 0;

	// The record of the open document's autosave.
	bool WriteDocumentRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath)
	{
		return editor::WriteRecoveryRecord
		(
			workspace,
			autosavePath,
			{
				.m_DocumentPath = editor::MakeAbsolutePathText(workspace.m_DocumentPath),
				.m_ScenePath = "",
				.m_DocumentHash = workspace.m_DocumentStamp.m_Hash,
				.m_DocumentSize = workspace.m_DocumentStamp.m_Size,
				.m_IsDocumentKnown = workspace.m_DocumentStamp.m_IsKnown,
			}
		);
	}

	// False when the file cannot be read, is not a record or is of another version.
	bool ReadRecoveryRecord(const reflect::Registry& registry, const char* path, editor::RecoveryRecord& record)
	{
		const reflect::TypeInfo* recordType = reflect::FindType(registry, "editor::RecoveryRecord");

		std::string text;

		if (recordType == nullptr)
		{
			return false;
		}

		const bool isRead = platform::TryReadWholeFile(path, text, editor::MAXIMUM_RECOVERY_FILE_BYTES);

		if (!isRead)
		{
			return false;
		}

		record = editor::RecoveryRecord();
		record.m_Version = 0; // the file has to name its version
		const reflect::JSONResult result = reflect::ReadJSON(text, &record, *recordType);

		return result.m_IsOk && record.m_Version == editor::RECOVERY_RECORD_VERSION;
	}

	// The hash of the document a file holds (HashDocumentState), so spacing and line ends do not count; false when the file
	// cannot be read as a document.
	bool ReadDocumentHash(const reflect::Registry& registry, const std::string& path, u64& hash)
	{
		std::string text;
		editor::DocumentFile file;

		const bool isRead = platform::TryReadWholeFile(path.c_str(), text, editor::MAXIMUM_DOCUMENT_FILE_BYTES) &&
			editor::ReadDocumentText(registry, text, file, nullptr);

		if (isRead)
		{
			hash = editor::HashDocumentState(registry, file);
		}

		return isRead;
	}

	// Whether the two files hold the same document. False when either file cannot be read.
	bool HoldsSameDocument(const reflect::Registry& registry, const std::string& first, const std::string& second)
	{
		u64 firstHash = 0;
		u64 secondHash = 0;

		const bool isFirstRead = ReadDocumentHash(registry, first, firstHash);
		const bool isSecondRead = ReadDocumentHash(registry, second, secondHash);

		return isFirstRead && isSecondRead && firstHash == secondHash;
	}

	// The time of the last write, in the file system's clock; false when there is no file to ask.
	bool ReadFileWriteTime(const std::string& path, i64& writeTime)
	{
		std::error_code error;
		const std::filesystem::file_time_type written = std::filesystem::last_write_time(platform::MakeFilePath(path), error);

		if (error)
		{
			return false;
		}

		writeTime = static_cast<i64>(written.time_since_epoch().count());

		return true;
	}
} // namespace

namespace editor
{
	void EnableAutosave(editor::Workspace& workspace, const char* folder, u64 sessionId)
	{
		workspace.m_Autosave.m_Folder = folder;
		workspace.m_Autosave.m_SessionId = sessionId;
		LogToWorkspace(workspace, editor::LogLevel::INFO, "Autosave files go to %s", folder);
	}

	void UpdateAutosave(editor::Workspace& workspace, f32 elapsedSeconds)
	{
		UpdateSceneAutosave(workspace, elapsedSeconds);

		AutosaveState& state = workspace.m_Autosave;

		const bool hasFolder = !state.m_Folder.empty();
		const bool canSave = CanSaveDocument(workspace);

		const bool isUnattended = editor::IsUnattendedRun(workspace) && !state.m_IsWrittenUnattended;

		if (isUnattended || !hasFolder || !canSave)
		{
			return;
		}

		const AutosaveDocument openDocument
		{
			.m_Serial = workspace.m_DocumentSerial,
			.m_Revision = workspace.m_Document->Revision(),
			.m_IsModified = workspace.m_Document->IsModified(),
		};

		// Back at its saved state, by undo: there is nothing to recover. A later change writes the file and record again.
		if (!openDocument.m_IsModified)
		{
			RemoveOwnRecoveryRecord(workspace, FindWrittenAutosave(state, openDocument.m_Serial));
			const std::string useless = TakeAutosaveToRemove(state, openDocument.m_Serial, workspace.m_DocumentPath);

			if (!useless.empty())
			{
				RemoveAutosaveFile(workspace, useless);
			}
		}

		if (!AdvanceAutosaveTimer(state, openDocument, workspace.m_AutosaveIntervalSeconds, elapsedSeconds))
		{
			return;
		}

		// A document keeps the file it wrote last; its first autosave takes a name that no file has.
		const std::string path = !state.m_WrittenPath.empty()
			? state.m_WrittenPath
			: FreeAutosaveFilePath(state.m_Folder, workspace.m_DocumentPath, state.m_SessionId, openDocument.m_Serial);

		if (path.empty())
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: no free file name in %s", state.m_Folder.c_str());

			return;
		}

		const editor::MaterialDocument& document = static_cast<const editor::MaterialDocument&>(*workspace.m_Document);

		std::string error;

		// A failed write is tried again after the next interval; its temporary file is not kept.
		if (!WriteDocumentFile
		(
			*workspace.m_Engine.m_Registry,
			document,
			path.c_str(),
			platform::FailedReplaceOp::REMOVE_TEMPORARY,
			&error,
			nullptr
		))
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: %s", error.c_str());

			return;
		}

		RecordAutosave(state, openDocument, path);

		if (!WriteDocumentRecoveryRecord(workspace, path))
		{
			// the next interval writes the same file and its record again
			state.m_HasWritten = false;
		}

		LogToWorkspace(workspace, editor::LogLevel::INFO, "Autosaved to %s", path.c_str());
		CORE_LOG_INFO("autosaved to %s", path.c_str());
	}

	void FindRecoveryOffers(editor::Workspace& workspace)
	{
		AutosaveState& state = workspace.m_Autosave;
		state.m_RecoveryOffers.clear();

		const bool hasFolder = !state.m_Folder.empty();

		const bool isUnattended = editor::IsUnattendedRun(workspace);

		if (isUnattended || !hasFolder || workspace.m_Engine.m_Registry == nullptr)
		{
			return;
		}

		std::vector<std::filesystem::path> entries; // a folder that cannot be listed offers nothing
		platform::ListFolder(platform::MakeFilePath(state.m_Folder), entries);

		for (const std::filesystem::path& entry : entries)
		{
			const std::string recordPath = platform::MakePathText(entry);
			const std::string autosavePath(AutosavePathOfRecord(recordPath));
			editor::RecoveryRecord record;

			if (autosavePath.empty())
			{
				continue;
			}

			const bool isRecordRead = ReadRecoveryRecord(*workspace.m_Engine.m_Registry, recordPath.c_str(), record);

			if (!isRecordRead)
			{
				continue;
			}

			RecoveryFacts facts
			{
				.m_IsOfThisRun = record.m_SessionId == state.m_SessionId &&
					record.m_ProcessNumber == platform::CurrentProcessNumber(),
				.m_IsWriterRunning = IsOtherProcessRunning(record.m_ProcessNumber, record.m_ProcessStartTime),
			};

			i64 autosaveTime = 0;
			i64 documentTime = 0;
			facts.m_HasAutosaveFile = ReadFileWriteTime(autosavePath, autosaveTime);
			facts.m_HasDocumentFile = !record.m_IsOutlinerScene && // its path is the model, which the edits do not change
				!record.m_DocumentPath.empty() &&
				ReadFileWriteTime(record.m_DocumentPath, documentTime);

			const platform::FileStamp documentStamp
			{
				.m_Hash = record.m_DocumentHash,
				.m_Size = record.m_DocumentSize,
				.m_IsKnown = record.m_IsDocumentKnown,
			};

			facts.m_IsAutosaveInDocument = facts.m_HasDocumentFile &&
				HoldsSameDocument(*workspace.m_Engine.m_Registry, autosavePath, record.m_DocumentPath);

			if (ShouldOfferRecovery(facts))
			{
				state.m_RecoveryOffers.push_back
				(
					{
						.m_AutosavePath = autosavePath,
						.m_DocumentPath = record.m_DocumentPath,
						.m_IsOutlinerScene = record.m_IsOutlinerScene,
						.m_ScenePath = record.m_ScenePath,
						.m_DocumentStamp = documentStamp,
						.m_AutosaveTime = autosaveTime,
						.m_IsDocumentSavedSince = facts.m_HasDocumentFile &&
							platform::HasFileChanged(record.m_DocumentPath.c_str(), documentStamp),
					}
				);
			}
		}

		std::ranges::sort(state.m_RecoveryOffers, std::ranges::greater{}, &RecoveryOffer::m_AutosaveTime);

		for (const RecoveryOffer& offer : state.m_RecoveryOffers)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Unsaved changes of an earlier run: %s%s",
				offer.m_AutosavePath.c_str(),
				offer.m_IsDocumentSavedSince ? " (their file was saved again since)" : ""
			);
		}
	}

	// The autosave file moves to a name of this run before anything is replaced: another editor that was offered the same
	// file cannot recover it too. False when the file is gone or cannot be moved. `takenPath` stays empty when the file is
	// left where it is (links were left out).
	static bool TakeAutosaveFile
	(
		editor::Workspace& workspace,
		const RecoveryOffer& offer,
		u32 skippedLinkCount,
		std::string& takenPath
	)
	{
		AutosaveState& state = workspace.m_Autosave;

		if (skippedLinkCount != 0)
		{
			return true;
		}

		takenPath = FreeAutosaveFilePath(state.m_Folder, offer.m_DocumentPath, state.m_SessionId, RECOVERED_AUTOSAVE_SERIAL);

		bool isMoved = false;
		const bool hasTakenPath = !takenPath.empty();

		if (hasTakenPath)
		{
			isMoved = editor::MoveAutosaveWithRecord(offer.m_AutosavePath, takenPath);
		}

		if (!isMoved)
		{
			state.m_RecoveryOffers.erase(state.m_RecoveryOffers.begin());
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Recover %s: another editor took the file, or it cannot be moved",
				offer.m_AutosavePath.c_str()
			);

			return false;
		}

		return true;
	}

	// After a clean recovery: the document keeps its path unless the file was changed after the autosave, and the autosave
	// record moves to the file of this run.
	static void AdoptRecoveredAutosave(editor::Workspace& workspace, const RecoveryOffer& offer, const std::string& takenPath)
	{
		AutosaveState& state = workspace.m_Autosave;

		// A file saved since the autosave holds work that a Save of the recovered content would write over. A later time alone
		// does not say so: a copy, an archive or another clock can give an unchanged file one.
		i64 documentTime = 0;
		bool isDocumentNewer = false;
		const bool hasDocumentPath = !offer.m_DocumentPath.empty();

		if (hasDocumentPath)
		{
			const bool isTimeRead = ReadFileWriteTime(offer.m_DocumentPath, documentTime);
			const bool hasLaterTime = isTimeRead && documentTime > offer.m_AutosaveTime;
			const bool isChanged = platform::HasFileChanged(offer.m_DocumentPath.c_str(), offer.m_DocumentStamp);
			isDocumentNewer = hasLaterTime && isChanged;
		}

		if (isDocumentNewer)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Recover: %s changed after this autosave; Save asks for a file name",
				offer.m_DocumentPath.c_str()
			);
		}
		else
		{
			workspace.m_DocumentPath = offer.m_DocumentPath;
			// What the lost run knew of the file, not what it holds now: Save asks before it replaces a change made since.
			workspace.m_DocumentStamp = offer.m_DocumentStamp;
		}

		// The autosave file is this run's now: the next autosave writes it again, and a save removes it.
		const AutosaveDocument recovered
		{
			.m_Serial = workspace.m_DocumentSerial,
			.m_Revision = workspace.m_Document->Revision(),
			.m_IsModified = true,
		};

		RecordAutosave(state, recovered, takenPath);

		// The record names the file Save writes: none when that file has changed.
		if (!WriteDocumentRecoveryRecord(workspace, takenPath))
		{
			state.m_HasWritten = false; // the next interval writes the file and its record again

			// Without a record nothing offers the taken file: it goes back to the name its old record has.
			if (platform::RenameFile(takenPath, offer.m_AutosavePath))
			{
				RemoveRecoveryRecord(workspace, takenPath); // the copy made before the file was taken

				return;
			}
		}

		RemoveRecoveryRecord(workspace, offer.m_AutosavePath); // it names a file that has moved
	}

	bool MoveAutosaveWithRecord(const std::string& autosavePath, const std::string& takenPath)
	{
		const std::filesystem::path record = platform::MakeFilePath(editor::RecoveryRecordPath(autosavePath));
		const std::filesystem::path takenRecord = platform::MakeFilePath(editor::RecoveryRecordPath(takenPath));
		std::error_code copyError; // without the copy the file still moves, and the recovery writes a record
		const bool isCopied = std::filesystem::copy_file(record, takenRecord, copyError);
		const bool isMoved = platform::RenameFile(autosavePath, takenPath);

		if (!isMoved && isCopied)
		{
			std::error_code ignored;
			std::filesystem::remove(takenRecord, ignored);
		}

		return isMoved;
	}

	bool RecoverAutosave(editor::Workspace& workspace)
	{
		AutosaveState& state = workspace.m_Autosave;

		const bool hasOffers = !state.m_RecoveryOffers.empty();

		if (!hasOffers || workspace.m_Engine.m_Registry == nullptr)
		{
			return false;
		}

		const RecoveryOffer offer = state.m_RecoveryOffers.front();

		if (offer.m_IsOutlinerScene)
		{
			return RecoverSceneAutosave(workspace);
		}

		std::string error;
		u32 skippedLinkCount = 0;
		std::unique_ptr<editor::MaterialDocument> document =
			LoadDocumentFile(*workspace.m_Engine.m_Registry, offer.m_AutosavePath.c_str(), &error, &skippedLinkCount);

		if (!document)
		{
			// The record stays: the next start offers it again.
			state.m_RecoveryOffers.erase(state.m_RecoveryOffers.begin());
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Recover %s: %s", offer.m_AutosavePath.c_str(), error.c_str());

			return false;
		}

		std::string takenPath;

		if (!TakeAutosaveFile(workspace, offer, skippedLinkCount, takenPath))
		{
			return false;
		}

		// one document can be open: the records of the others stay for the next start
		std::erase_if
		(
			state.m_RecoveryOffers,
			[](const RecoveryOffer& other) { return !other.m_IsOutlinerScene; }
		);

		document->MarkUnsaved();
		ReplaceDocument(workspace, std::move(document));
		LogToWorkspace(workspace, editor::LogLevel::OK, "Recovered %s", offer.m_AutosavePath.c_str());

		if (skippedLinkCount > 0)
		{
			// The autosave file and its record are left alone: they hold what the graph refused.
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Recover: %u link(s) were left out (type rule); Save asks for a file name",
				static_cast<u32>(skippedLinkCount)
			);

			return true;
		}

		AdoptRecoveredAutosave(workspace, offer, takenPath);

		return true;
	}

	void DiscardRecoveryOffer(editor::Workspace& workspace)
	{
		AutosaveState& state = workspace.m_Autosave;

		if (state.m_RecoveryOffers.empty())
		{
			return;
		}

		const RecoveryOffer offer = state.m_RecoveryOffers.front();
		state.m_RecoveryOffers.erase(state.m_RecoveryOffers.begin());
		RemoveRecoveryRecord(workspace, offer.m_AutosavePath);
		LogToWorkspace
		(
			workspace,
			editor::LogLevel::INFO,
			"Recovery discarded; the autosave file stays: %s",
			offer.m_AutosavePath.c_str()
		);
	}

	void RemoveRecoveryRecords(editor::Workspace& workspace)
	{
		const std::vector<std::string> recorded = std::exchange(workspace.m_Autosave.m_RecordedAutosaves, {});

		for (const std::string& autosavePath : recorded)
		{
			RemoveRecoveryRecord(workspace, autosavePath);
		}
	}

	void WriteRecoveryFilesNow(editor::Workspace& workspace)
	{
		const u32 chosenInterval = workspace.m_AutosaveIntervalSeconds;
		// autosave may be switched off, but without this write the work would be lost
		workspace.m_AutosaveIntervalSeconds = chosenInterval == AUTOSAVE_OFF ? 1u : chosenInterval;
		UpdateAutosave(workspace, static_cast<f32>(workspace.m_AutosaveIntervalSeconds));
		workspace.m_AutosaveIntervalSeconds = chosenInterval;
	}

	void EndDocumentSession(editor::Workspace& workspace)
	{
		if (workspace.m_IsQuitRequested)
		{
			RemoveRecoveryRecords(workspace); // the user was asked about unsaved changes

			return;
		}

		WriteRecoveryFilesNow(workspace);
	}

	bool WriteRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath, RecoveryRecord record)
	{
		const reflect::TypeInfo* recordType = reflect::FindType(*workspace.m_Engine.m_Registry, "editor::RecoveryRecord");

		if (recordType == nullptr)
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: editor::RecoveryRecord is not registered");

			return false;
		}

		record.m_Version = editor::RECOVERY_RECORD_VERSION;
		record.m_SessionId = workspace.m_Autosave.m_SessionId;
		record.m_ProcessNumber = platform::CurrentProcessNumber();
		record.m_ProcessStartTime = editor::ProcessStartTime(record.m_ProcessNumber);

		std::string text;
		reflect::WriteJSON(text, &record, *recordType, { .m_UsePrettyPrint = true });
		const std::vector<u8> bytes(text.begin(), text.end());
		const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
		const platform::PlatformStatus status =
			platform::WriteFileAtomically(recordPath.c_str(), bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		if (status != platform::PlatformStatus::OK)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Autosave: cannot write %s (%s)",
				recordPath.c_str(),
				platform::GetPlatformStatusName(status)
			);

			return false;
		}

		RememberRecoveryRecord(workspace.m_Autosave, autosavePath);

		return true;
	}

	void RemoveRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath)
	{
		const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
		std::error_code error;
		std::filesystem::remove(platform::MakeFilePath(recordPath), error);

		if (error)
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Recovery record not removed: %s", recordPath.c_str());
		}
	}

	void RemoveAutosaveFile(editor::Workspace& workspace, const std::string& path)
	{
		std::error_code error;
		std::filesystem::remove(platform::MakeFilePath(path), error);

		if (error)
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave file not removed: %s", path.c_str());
		}
	}

	void RemoveOwnRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath)
	{
		if (ForgetRecoveryRecord(workspace.m_Autosave, autosavePath))
		{
			RemoveRecoveryRecord(workspace, autosavePath);
		}
	}
} // namespace editor
