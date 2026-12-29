// Source/Editor/DocumentSave.h
// Saves and opens the document files of DocumentFile.h.
//
// Covers:
//   - The backup of the file a save replaces.
//   - The undo file beside the document.
//   - The File menu's Save, Open and Open recent.
//
// Undo history:
//   - It is not part of the document file.
//   - SaveDocumentToPath and OpenDocumentFromPath write and read it beside the document (Source/Undo/UndoFile.h).
//   - They do so for the material graph, whose history names graph slots and generations (see SaveUndoFile).
//
// USAGE:
//   std::string error;
//   editor::SaveDocumentFile(*registry, *materialDocument, "wall.prismdoc", &error);
//   std::unique_ptr<editor::MaterialDocument> document = editor::LoadDocumentFile(*registry, "wall.prismdoc", &error);
// Who calls it: the editor's File menu (Workspace.cpp, WorkspaceMenus.cpp, EditorHostPictures.cpp file dialog), its questions
// (DocumentQuestions.cpp, TourOverlay.cpp), DocumentRecovery.cpp, tests.

#pragma once

#include <memory>
#include <string>

#include "Core/BasicTypes.h"
#include "Editor/MaterialDocument.h"
#include "Platform/FileStamp.h"
#include "Platform/FileWrite.h"
#include "Reflect/Registry.h"
#include "Undo/UndoFile.h"

namespace editor
{
	// twice the byte limit of an undo history (undo::DEFAULT_BYTE_LIMIT)
	inline constexpr u64 MAXIMUM_UNDO_FILE_BYTES = 512ull << 20;

	// The document as a file at `path`, written atomically and without a backup. `stamp` (may be null) receives the stamp of
	// what was written.
	bool WriteDocumentFile
	(
		const reflect::Registry& registry,
		const MaterialDocument& document,
		const char* path,
		platform::FailedReplaceOp failedReplace,
		std::string* error,
		platform::FileStamp* stamp
	);

	// A step a save runs after it read the old file and before it replaces it: a test stands in for another program there.
	struct SaveStep
	{
		void (*m_Run)(void* userData) = nullptr;
		void* m_UserData = nullptr;
	};

	// Writes a temporary file and puts it in the place of `path`.
	//
	// Backup:
	//   - A file that is there already becomes the backup `path` + BACKUP_FILE_SUFFIX (FileHandling.h).
	//   - It replaces the previous backup (platform::WriteFileAtomicallyWithBackup).
	//
	// Another program wrote the file in between:
	//   - This is the case when the new backup differs from what the save read.
	//   - Its content then moves to FreeReplacedFilePath, which no later save replaces, and the backup gets what the save read.
	//   - If it cannot be moved, it stays the backup.
	//   - `otherWritePath` (optional) receives the path that holds the other program's content, or stays empty.
	//
	// Errors:
	//   - A failed save leaves the old file and the old backup as they were.
	//   - When the old backup cannot be renamed back, `error` says where it is.
	//
	// `stamp` (optional) receives the stamp of what was written.
	bool SaveDocumentFile
	(
		const reflect::Registry& registry,
		const MaterialDocument& document,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp = nullptr,
		std::string* otherWritePath = nullptr,
		const SaveStep& beforeReplace = {}
	);

	// Null with `error` set when the file cannot be read (a read error counts), parsed or built. `skippedLinkCount` as in
	// BuildDocumentFromFile;
	// `stamp` (optional) receives the stamp of what was read.
	std::unique_ptr<MaterialDocument> LoadDocumentFile
	(
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		u32* skippedLinkCount = nullptr,
		platform::FileStamp* stamp = nullptr
	);

	// ---- Undo file ----------------------------------------------------------------------------------------------------------
	// appended to the document path: "wall.prismdoc.undo"
	inline constexpr const char* UNDO_FILE_SUFFIX = ".undo";

	// The path of the undo file that belongs to the document at `documentPath`.
	std::string UndoFilePath(const char* documentPath);

	// Writes `history` next to the document (temporary file, then rename, like SaveDocumentFile). A history only fits data
	// whose targets mean the same after loading. Row and table targets (MockDocument, scene order) do. graph::GRAPH_CHANGES
	// targets slots and generations of a live graph, and a graph rebuilt from the file has the same ones only when no slot was
	// ever freed. SaveDocumentToPath therefore writes the undo file only for such a material graph.
	bool SaveUndoFile
	(
		const undo::UndoHistory& history,
		const undo::UndoFileContext& context,
		const char* documentPath,
		std::string* error
	);

	// Replaces `history` with the saved one. False with `error` set (history untouched) when the file is missing, damaged, from a
	// newer build, or saved with another document state; the caller then keeps the empty history it has.
	bool LoadUndoFile
	(
		undo::UndoHistory& history,
		const undo::UndoFileContext& context,
		const char* documentPath,
		std::string* error
	);

	struct Workspace;
	enum class OverwriteAnswer : u8;

	// The workspace's document when it is a material document (found by IDocument::TypeName, no RTTI), else null. The
	// cast is valid because only MaterialDocument reports DOCUMENT_TYPE_MATERIAL.
	MaterialDocument* AsMaterialDocument(Workspace& workspace);

	const MaterialDocument* AsMaterialDocument(const Workspace& workspace);

	// The File menu's Open / Save: the open material document to or from `path`, outcome in the workspace log. Open replaces the
	// workspace's document and clears the selection; a file that cannot be read leaves it as it was. Both put `path` first
	// in the recent files and make it the file of Save (Workspace::m_DocumentPath), except an open that left links out.
	bool CanSaveDocument(const Workspace& workspace);

	// Writes over whatever is at `path`: the caller has asked (the save dialog does, and SaveOpenDocument).
	bool SaveDocumentToPath(Workspace& workspace, const char* path);

	// The path a save dialog answered, with `extension` (".prismdoc") when the typed name has none: the Windows dialog adds
	// none, and the Open dialog's filter then hides the file. Unchanged for a content:// URI, and when a file of the longer
	// name is there, which the dialog did not ask about.
	std::string AddMissingExtension(const std::string& path, const char* extension);

	bool OpenDocumentFromPath(Workspace& workspace, const char* path);

	// File > Save: writes the document to its file. Without one, or when that write fails, asks the host for the save
	// dialog (Workspace::m_FileRequest). When the file holds something this editor neither read nor wrote, because another
	// program changed it, nothing is written: the "File changed" popup asks (Workspace::m_IsOverwriteQuestionOpen), and an
	// unattended run fails (Workspace::m_StartupFailure). A file that is gone is written again without a question.
	void SaveOpenDocument(Workspace& workspace);

	// The buttons of that popup. OVERWRITE writes the document (the file's content becomes the backup), SAVE_AS asks the
	// host for the save dialog, CANCEL writes nothing; a request that waited for the save then asks again.
	void AnswerOverwriteQuestion(Workspace& workspace, OverwriteAnswer answer);

	// File > Open recent: asks about unsaved changes, then OpenRecentDocument runs at the start of the next frame. A file
	// that is not there is not asked about: it leaves the recent list, with a message in the log.
	void RequestOpenRecentDocument(Workspace& workspace, const char* path);

	// OpenDocumentFromPath for an entry of the recent list, with the same check for a file that is gone.
	bool OpenRecentDocument(Workspace& workspace, const char* path);
} // namespace editor
