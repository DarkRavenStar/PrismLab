// Source/Editor/MaterialXFile.h
// MaterialX import and export for the editor's File menu (Source/Material/MaterialX.h does the work). The window host opens
// the file dialog (SDL) and calls these with the chosen path; tests call the text versions directly.
// Results are reported in the workspace log, with one line per warning, so the log lists everything the file lost.
// USAGE: editor::ImportMaterialXFile(workspace, "wall.mtlx");  editor::ExportMaterialXFile(workspace, "out.mtlx");

#pragma once

#include <string>
#include <string_view>

#include "Core/BasicTypes.h"

namespace editor
{
	struct Workspace;
} // namespace editor

namespace material
{
	struct MaterialDescription;
} // namespace material

namespace editor
{
	// True when the open document is a material graph (Export needs one).
	bool CanExportMaterialX(const Workspace& workspace);

	// Replaces the workspace's document with the material in `text`. False (document unchanged, reason in the log) when the
	// text cannot be read as MaterialX or the build has no material catalogue. `label` names the source in log lines.
	bool ImportMaterialXText(Workspace& workspace, std::string_view text, const char* label);

	// The second half of an import: opens the document of `description`. A link the graph refuses (type rule, cycle) is
	// left out, warned about and not counted in the success line. `warningCount` is the importer's own.
	bool OpenImportedMaterial
	(
		Workspace& workspace,
		const material::MaterialDescription& description,
		const char* label,
		u32 warningCount
	);

	// The open material document as MaterialX text. False (reason in the log) when the document is not a material graph.
	bool ExportMaterialXText(Workspace& workspace, std::string& text);

	// False on read or import failure; the existing document remains open and the reason is logged.
	bool ImportMaterialXFile(Workspace& workspace, const char* path);

	// False on export or write failure; the reason is logged.
	bool ExportMaterialXFile(Workspace& workspace, const char* path);
} // namespace editor
