// Source/Editor/MaterialXFile.cpp
// MaterialX import and export for the editor (see MaterialXFile.h).
#include "Editor/MaterialXFile.h"

#include <cstdio>
#include <vector>

#include "Editor/MaterialDocument.h"
#include "Material/MaterialX.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

namespace
{
	using editor::LogLevel;
	using editor::MaterialDocument;
	using editor::Workspace;

	// documents keep the pointer
	const char* const IMPORTED_DOCUMENT_NAME = "Material: imported MaterialX";

	MaterialDocument* AsMaterialDocument(Workspace& workspace)
	{
		return dynamic_cast<MaterialDocument*>(workspace.m_Document.get());
	}

	void LogReport(Workspace& workspace, const char* label, const material::Report& report)
	{
		for (const material::Message& message : report.m_Messages)
		{
			LogLevel level = LogLevel::INFO;

			if (message.m_Severity == material::Severity::ERROR)
			{
				level = LogLevel::ERR;
			}
			else if (message.m_Severity == material::Severity::WARNING)
			{
				level = LogLevel::WARN;
			}

			LogToWorkspace(workspace, level, "MaterialX %s: %s", label, message.m_Text.c_str());
		}
	}

	bool ReadFile(const char* path, std::string& text)
	{
		return platform::ReadWholeFile(path, text) == platform::PlatformStatus::OK;
	}

	bool WriteFile(const char* path, const std::string& text)
	{
		return platform::WriteFileAtomically(path, std::string_view(text)) ==
			platform::PlatformStatus::OK;
	}
}  // namespace

namespace editor
{
	bool CanExportMaterialX(const Workspace& workspace)
	{
		return workspace.m_Document &&
			dynamic_cast<const MaterialDocument*>(workspace.m_Document.get()) != nullptr;
	}

	bool ImportMaterialXText(Workspace& workspace, std::string_view text, const char* label)
	{
		if (!IsMaterialSceneAvailable())
		{
			LogToWorkspace
			(
				workspace,
				LogLevel::ERR,
				"MaterialX import: this build has no material node catalogue"
			);

			return false;
		}

		material::MaterialDescription description;
		material::Report report;
		const bool isImported =
			material::ImportMaterialX(text, MaterialCatalogue(), {}, description, report);

		LogReport(workspace, label, report);

		if (!isImported)
		{
			return false;
		}

		return OpenImportedMaterial
		(
			workspace,
			description,
			label,
			report.Count(material::Severity::WARNING)
		);
	}

	bool OpenImportedMaterial(
		Workspace& workspace,
		const material::MaterialDescription& description,
		const char* label,
		u32 warningCount
	)
	{
		u32 skippedLinkCount = 0;
		std::unique_ptr<MaterialDocument> document =
			MakeMaterialDocument(description, IMPORTED_DOCUMENT_NAME, &skippedLinkCount);

		if (!document)
		{
			LogToWorkspace
			(
				workspace,
				LogLevel::ERR,
				"MaterialX import: the document could not be created"
			);

			return false;
		}

		ReplaceDocument(workspace, std::move(document));

		if (skippedLinkCount > 0)
		{
			LogToWorkspace
			(
				workspace,
				LogLevel::WARN,
				"MaterialX %s: %u link(s) were left out because the graph refuses them",
				label,
				skippedLinkCount
			);

			++warningCount;
		}

		LogToWorkspace
		(
			workspace,
			warningCount > 0 ? LogLevel::WARN : LogLevel::OK,
			"MaterialX %s imported: %u nodes, %u links, %u warnings",
			label,
			static_cast<unsigned>(description.m_Nodes.size()),
			static_cast<unsigned>(description.m_Links.size()) - skippedLinkCount,
			warningCount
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
		const bool isExported =
			material::ExportMaterialX(document->Describe(), MaterialCatalogue(), text, report);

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
