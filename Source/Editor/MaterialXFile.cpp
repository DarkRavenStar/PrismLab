// Source/Editor/MaterialXFile.cpp
// MaterialX import and export for the editor (see MaterialXFile.h).

#include "Editor/MaterialXFile.h"

#include <cstdio>
#include <string>
#include <vector>

#include "Editor/BundledFile.h"
#include "Editor/DocumentSave.h"
#include "Editor/MaterialDocument.h"
#include "Editor/Workspace.h"
#include "Material/MaterialX.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

namespace
{

	// documents keep the pointer
	const char* const IMPORTED_DOCUMENT_NAME = "Material: imported MaterialX";

	void LogReport(editor::Workspace& workspace, const char* label, const material::Report& report)
	{
		for (const material::Message& message : report.m_Messages)
		{
			editor::LogLevel level = editor::LogLevel::INFO;

			if (message.m_Severity == material::Severity::ERROR)
			{
				level = editor::LogLevel::ERR;
			}
			else if (message.m_Severity == material::Severity::WARNING)
			{
				level = editor::LogLevel::WARN;
			}

			LogToWorkspace(workspace, level, "MaterialX %s: %s", label, message.m_Text.c_str());
		}
	}

	// MaterialX has no element for the frames of the canvas.
	void WarnAboutFrames(const editor::MaterialDocument& document, material::Report& report)
	{
		const size_t frameCount = document.View().m_Frames.size();

		if (frameCount > 0)
		{
			const std::string frames = std::to_string(frameCount) + (frameCount == 1 ? " frame is" : " frames are");
			report.Add(material::Severity::WARNING, frames + " not in the file, MaterialX has none (a saved scene keeps them)");
		}
	}

	bool WriteFile(const char* path, const std::string& text)
	{
		return platform::WriteFileAtomically(path, std::string_view(text)) == platform::PlatformStatus::OK;
	}
}  // namespace

namespace editor
{
	bool CanExportMaterialX(const editor::Workspace& workspace)
	{
		return AsMaterialDocument(workspace) != nullptr;
	}

	bool ImportMaterialXText(editor::Workspace& workspace, std::string_view text, const char* label)
	{
		if (!IsMaterialSceneAvailable())
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "MaterialX import: this build has no material node catalogue");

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

		return OpenImportedMaterial(workspace, description, label, report.Count(material::Severity::WARNING));
	}

	bool OpenImportedMaterial
	(
		editor::Workspace& workspace,
		const material::MaterialDescription& description,
		const char* label,
		u32 warningCount
	)
	{
		u32 skippedLinkCount = 0;
		std::unique_ptr<editor::MaterialDocument> document =
			MakeMaterialDocument(description, IMPORTED_DOCUMENT_NAME, &skippedLinkCount);

		if (!document)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "MaterialX import: the document could not be created");

			return false;
		}

		ReplaceDocument(workspace, std::move(document));

		if (skippedLinkCount > 0)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"MaterialX %s: %u link(s) were left out because the graph refuses them",
				label,
				skippedLinkCount
			);

			++warningCount;
		}

		LogToWorkspace
		(
			workspace,
			warningCount > 0 ? editor::LogLevel::WARN : editor::LogLevel::OK,
			"MaterialX %s imported: %u nodes, %u links, %u warnings",
			label,
			static_cast<u32>(description.m_Nodes.size()),
			static_cast<u32>(description.m_Links.size()) - skippedLinkCount,
			warningCount
		);

		return true;
	}

	bool ExportMaterialXText(editor::Workspace& workspace, std::string& text)
	{
		editor::MaterialDocument* document = editor::AsMaterialDocument(workspace);

		if (!document)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"MaterialX export: the open document is not a material graph (File > New: Material scene)"
			);

			return false;
		}

		material::Report report;
		const material::MaterialDescription description = document->DescribeWithBypass(report);
		const bool isExported = material::ExportMaterialX(description, MaterialCatalogue(), text, report);

		if (isExported)
		{
			WarnAboutFrames(*document, report);
		}

		LogReport(workspace, "export", report);

		return isExported;
	}

	bool ImportMaterialXFile(editor::Workspace& workspace, const char* path)
	{
		std::string text;

		if (!ReadBundledText(path, text))
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "MaterialX import: cannot read %s", path);

			return false;
		}

		return ImportMaterialXText(workspace, text, path);
	}

	bool ExportMaterialXFile(editor::Workspace& workspace, const char* path)
	{
		std::string text;

		if (!ExportMaterialXText(workspace, text))
		{
			return false;
		}

		if (!WriteFile(path, text))
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "MaterialX export: cannot write %s", path);

			return false;
		}

		LogToWorkspace(workspace, editor::LogLevel::OK, "MaterialX written: %s", path);

		return true;
	}
}  // namespace editor
