// source/editor/MaterialXFile.cpp
// MaterialX import and export for the editor (see MaterialXFile.h).
#include <cstdio>
#include <vector>

#include <editor/MaterialDocument.h>
#include <editor/MaterialXFile.h>
#include <material/MaterialX.h>
#include <platform/FileWrite.h>

namespace editor
{
namespace
{
const char* const IMPORTED_DOCUMENT_NAME = "Material: imported MaterialX";  // documents keep the pointer

MaterialDocument* AsMaterialDocument(Workspace& workspace)
{
    return dynamic_cast<MaterialDocument*>(workspace.m_Document.get());
}

void LogReport(Workspace& workspace, const char* label, const material::Report& report)
{
    for (const material::Message& message : report.m_Messages)
    {
        const LogLevel level = message.m_Severity == material::Severity::ERROR     ? LogLevel::ERR
                               : message.m_Severity == material::Severity::WARNING ? LogLevel::WARN
                                                                                   : LogLevel::INFO;
        LogToWorkspace(workspace, level, "MaterialX %s: %s", label, message.m_Text.c_str());
    }
}

bool ReadFile(const char* path, std::string& text)
{
    std::FILE* file = std::fopen(path, "rb");
    if (!file)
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
    const bool isReadError = std::ferror(file) != 0;  // fread returns 0 on an error too
    std::fclose(file);
    return !isReadError;
}

bool WriteFile(const char* path, const std::string& text)
{
    const std::vector<u8> bytes(text.begin(), text.end());
    return platform::WriteFileAtomically(path, bytes) == platform::PlatformStatus::OK;
}
}  // namespace

bool CanExportMaterialX(const Workspace& workspace)
{
    return workspace.m_Document && dynamic_cast<const MaterialDocument*>(workspace.m_Document.get()) != nullptr;
}

bool ImportMaterialXText(Workspace& workspace, std::string_view text, const char* label)
{
    if (!IsMaterialSceneAvailable())
    {
        LogToWorkspace(workspace, LogLevel::ERR, "MaterialX import: this build has no material node catalogue");
        return false;
    }
    material::MaterialDescription description;
    material::Report report;
    const bool isImported = material::ImportMaterialX(text, MaterialCatalogue(), {}, description, report);
    LogReport(workspace, label, report);
    if (!isImported)
    {
        return false;
    }
    std::unique_ptr<MaterialDocument> document = MakeMaterialDocument(description, IMPORTED_DOCUMENT_NAME);
    if (!document)
    {
        LogToWorkspace(workspace, LogLevel::ERR, "MaterialX import: the document could not be created");
        return false;
    }
    workspace.m_Document = std::move(document);
    workspace.m_Canvas.m_IsNodeSelected.clear();
    workspace.m_Canvas.m_IsFrameSelected.clear();
    workspace.m_Canvas.m_IsFitPending = true;
    workspace.m_Canvas.m_DragKind = ui::DragKind::NONE;
    LogToWorkspace
    (
        workspace,
        report.Count(material::Severity::WARNING) ? LogLevel::WARN : LogLevel::OK,
        "MaterialX %s imported: %u nodes, %u links, %u warnings",
        label,
        static_cast<unsigned>(description.m_Nodes.size()),
        static_cast<unsigned>(description.m_Links.size()),
        report.Count(material::Severity::WARNING)
    );
    return true;
}

bool ExportMaterialXText(Workspace& workspace, std::string& text)
{
    MaterialDocument* document = AsMaterialDocument(workspace);
    if (!document)
    {
        LogToWorkspace
        (
            workspace,
            LogLevel::ERR,
            "MaterialX export: the open document is not a material graph (File > New: Material scene)"
        );
        return false;
    }
    material::Report report;
    const bool isExported = material::ExportMaterialX(document->Describe(), MaterialCatalogue(), text, report);
    LogReport(workspace, "export", report);
    return isExported;
}

bool ImportMaterialXFile(Workspace& workspace, const char* path)
{
    std::string text;
    if (!ReadFile(path, text))
    {
        LogToWorkspace(workspace, LogLevel::ERR, "MaterialX import: cannot read %s", path);
        return false;
    }
    return ImportMaterialXText(workspace, text, path);
}

bool ExportMaterialXFile(Workspace& workspace, const char* path)
{
    std::string text;
    if (!ExportMaterialXText(workspace, text))
    {
        return false;
    }
    if (!WriteFile(path, text))
    {
        LogToWorkspace(workspace, LogLevel::ERR, "MaterialX export: cannot write %s", path);
        return false;
    }
    LogToWorkspace(workspace, LogLevel::OK, "MaterialX written: %s", path);
    return true;
}
}  // namespace editor
