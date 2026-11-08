// source/editor/DocumentFile.cpp
#include <editor/DocumentFile.h>

#include <cstdio>

#include <editor/Workspace.h>
#include <reflect/Json.h>

namespace editor
{
namespace
{
const char* const LOADED_DOCUMENT_NAME = "Material: opened document";  // documents keep the pointer

void SetError(std::string* error, const std::string& text)
{
    if (error != nullptr)
    {
        *error = text;
    }
}

bool ReadWholeFile(const char* path, std::string& text)
{
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
    {
        return false;
    }
    char buffer[4096];
    size_t count = 0;
    text.clear();
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, count);
    }
    std::fclose(file);
    return true;
}

bool WriteWholeFile(const char* path, const std::string& text)
{
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        return false;
    }
    const bool isComplete = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    return std::fclose(file) == 0 && isComplete;
}
}  // namespace

DocumentFile DescribeDocumentFile(const MaterialDocument& document)
{
    const material::NodeCatalog& catalogue = MaterialCatalogue();
    const material::MaterialDescription description = document.Describe();
    DocumentFile file;
    for (u32 i = 0; i < description.m_Nodes.size(); ++i)
    {
        const material::DescriptionNode& node = description.m_Nodes[i];
        DocumentNode& saved = file.m_Nodes.emplace_back();
        saved.m_Kind = catalogue.m_Name[node.m_Kind];
        saved.m_Position[0] = node.m_Position.x;
        saved.m_Position[1] = node.m_Position.y;
        saved.m_Settings = document.StoredNodeSettings(i);
    }
    for (const material::DescriptionLink& link : description.m_Links)
    {
        file.m_Links.push_back({ link.m_FromNode, link.m_FromOutput, link.m_ToNode, link.m_ToInput });
    }
    for (const material::DescriptionValue& value : description.m_Values)
    {
        file.m_Values.push_back
        (
            { value.m_Node, value.m_Input, { value.m_Value.m_X, value.m_Value.m_Y, value.m_Value.m_Z, value.m_Value.m_W } }
        );
    }
    return file;
}

bool ValidateDocumentFile(const DocumentFile& file, std::string* error)
{
    if (file.m_Version > DOCUMENT_FILE_VERSION)
    {
        SetError
        (
            error,
            "the file is version " + std::to_string(file.m_Version) + ", this build reads up to " +
                std::to_string(DOCUMENT_FILE_VERSION)
        );
        return false;
    }
    if (file.m_Type != DOCUMENT_TYPE_MATERIAL)
    {
        SetError(error, "document type \"" + file.m_Type + "\" is not supported");
        return false;
    }
    if (!IsMaterialSceneAvailable())
    {
        SetError(error, "this build has no material node catalogue");
        return false;
    }
    const material::NodeCatalog& catalogue = MaterialCatalogue();
    std::vector<u32> kinds;
    for (size_t i = 0; i < file.m_Nodes.size(); ++i)
    {
        const u32 kind = material::FindKind(catalogue, file.m_Nodes[i].m_Kind);
        if (kind == material::INVALID_KIND)
        {
            SetError(error, "node " + std::to_string(i) + " has the unknown kind \"" + file.m_Nodes[i].m_Kind + "\"");
            return false;
        }
        kinds.push_back(kind);
    }
    for (size_t i = 0; i < file.m_Links.size(); ++i)
    {
        const DocumentLink& link = file.m_Links[i];
        if (link.m_FromNode >= kinds.size() || link.m_ToNode >= kinds.size() ||
            link.m_FromOutput >= catalogue.m_OutputCount[kinds[link.m_FromNode]] ||
            link.m_ToInput >= catalogue.m_InputCount[kinds[link.m_ToNode]])
        {
            SetError(error, "link " + std::to_string(i) + " names a node or socket that does not exist");
            return false;
        }
    }
    for (size_t i = 0; i < file.m_Values.size(); ++i)
    {
        const DocumentValue& value = file.m_Values[i];
        if (value.m_Node >= kinds.size() || value.m_Input >= catalogue.m_InputCount[kinds[value.m_Node]])
        {
            SetError(error, "value " + std::to_string(i) + " names a node or input that does not exist");
            return false;
        }
    }
    return true;
}

std::unique_ptr<MaterialDocument> BuildDocumentFromFile(const DocumentFile& file, const char* name, std::string* error)
{
    if (!ValidateDocumentFile(file, error))
    {
        return nullptr;
    }
    const material::NodeCatalog& catalogue = MaterialCatalogue();
    material::MaterialDescription description;
    for (const DocumentNode& node : file.m_Nodes)
    {
        description.m_Nodes.push_back
        (
            { material::FindKind(catalogue, node.m_Kind), { node.m_Position[0], node.m_Position[1] } }
        );
    }
    for (const DocumentLink& link : file.m_Links)
    {
        description.m_Links.push_back({ link.m_FromNode, link.m_FromOutput, link.m_ToNode, link.m_ToInput });
    }
    for (const DocumentValue& value : file.m_Values)
    {
        description.m_Values.push_back
        (
            { value.m_Node, value.m_Input, { value.m_Value[0], value.m_Value[1], value.m_Value[2], value.m_Value[3] } }
        );
    }
    std::unique_ptr<MaterialDocument> document =
        MakeMaterialDocument(description, name != nullptr ? name : LOADED_DOCUMENT_NAME);
    if (!document)
    {
        SetError(error, "the document could not be created");
        return nullptr;
    }
    for (u32 i = 0; i < file.m_Nodes.size(); ++i)
    {
        document->SetStoredNodeSettings(i, file.m_Nodes[i].m_Settings);
    }
    document->ResetHistory();
    return document;
}

std::string WriteDocumentText(const reflect::Registry& registry, const DocumentFile& file)
{
    const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::DocumentFile");
    if (fileType == nullptr)
    {
        return "";
    }
    std::string text;
    reflect::WriteJson(text, &file, *fileType, { .m_UsePrettyPrint = true });
    text += '\n';
    return text;
}

bool ReadDocumentText(const reflect::Registry& registry, std::string_view text, DocumentFile& file, std::string* error)
{
    const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::DocumentFile");
    if (fileType == nullptr)
    {
        SetError(error, "editor::DocumentFile is not registered");
        return false;
    }
    DocumentFile parsed;
    const reflect::JsonResult result = reflect::ReadJson(text, &parsed, *fileType);
    if (!result.m_IsOk)
    {
        SetError(error, result.m_Message + " at offset " + std::to_string(result.m_Offset));
        return false;
    }
    file = std::move(parsed);
    return true;
}

bool SaveDocumentFile(
    const reflect::Registry& registry,
    const MaterialDocument& document,
    const char* path,
    std::string* error
)
{
    const std::string text = WriteDocumentText(registry, DescribeDocumentFile(document));
    if (text.empty())
    {
        SetError(error, "editor::DocumentFile is not registered");
        return false;
    }
    if (!WriteWholeFile(path, text))
    {
        SetError(error, std::string("cannot write ") + path);
        return false;
    }
    return true;
}

std::unique_ptr<MaterialDocument> LoadDocumentFile(const reflect::Registry& registry, const char* path, std::string* error)
{
    std::string text;
    if (!ReadWholeFile(path, text))
    {
        SetError(error, std::string("cannot read ") + path);
        return nullptr;
    }
    DocumentFile file;
    if (!ReadDocumentText(registry, text, file, error))
    {
        return nullptr;
    }
    return BuildDocumentFromFile(file, LOADED_DOCUMENT_NAME, error);
}

bool CanSaveDocument(const Workspace& workspace)
{
    return workspace.m_Engine.m_Registry != nullptr &&
           dynamic_cast<const MaterialDocument*>(workspace.m_Document.get()) != nullptr;
}

bool SaveDocumentToPath(Workspace& workspace, const char* path)
{
    const MaterialDocument* document = dynamic_cast<const MaterialDocument*>(workspace.m_Document.get());
    if (document == nullptr || workspace.m_Engine.m_Registry == nullptr)
    {
        LogToWorkspace(
            workspace,
            LogLevel::ERR,
            "Save: the open document is not a material graph (File > New: Material scene)"
        );
        return false;
    }
    std::string error;
    if (!SaveDocumentFile(*workspace.m_Engine.m_Registry, *document, path, &error))
    {
        LogToWorkspace(workspace, LogLevel::ERR, "Save: %s", error.c_str());
        return false;
    }
    LogToWorkspace(workspace, LogLevel::OK, "Saved %s", path);
    return true;
}

bool OpenDocumentFromPath(Workspace& workspace, const char* path)
{
    if (workspace.m_Engine.m_Registry == nullptr)
    {
        LogToWorkspace(workspace, LogLevel::ERR, "Open: reflection is not built in");
        return false;
    }
    std::string error;
    std::unique_ptr<MaterialDocument> document = LoadDocumentFile(*workspace.m_Engine.m_Registry, path, &error);
    if (!document)
    {
        LogToWorkspace(workspace, LogLevel::ERR, "Open %s: %s", path, error.c_str());
        return false;
    }
    workspace.m_Document = std::move(document);
    workspace.m_Canvas.m_IsNodeSelected.clear();
    workspace.m_Canvas.m_IsFrameSelected.clear();
    workspace.m_Canvas.m_IsFitPending = true;
    workspace.m_Canvas.m_DragKind = ui::DragKind::NONE;
    LogToWorkspace(workspace, LogLevel::OK, "Opened %s", path);
    return true;
}
}  // namespace editor
