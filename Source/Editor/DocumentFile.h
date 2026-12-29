// Source/Editor/DocumentFile.h
// The content of a material document file: versioned JSON, written and read through Source/Reflect.
//
// Format:
//   - The file is a reflected struct tree: DocumentFile -> DocumentNode, DocumentLink, DocumentValue, DocumentFrame.
//   - NodeSettings is nested in each node.
//   - It is written and read by reflect::WriteJSON / ReadJSON.
//   - There is no hand-written serialiser: a new field in these structs or in NodeSettings.h is in the file after a rebuild.
//
// How nodes are stored:
//   - Nodes are stored by catalogue name (not row), so the file survives a reordered catalogue.
//   - Links and values are stored by node index and socket position.
//
// Old and new files:
//   - Reading skips unknown keys and keeps defaults for missing ones, so files of older builds load.
//   - A file with a newer m_Version than this build reads is refused (ValidateDocumentFile).
//   - m_Version and m_Type are required (ReadDocumentText): other JSON does not open as an empty document.
//
// Limits:
//   - Needs the material catalogue: without it every call reports why it cannot work.
//   - Nothing here touches the disk: DocumentSave.h saves and opens files, DocumentRecovery.h keeps autosaves.
//
// Who calls it: DocumentSave.cpp, MaterialXFile.cpp, NodeClipboard.cpp, tests.

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/MaterialDocument.h"
#include "Editor/NodeSettings.h"
#include "Reflect/MetaTags.h"
#include "Reflect/Registry.h"

namespace editor
{
	// 2 adds m_Frames: a build that reads only 1 refuses the file instead of dropping them
	inline constexpr u32 DOCUMENT_FILE_VERSION = 2;
	// Bound validation and document construction for unusually large input files.
	inline constexpr u32 MAXIMUM_DOCUMENT_ITEM_COUNT = 100000;
	// Larger files are refused before they are read into memory: a document is text of a few bytes per node and link.
	// LoadDocumentFile reports such a file as "cannot read".
	inline constexpr u64 MAXIMUM_DOCUMENT_FILE_BYTES = 256ull << 20;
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

	// A node width read from text, as the editor can show it: 0 (the default width) stays, any other number goes into the
	// range the inspector offers, and one that is not finite becomes the default.
	f32 ClampStoredNodeWidth(f32 width);

	// The content of an open material document (nodes in view order, so m_Nodes[i] is canvas node i).
	DocumentFile DescribeDocumentFile(const MaterialDocument& document);

	// Checks `file` against the catalogue (types exist, indices and socket positions are in range, no two links feed one input,
	// the links form no cycle, version is not newer than this build, frames are finite with no negative size); false with
	// the first problem in `error`.
	bool ValidateDocumentFile(const DocumentFile& file, std::string* error);

	// A new document from `file` (validated first); null with `error` set when it cannot be built. `name` must outlive the document;
	// null: "Material: opened document".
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

	// A hash of the document's saved state for UndoFileContext::m_DocumentHash: the JSON text the file holds, so the history loads
	// only beside the exact content it was saved with (an edit made outside the editor makes the history stale and it is refused).
	u64 HashDocumentState(const reflect::Registry& registry, const DocumentFile& file);
} // namespace editor
