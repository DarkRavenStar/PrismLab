// source/editor/DocumentFile.h
// Save and load of a material document as versioned JSON, through engine/reflect: the file is a reflected struct tree
// (DocumentFile -> DocumentNode, DocumentLink, DocumentValue, with the reflected NodeSettings nested in each node), written
// and read by reflect::WriteJson / ReadJson. There is no hand-written serialiser; a new field in these structs or in
// NodeSettings.h is in the file after a rebuild. Reading skips unknown keys and keeps defaults for missing ones, so files of
// older builds load; a file with a newer m_Version than this build reads is refused (ValidateDocumentFile).
// Nodes are stored by catalogue name (not row), links and values by node index and socket position, so the file survives a
// reordered catalogue. Undo history is not saved.
// Needs the metagen build (PRISMLAB_HAS_REFLECT) and the material catalogue; otherwise every call reports why it cannot work.
//
// USAGE:
//   std::string error;
//   editor::SaveDocumentFile(*registry, *materialDocument, "wall.prismdoc", &error);
//   std::unique_ptr<editor::MaterialDocument> document = editor::LoadDocumentFile(*registry, "wall.prismdoc", &error);
// Who calls it: the editor's File menu (Workspace.cpp, main.cpp file dialog), tests.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <core/BasicTypes.h>
#include <editor/MaterialDocument.h>
#include <editor/NodeSettings.h>
#include <reflect/MetaTags.h>
#include <reflect/Registry.h>

namespace editor
{
constexpr u32 DOCUMENT_FILE_VERSION = 1;
constexpr const char* DOCUMENT_TYPE_MATERIAL = "material";  // DocumentFile::m_Type of a material graph
constexpr const char* DOCUMENT_FILE_EXTENSION = "prismdoc";

META_STRUCT(document)
struct DocumentNode
{
    std::string m_Type;  // catalogue name, e.g. "MixColor"
    f32 m_Position[2] = { 0.0f, 0.0f };  // canvas units
    NodeSettings m_Settings;
};

META_STRUCT(document)
struct DocumentLink
{
    u32 m_FromNode = 0;  // index into DocumentFile::m_Nodes
    u32 m_FromOutput = 0;  // output position within the kind
    u32 m_ToNode = 0;
    u32 m_ToInput = 0;  // input position within the kind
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
struct DocumentFile
{
    u32 m_Version = DOCUMENT_FILE_VERSION;
    std::string m_Type = DOCUMENT_TYPE_MATERIAL;
    std::vector<DocumentNode> m_Nodes;
    std::vector<DocumentLink> m_Links;
    std::vector<DocumentValue> m_Values;
};

// The content of an open material document (nodes in view order, so m_Nodes[i] is canvas node i).
DocumentFile DescribeDocumentFile(const MaterialDocument& document);
// Checks `file` against the catalogue (kinds exist, indices and socket positions are in range, no two links feed one input, the
// links form no cycle, version is not newer than this build); false with the first problem in `error`.
bool ValidateDocumentFile(const DocumentFile& file, std::string* error);
// A new document from `file` (validated first); null with `error` set when it cannot be built. `name` must outlive the document.
// `skippedLinkCount` (optional) receives the links the graph refused after validation (a type rule): they are not in the document.
std::unique_ptr<MaterialDocument> BuildDocumentFromFile(
    const DocumentFile& file,
    const char* name,
    std::string* error,
    u32* skippedLinkCount = nullptr
);

// Pretty-printed JSON text; empty when the registry has no editor::DocumentFile.
std::string WriteDocumentText(const reflect::Registry& registry, const DocumentFile& file);
bool ReadDocumentText(const reflect::Registry& registry, std::string_view text, DocumentFile& file, std::string* error);

bool SaveDocumentFile(const reflect::Registry& registry, const MaterialDocument& document, const char* path, std::string* error);
// Null with `error` set when the file cannot be read (a read error counts), parsed or built. `skippedLinkCount` as above.
// The save writes a temporary file and renames it over `path`, so a failed save leaves the old file as it was.
std::unique_ptr<MaterialDocument> LoadDocumentFile(
    const reflect::Registry& registry,
    const char* path,
    std::string* error,
    u32* skippedLinkCount = nullptr
);

struct Workspace;

// The File menu's Open / Save: the open material document to or from `path`, outcome in the workspace log. Open replaces the
// workspace's document and clears the selection; a file that cannot be read leaves it as it was.
bool CanSaveDocument(const Workspace& workspace);
bool SaveDocumentToPath(Workspace& workspace, const char* path);
bool OpenDocumentFromPath(Workspace& workspace, const char* path);
}  // namespace editor
