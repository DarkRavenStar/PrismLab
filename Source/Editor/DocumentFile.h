// Source/Editor/DocumentFile.h
// Save and load of a material document as versioned JSON, through Source/Reflect: the file is a reflected struct tree
// (DocumentFile -> DocumentNode, DocumentLink, DocumentValue, DocumentFrame; NodeSettings nested in each node), written
// and read by reflect::WriteJSON / ReadJSON. There is no hand-written serialiser; a new field in these structs or in
// NodeSettings.h is in the file after a rebuild. Reading skips unknown keys and keeps defaults for missing ones, so files of
// older builds load; a file with a newer m_Version than this build reads is refused (ValidateDocumentFile). m_Version and
// m_Type are required (ReadDocumentText): other JSON does not open as an empty document.
// Nodes are stored by catalogue name (not row), links and values by node index and socket position, so the file survives a
// reordered catalogue. The undo history is not part of this file: UndoFilePath / SaveUndoFile / LoadUndoFile write it beside
// the document (Source/Undo/UndoFile.h); SaveDocumentToPath and OpenDocumentFromPath call them for the material
// graph, whose history names graph slots and generations (see SaveUndoFile).
// Needs the material catalogue; without it every call reports why it cannot work.
//
// USAGE:
//   std::string error;
//   editor::SaveDocumentFile(*registry, *materialDocument, "wall.prismdoc", &error);
//   std::unique_ptr<editor::MaterialDocument> document = editor::LoadDocumentFile(*registry, "wall.prismdoc", &error);
// Who calls it: the editor's File menu (Workspace.cpp, EditorHost.cpp file dialog), tests.

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/MaterialDocument.h"
#include "Editor/NodeSettings.h"
#include "Platform/FileStamp.h"
#include "Reflect/MetaTags.h"
#include "Reflect/Registry.h"
#include "Undo/UndoFile.h"

namespace editor
{
	// 2 adds m_Frames: a build that reads only 1 refuses the file instead of dropping them
	inline constexpr u32 DOCUMENT_FILE_VERSION = 2;
	// Bound validation and document construction for unusually large input files.
	inline constexpr u32 MAXIMUM_DOCUMENT_ITEM_COUNT = 100000;
	// Larger files are refused before they are read into memory: a document is text of a few bytes per node and link, and a
	// recovery record holds one document's autosave. LoadDocumentFile reports such a file as "cannot read".
	inline constexpr u64 MAXIMUM_DOCUMENT_FILE_BYTES = 256ull << 20;
	inline constexpr u64 MAXIMUM_RECOVERY_FILE_BYTES = 64ull << 20;
	// twice the byte limit of an undo history (undo::DEFAULT_BYTE_LIMIT)
	inline constexpr u64 MAXIMUM_UNDO_FILE_BYTES = 512ull << 20;
	// DocumentFile::m_Type of a material graph
	inline constexpr const char* DOCUMENT_TYPE_MATERIAL = "material";

	META_STRUCT(document)

	struct DocumentNode
	{
		std::string m_Type; // catalogue name, e.g. "MixColor"
		f32 m_Position[2] = { 0.0f, 0.0f }; // canvas units
		NodeSettings m_Settings;
	};

	META_STRUCT(document)

	struct DocumentLink
	{
		u32 m_FromNode = 0; // index into DocumentFile::m_Nodes
		u32 m_FromOutput = 0; // output position within the type
		u32 m_ToNode = 0;
		u32 m_ToInput = 0; // input position within the type
	};

	// A value typed into an unlinked input: float uses [0], vec2 [0..1], vec3 and colour [0..2].
	META_STRUCT(document)

	struct DocumentValue
	{
		u32 m_Node = 0;
		u32 m_Input = 0;
		f32 m_Value[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	};

	META_STRUCT(document)

	struct DocumentFrame
	{
		std::string m_Title;
		f32 m_Position[2] = { 0.0f, 0.0f }; // canvas units
		f32 m_Size[2] = { 0.0f, 0.0f };
		u32 m_NestingDepth = 0; // picks the hue (ui::FrameRow)
	};

	META_STRUCT(document)

	struct DocumentFile
	{
		u32 m_Version = DOCUMENT_FILE_VERSION;
		std::string m_Type = DOCUMENT_TYPE_MATERIAL;
		std::vector<DocumentNode> m_Nodes;
		std::vector<DocumentLink> m_Links;
		std::vector<DocumentValue> m_Values;
		std::vector<DocumentFrame> m_Frames; // missing in older files: no frames
	};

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
		// of that run: while it is open, its autosave files are not offered
		u32 m_ProcessNumber = 0;
		// ProcessStartTime of it: a later process with its number is another; 0: unknown
		u64 m_ProcessStartTime = 0;
		// Workspace::m_DocumentStamp: what the document's file held when that run last read or wrote it
		u64 m_DocumentHash = 0;
		u64 m_DocumentSize = 0;
		bool m_IsDocumentKnown = false;
	};

	// A node width read from text, as the editor can show it: 0 (the default width) stays, any other number goes into the
	// range the inspector offers, and one that is not finite becomes the default.
	f32 ClampStoredNodeWidth(f32 width);

	// The content of an open material document (nodes in view order, so m_Nodes[i] is canvas node i).
	DocumentFile DescribeDocumentFile(const MaterialDocument& document);

	// Checks `file` against the catalogue (types exist, indices and socket positions are in range, no two links feed one input,
	// the links form no cycle, version is not newer than this build, frames are finite with no negative size); false with
	// the first problem in `error`.
	bool ValidateDocumentFile(const DocumentFile& file, std::string* error);

	// A new document from `file` (validated first); null with `error` set when it cannot be built. `name` must outlive the document.
	// `skippedLinkCount` (optional) receives the links the graph refused after validation (a type rule): they are not in the document.
	std::unique_ptr<MaterialDocument> BuildDocumentFromFile
	(
		const DocumentFile& file,
		const char* name,
		std::string* error,
		u32* skippedLinkCount = nullptr
	);

	// Pretty-printed JSON text; empty when the registry has no editor::DocumentFile.
	std::string WriteDocumentText(const reflect::Registry& registry, const DocumentFile& file);

	// False leaves `file` unchanged and writes the reason to `error` when non-null; version and type must be present.
	bool ReadDocumentText(const reflect::Registry& registry, std::string_view text, DocumentFile& file, std::string* error);

	// A step a save runs after it read the old file and before it replaces it: a test stands in for another program there.
	struct SaveStep
	{
		void (*m_Run)(void* userData) = nullptr;
		void* m_UserData = nullptr;
	};

	// Writes a temporary file and puts it in the place of `path`. A file that is there already is kept as the backup
	// `path` + BACKUP_FILE_SUFFIX (FileHandling.h), in place of the backup before (platform::WriteFileAtomicallyWithBackup).
	// When the backup then holds something else than the save read, another program wrote in between: that moves to
	// FreeReplacedFilePath, which no later save replaces and `otherWritePath` (optional) receives, and the backup gets what
	// the save read; else `otherWritePath` stays empty. When it cannot move it stays the backup, whose path `otherWritePath`
	// receives. A failed save leaves the old file and the old backup as they were; should the old backup not take its name
	// again, `error` says where it is. `stamp` (optional) receives the stamp of what was written.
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

	// Null with `error` set when the file cannot be read (a read error counts), parsed or built. `skippedLinkCount` as above;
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

	// A hash of the document's saved state for UndoFileContext::m_DocumentHash: the JSON text the file holds, so the history loads
	// only beside the exact content it was saved with (an edit made outside the editor makes the history stale and it is refused).
	u64 HashDocumentState(const reflect::Registry& registry, const DocumentFile& file);

	// Writes `history` next to the document (temporary file, then rename, like SaveDocumentFile). A history only fits data whose
	// targets mean the same thing after loading: row and table targets (MockDocument, scene order) do; graph::GRAPH_CHANGES targets
	// slots and generations of a live graph, which a graph rebuilt from the file has only when none was ever freed, so
	// SaveDocumentToPath writes the file for such a material graph alone.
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

	// Timed autosave (FileHandling.h). EnableAutosave names the folder of the autosave files, which must exist, and logs
	// it; without that call nothing is written. UpdateAutosave runs every frame: when an autosave is due it writes the open
	// material graph there, atomically and on the calling thread. The document's file stays as it is and the document
	// stays modified. A successful save removes the autosave file. Scripted runs write nothing. The Outliner scene is
	// written the same way, in a file of its own (SceneRecovery.h).
	void EnableAutosave(Workspace& workspace, const char* folder, u64 sessionId);

	void UpdateAutosave(Workspace& workspace, f32 elapsedSeconds);

	// Writes the autosave and recovery files now, also when autosave is off: for every moment after which the run may end
	// without a question (a lost graphics device, an app that goes to the background or is low on memory).
	void WriteRecoveryFilesNow(Workspace& workspace);

	// Recovery of the work of a run that did not close cleanly (FileHandling.h). FindRecoveryOffers, called once after
	// EnableAutosave, fills AutosaveState::m_RecoveryOffers from the records in the autosave folder; scripted runs find
	// none. An offer whose document was saved again since says so (RecoveryOffer::m_IsDocumentSavedSince).
	// RecoverAutosave and DiscardRecoveryOffer answer the first offer; one for an Outliner scene goes to
	// RecoverSceneAutosave (SceneRecovery.h). RecoverAutosave opens the autosave file as an
	// unsaved change of its document's file, renames the file to a name of this run and leaves the other offers for the
	// next start; when the graph refuses links, the file and its record stay as they are. A document file written after
	// the autosave is not made the file of Save. False when the autosave file does not open or cannot be renamed (another
	// editor took it): the open document stays. DiscardRecoveryOffer removes the record and keeps the autosave file.
	// RemoveRecoveryRecords is for a clean exit: it removes the records this run wrote.
	void FindRecoveryOffers(Workspace& workspace);

	bool RecoverAutosave(Workspace& workspace);

	void DiscardRecoveryOffer(Workspace& workspace);

	// The step of a recovery that gives the autosave file the name it has in this run. Its record is copied first: a run
	// that ends right after leaves a record that names the file. False when the file cannot be moved.
	bool MoveAutosaveWithRecord(const std::string& autosavePath, const std::string& takenPath);

	void RemoveRecoveryRecords(Workspace& workspace);

	// `path` from the root of the file system, so that a later run finds it from any working folder. Empty and
	// content:// URIs stay as-is.
	std::string MakeAbsolutePathText(const std::string& path);

	// True when two absolute path texts name the same file, whatever separators, "." and ".." they are written with. The C++
	// library of some platforms joins the working folder and a relative path without changing the text of either.
	bool IsSamePathText(const std::string& first, const std::string& second);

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
