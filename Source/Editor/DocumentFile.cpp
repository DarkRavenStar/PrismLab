// Source/Editor/DocumentFile.cpp
#include "Editor/DocumentFile.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include "Core/Hash.h"
#include "Core/Log.h"
#include "Editor/FileHandling.h"
#include "Editor/Workspace.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/Json.h"

namespace editor
{
	namespace
	{
		const char* const LOADED_DOCUMENT_NAME = "Material: opened document";  // documents keep the pointer
		// The range the inspector offers (the META_PROPERTY of NodeSettings::m_Width).
		constexpr f32 MINIMUM_NODE_WIDTH = 160.0f;
		constexpr f32 MAXIMUM_NODE_WIDTH = 480.0f;

		void SetError(std::string* error, const std::string& text)
		{
			if (error != nullptr)
			{
				*error = text;
			}
		}

		bool ReadWholeFile(const char* path, std::string& text)
		{
			return platform::ReadWholeFile(path, text) == platform::PlatformStatus::OK;
		}

		// The document as a file at `path`, written atomically.
		bool WriteDocumentFile(
			const reflect::Registry& registry,
			const MaterialDocument& document,
			const char* path,
			platform::FailedReplaceOp failedReplace,
			std::string* error
		)
		{
			const std::string text = WriteDocumentText(registry, DescribeDocumentFile(document));
			if (text.empty())
			{
				SetError(error, "editor::DocumentFile is not registered");
				return false;
			}
			const std::vector<u8> bytes(text.begin(), text.end());
			const platform::PlatformStatus status = platform::WriteFileAtomically(path, bytes, failedReplace);
			if (status != platform::PlatformStatus::OK)
			{
				SetError(error, std::string("cannot write ") + path + " (" + platform::GetPlatformStatusName(status) + ")");
				return false;
			}
			return true;
		}

		// Removes the autosave file that a save made useless. `path` is UTF-8.
		void RemoveAutosaveFile(Workspace& workspace, const std::string& path)
		{
			std::error_code error;
			std::filesystem::remove(std::filesystem::path(reinterpret_cast<const char8_t*>(path.c_str())), error);
			if (error)
			{
				LogToWorkspace(workspace, LogLevel::WARN, "Autosave file not removed: %s", path.c_str());
			}
		}

		// False when the recent file at `path` is gone: it leaves the list, and the log says so. `path` must not be an
		// entry of that list.
		bool CheckRecentFileExists(Workspace& workspace, const char* path)
		{
			if (!IsFileMissing(path))
			{
				return true;
			}

			LogToWorkspace(workspace, LogLevel::WARN, "Not there any more, removed from the recent files: %s", path);
			RemoveRecentFile(workspace.m_RecentFiles, path);
			return false;
		}

		// True when following the links from some node leads back to it. Kahn's algorithm: nodes with no incoming link are peeled
		// off repeatedly; whatever is left sits on a cycle (or downstream of one). The links are already range-checked.
		bool HasLinkCycle(const DocumentFile& file)
		{
			std::vector<u32> incomingCount(file.m_Nodes.size(), 0);
			for (const DocumentLink& link : file.m_Links)
			{
				++incomingCount[link.m_ToNode];
			}
			std::vector<u32> ready;
			for (u32 node = 0; node < incomingCount.size(); ++node)
			{
				if (incomingCount[node] == 0)
				{
					ready.push_back(node);
				}
			}
			size_t peeledCount = 0;
			while (!ready.empty())
			{
				const u32 node = ready.back();
				ready.pop_back();
				++peeledCount;
				for (const DocumentLink& link : file.m_Links)
				{
					if (link.m_FromNode == node && --incomingCount[link.m_ToNode] == 0)
					{
						ready.push_back(link.m_ToNode);
					}
				}
			}
			return peeledCount != file.m_Nodes.size();
		}
	} // namespace

	f32 ClampStoredNodeWidth(f32 width)
	{
		if (width == 0.0f) // 0 stands for the default card width
		{
			return width;
		}
		return std::isfinite(width) ? std::clamp(width, MINIMUM_NODE_WIDTH, MAXIMUM_NODE_WIDTH)
									: NodeSettings{}.m_Width;
	}

	DocumentFile DescribeDocumentFile(const MaterialDocument& document)
	{
		const material::NodeCatalog& catalogue = MaterialCatalogue();
		const material::MaterialDescription description = document.Describe();
		DocumentFile file;
		// Describe() skips nodes the catalogue does not know, so its list and the canvas list can differ. The settings are looked
		// up by node slot, in the order Describe() lists the nodes (graph::ListNodes, skipping the same nodes).
		std::vector<graph::NodeHandle> graphNodes;
		graph::ListNodes(document.Graph(), graphNodes);
		std::vector<u32> describedSlots;
		for (graph::NodeHandle handle : graphNodes)
		{
			graph::NodeRecord record;
			if (graph::GetNode(document.Graph(), handle, &record) == graph::Error::NONE &&
				record.m_Type < catalogue.Count())
			{
				describedSlots.push_back(handle.m_Index);
			}
		}
		for (u32 i = 0; i < description.m_Nodes.size(); ++i)
		{
			const material::DescriptionNode& node = description.m_Nodes[i];
			DocumentNode& saved = file.m_Nodes.emplace_back();
			saved.m_Type = catalogue.m_Name[node.m_Type];
			saved.m_Position[0] = node.m_Position.x;
			saved.m_Position[1] = node.m_Position.y;
			saved.m_Settings =
				i < describedSlots.size() ? document.StoredNodeSettingsOfSlot(describedSlots[i]) : NodeSettings{};
		}
		for (const material::DescriptionLink& link : description.m_Links)
		{
			file.m_Links.push_back({ link.m_FromNode, link.m_FromOutput, link.m_ToNode, link.m_ToInput });
		}
		for (const material::DescriptionValue& value : description.m_Values)
		{
			file.m_Values.push_back
			(
				{ value.m_Node, value.m_Input, { value.m_Value.x, value.m_Value.y, value.m_Value.z, value.m_Value.w } }
			);
		}
		for (const ui::FrameRow& frame : document.View().m_Frames)
		{
			file.m_Frames.push_back
			(
				{ frame.m_Title,
				  { frame.m_Position.x, frame.m_Position.y },
				  { frame.m_Size.x, frame.m_Size.y },
				  frame.m_NestingDepth }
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
			const u32 kind = material::FindNodeType(catalogue, file.m_Nodes[i].m_Type);
			if (kind == material::INVALID_TYPE)
			{
				SetError
				(
					error,
					"node " + std::to_string(i) + " has the unknown kind \"" + file.m_Nodes[i].m_Type + "\""
				);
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
		// One link per input: a second one would silently replace the first when the document is built.
		for (size_t i = 0; i < file.m_Links.size(); ++i)
		{
			for (size_t j = i + 1; j < file.m_Links.size(); ++j)
			{
				if (file.m_Links[i].m_ToNode == file.m_Links[j].m_ToNode &&
					file.m_Links[i].m_ToInput == file.m_Links[j].m_ToInput)
				{
					SetError
					(
						error,
						"links " + std::to_string(i) + " and " + std::to_string(j) + " both feed input " +
							std::to_string(file.m_Links[i].m_ToInput) + " of node " +
							std::to_string(file.m_Links[i].m_ToNode)
					);
					return false;
				}
			}
		}
		if (HasLinkCycle(file))
		{
			SetError(error, "the links form a cycle");
			return false;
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
		for (size_t i = 0; i < file.m_Nodes.size(); ++i)
		{
			const DocumentNode& node = file.m_Nodes[i];
			if (!std::isfinite(node.m_Position[0]) || !std::isfinite(node.m_Position[1]))
			{
				SetError(error, "node " + std::to_string(i) + " has a position that is not a finite number");
				return false;
			}
		}
		// Fit and the minimap compute their bounds from the frames: one NaN or infinity breaks both.
		for (size_t i = 0; i < file.m_Frames.size(); ++i)
		{
			const DocumentFrame& frame = file.m_Frames[i];
			const bool isPositionFinite = std::isfinite(frame.m_Position[0]) && std::isfinite(frame.m_Position[1]);
			const bool isSizeFinite = std::isfinite(frame.m_Size[0]) && std::isfinite(frame.m_Size[1]);
			if (!isPositionFinite || !isSizeFinite || frame.m_Size[0] < 0.0f || frame.m_Size[1] < 0.0f)
			{
				SetError
				(
					error,
					"frame " + std::to_string(i) +
						" has a position or size that is not a finite number, or a negative size"
				);
				return false;
			}
		}
		return true;
	}

	std::unique_ptr<MaterialDocument> BuildDocumentFromFile(
		const DocumentFile& file,
		const char* name,
		std::string* error,
		u32* skippedLinkCount
	)
	{
		if (skippedLinkCount != nullptr)
		{
			*skippedLinkCount = 0;
		}
		if (!ValidateDocumentFile(file, error))
		{
			return nullptr;
		}
		const material::NodeCatalog& catalogue = MaterialCatalogue();
		material::MaterialDescription description;
		for (const DocumentNode& node : file.m_Nodes)
		{
			description.m_Nodes.push_back({ material::FindNodeType(catalogue, node.m_Type),
											{ node.m_Position[0], node.m_Position[1] } });
		}
		for (const DocumentLink& link : file.m_Links)
		{
			description.m_Links.push_back({ link.m_FromNode, link.m_FromOutput, link.m_ToNode, link.m_ToInput });
		}
		for (const DocumentValue& value : file.m_Values)
		{
			description.m_Values.push_back
			(
				{ value.m_Node,
				  value.m_Input,
				  { value.m_Value[0], value.m_Value[1], value.m_Value[2], value.m_Value[3] } }
			);
		}
		std::unique_ptr<MaterialDocument> document =
			MakeMaterialDocument(description, name != nullptr ? name : LOADED_DOCUMENT_NAME, skippedLinkCount);
		if (!document)
		{
			SetError(error, "the document could not be created");
			return nullptr;
		}
		for (u32 i = 0; i < file.m_Nodes.size(); ++i)
		{
			NodeSettings settings = file.m_Nodes[i].m_Settings;
			settings.m_Width = ClampStoredNodeWidth(settings.m_Width);
			document->SetStoredNodeSettings(i, settings);
		}
		for (const DocumentFrame& saved : file.m_Frames)
		{
			ui::FrameRow frame;
			frame.m_Position = { saved.m_Position[0], saved.m_Position[1] };
			frame.m_Size = { saved.m_Size[0], saved.m_Size[1] };
			frame.m_NestingDepth = static_cast<u8>(saved.m_NestingDepth);
			document->AddStoredFrame(frame, saved.m_Title);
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

	bool ReadDocumentText(
		const reflect::Registry& registry,
		std::string_view text,
		DocumentFile& file,
		std::string* error
	)
	{
		const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::DocumentFile");
		if (fileType == nullptr)
		{
			SetError(error, "editor::DocumentFile is not registered");
			return false;
		}
		DocumentFile parsed;
		// Every document names its version and its type. Missing keys keep their value, so with the defaults in place `{}`
		// or another program's JSON would open as an empty material, and the next save would write over that file.
		parsed.m_Version = 0;
		parsed.m_Type.clear();
		const reflect::JsonResult result = reflect::ReadJson(text, &parsed, *fileType);
		if (!result.m_IsOk)
		{
			SetError(error, result.m_Message + " at offset " + std::to_string(result.m_Offset));
			return false;
		}

		if (parsed.m_Version == 0 || parsed.m_Type.empty())
		{
			SetError(error, "not a document: m_Version or m_Type is missing");
			return false;
		}

		file = std::move(parsed);
		return true;
	}

	std::string UndoFilePath(const char* documentPath)
	{
		return std::string(documentPath) + UNDO_FILE_SUFFIX;
	}

	u64 HashDocumentState(const reflect::Registry& registry, const DocumentFile& file)
	{
		const std::string text = WriteDocumentText(registry, file);
		return core::HashBytes64(text.data(), text.size());
	}

	bool SaveUndoFile(
		const undo::UndoHistory& history,
		const undo::UndoFileContext& context,
		const char* documentPath,
		std::string* error
	)
	{
		std::vector<u8> bytes;
		const undo::UndoFileStatus written = undo::WriteHistory(history, context, bytes);
		if (written != undo::UndoFileStatus::OK)
		{
			SetError(error, std::string("cannot save the undo history (") + undo::GetUndoFileStatusName(written) + ")");
			return false;
		}
		const std::string path = UndoFilePath(documentPath);
		const platform::PlatformStatus status = platform::WriteFileAtomically(path.c_str(), bytes);
		if (status != platform::PlatformStatus::OK)
		{
			SetError(error, "cannot write " + path + " (" + platform::GetPlatformStatusName(status) + ")");
			return false;
		}
		return true;
	}

	bool LoadUndoFile(
		undo::UndoHistory& history,
		const undo::UndoFileContext& context,
		const char* documentPath,
		std::string* error
	)
	{
		const std::string path = UndoFilePath(documentPath);
		std::vector<u8> bytes;
		if (platform::ReadWholeFile(path.c_str(), bytes) != platform::PlatformStatus::OK)
		{
			SetError(error, "cannot read " + path);
			return false;
		}
		const undo::UndoFileStatus status = undo::ReadHistory(bytes, context, history);
		if (status != undo::UndoFileStatus::OK)
		{
			SetError(error, path + ": " + undo::GetUndoFileStatusName(status));
			return false;
		}
		return true;
	}

	bool SaveDocumentFile(
		const reflect::Registry& registry,
		const MaterialDocument& document,
		const char* path,
		std::string* error
	)
	{
		return WriteDocumentFile(registry, document, path, platform::FailedReplaceOp::KEEP_TEMPORARY, error);
	}

	std::unique_ptr<MaterialDocument> LoadDocumentFile(
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		u32* skippedLinkCount
	)
	{
		if (skippedLinkCount != nullptr)
		{
			*skippedLinkCount = 0;
		}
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
		return BuildDocumentFromFile(file, LOADED_DOCUMENT_NAME, error, skippedLinkCount);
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
			LogToWorkspace
			(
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
		workspace.m_Document->MarkSaved(
		); // the undo tree remembers the saved state: IsModified() is false until the next edit
		LogToWorkspace(workspace, LogLevel::OK, "Saved %s", path);
		// Last: `path` may be the text of m_DocumentPath itself.
		workspace.m_DocumentPath = std::string(path);
		AddRecentFile(workspace.m_RecentFiles, workspace.m_DocumentPath);
		const std::string autosavePath =
			TakeAutosaveToRemove(workspace.m_Autosave, workspace.m_DocumentSerial, workspace.m_DocumentPath);
		if (!autosavePath.empty())
		{
			RemoveAutosaveFile(workspace, autosavePath);
		}

		return true;
	}

	bool OpenDocumentFromPath(Workspace& workspace, const char* path)
	{
		if (workspace.m_Engine.m_Registry == nullptr)
		{
			LogToWorkspace(workspace, LogLevel::ERR, "Open: the workspace has no reflection registry");
			return false;
		}
		std::string error;
		u32 skippedLinkCount = 0;
		std::unique_ptr<MaterialDocument> document =
			LoadDocumentFile(*workspace.m_Engine.m_Registry, path, &error, &skippedLinkCount);
		if (!document)
		{
			LogToWorkspace(workspace, LogLevel::ERR, "Open %s: %s", path, error.c_str());
			return false;
		}
		if (skippedLinkCount > 0)
		{
			LogToWorkspace
			(
				workspace,
				LogLevel::WARN,
				"Open %s: %u link(s) were left out because the graph refuses them (type rule); saving would drop them",
				path,
				static_cast<unsigned>(skippedLinkCount)
			);
		}
		// Copied first: `path` may be the text of m_DocumentPath, which ReplaceDocument clears.
		const std::string openedPath = path;
		ReplaceDocument(workspace, std::move(document));
		LogToWorkspace(workspace, LogLevel::OK, "Opened %s", openedPath.c_str());
		AddRecentFile(workspace.m_RecentFiles, openedPath);
		if (skippedLinkCount == 0)
		{
			workspace.m_DocumentPath = openedPath;
		}
		else
		{
			LogToWorkspace(workspace, LogLevel::WARN, "Save asks for a file name, so that this file stays complete");
		}

		return true;
	}

	void SaveOpenDocument(Workspace& workspace)
	{
		if (!workspace.m_DocumentPath.empty() && SaveDocumentToPath(workspace, workspace.m_DocumentPath.c_str()))
		{
			return;
		}

		workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT;
	}

	void RequestOpenRecentDocument(Workspace& workspace, const char* path)
	{
		const std::string recentPath = path; // `path` may be an entry of the list the check changes
		if (CheckRecentFileExists(workspace, recentPath.c_str()))
		{
			RequestDiscard(workspace, DiscardAction::OPEN_RECENT_DOCUMENT, recentPath.c_str());
		}
	}

	bool OpenRecentDocument(Workspace& workspace, const char* path)
	{
		const std::string recentPath = path;
		return CheckRecentFileExists(workspace, recentPath.c_str()) &&
			OpenDocumentFromPath(workspace, recentPath.c_str());
	}

	void EnableAutosave(Workspace& workspace, const char* folder, u64 sessionId)
	{
		workspace.m_Autosave.m_Folder = folder;
		workspace.m_Autosave.m_SessionId = sessionId;
		LogToWorkspace(workspace, LogLevel::INFO, "Autosave files go to %s", folder);
	}

	void UpdateAutosave(Workspace& workspace, f32 elapsedSeconds)
	{
		AutosaveState& state = workspace.m_Autosave;
		if (workspace.m_Options.m_IsScripted || state.m_Folder.empty() || !CanSaveDocument(workspace))
		{
			return;
		}

		const AutosaveDocument openDocument
		{
			.m_Serial = workspace.m_DocumentSerial,
			.m_Revision = workspace.m_Document->Revision(),
			.m_IsModified = workspace.m_Document->IsModified(),
		};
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
			LogToWorkspace(workspace, LogLevel::WARN, "Autosave: no free file name in %s", state.m_Folder.c_str());
			return;
		}

		const MaterialDocument& document = static_cast<const MaterialDocument&>(*workspace.m_Document);
		std::string error;
		// A failed write is tried again after the next interval; its temporary file is not kept.
		if (!WriteDocumentFile
		(
			*workspace.m_Engine.m_Registry,
			document,
			path.c_str(),
			platform::FailedReplaceOp::REMOVE_TEMPORARY,
			&error
		))
		{
			LogToWorkspace(workspace, LogLevel::WARN, "Autosave: %s", error.c_str());
			return;
		}

		RecordAutosave(state, openDocument, path);
		LogToWorkspace(workspace, LogLevel::INFO, "Autosaved to %s", path.c_str());
		CORE_LOG_INFO("autosaved to %s", path.c_str());
	}
} // namespace editor
