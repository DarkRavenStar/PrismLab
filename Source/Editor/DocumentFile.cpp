// Source/Editor/DocumentFile.cpp

#include "Editor/DocumentFile.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <system_error>
#include <utility>

#include "Core/Hash.h"
#include "Core/Log.h"
#include "Editor/FileHandling.h"
#include "Editor/SceneRecovery.h"
#include "Editor/Workspace.h"
#include "Platform/ContentURI.h"
#include "Platform/FilePath.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/JSON.h"

namespace
{

	// True when no slot of the pool was ever freed: the live slots are 0..count-1, every one in its first generation, and none is
	// retired (an undone addition: redo revives it, but a rebuilt graph hands it out as free). Only then does a graph rebuilt from
	// the file (slots handed out in file order) hold the same handles as the live one.
	template <typename Tag>
	bool IsPoolCompact(const core::HandlePool<Tag>& pool)
	{
		const core::SlotTable& slots = pool.m_Slots;

		for (u32 slot = 0; slot < slots.m_Capacity; ++slot)
		{
			const bool isInUse = core::IsSlotInUse(slots, slot);
			const bool isRetired = slots.m_Rows[slot].m_NextFreeOrState == core::SLOT_STATE_RETIRED;

			const u32 generation = core::GetSlotGeneration(slots, slot);

			if (isRetired || isInUse != (slot < slots.m_Count) || generation != 1)
			{
				return false;
			}
		}

		return true;
	}

	// An undo history targets graph slots and generations, which only a compact graph reproduces on load (see SaveUndoFile).
	bool IsGraphLayoutReproducible(const graph::Graph& graph)
	{
		const bool areNodesCompact = IsPoolCompact(graph.m_Nodes.m_Pool);

		if (!areNodesCompact)
		{
			return false;
		}

		const bool areSocketsCompact = IsPoolCompact(graph.m_Sockets.m_Pool);

		if (!areSocketsCompact)
		{
			return false;
		}

		const bool areLinksCompact = IsPoolCompact(graph.m_Links.m_Pool);

		return areLinksCompact;
	}

	// False when the socket table of this compact graph grew while a few of its slots were still free. The older slot
	// order gave the new slots out before those, so a file written with it has other slots for the same sockets.
	bool HasSocketOrderOfOlderBuilds(const graph::Graph& graph)
	{
		const u32 nodeCount = graph.m_Nodes.m_Pool.m_Slots.m_Count;
		u32 capacity = graph::GraphDesc{}.m_SocketCapacity;
		u32 socketCount = 0;

		for (u32 node = 0; node < nodeCount; ++node)
		{
			const u32 usedBefore = socketCount;

			for (u32 socket = graph.m_Nodes.m_FirstSocket[node]; socket != graph::INVALID_SLOT_INDEX;
				 socket = graph.m_Sockets.m_NextSocket[socket])
			{
				++socketCount;
			}

			const bool isGrown = socketCount > capacity;

			if (isGrown && usedBefore != capacity)
			{
				return false;
			}

			// as ReserveFreeSlots grows a full table
			capacity = isGrown ? std::max(capacity * 2, socketCount) : capacity;
		}

		return true;
	}

	// What this build can load from an undo file of a material document.
	undo::UndoFileContext MakeMaterialUndoContext(
		const reflect::Registry& registry,
		const graph::Graph& graph,
		u64 documentHash
	)
	{
		static const undo::ChangeDomain* const DOMAINS[] =
		{
			&graph::GRAPH_CHANGES,
			&editor::GRAPH_DOCUMENT_CHANGES,
		};

		const bool isOrderKept = HasSocketOrderOfOlderBuilds(graph);

		return
		{
			.m_Domains = DOMAINS,
			.m_Registry = &registry,
			.m_DocumentHash = documentHash,
			.m_Version = isOrderKept ? undo::UNDO_FILE_VERSION : undo::UNDO_FILE_VERSION_GROWN_TABLE,
		};
	}

	// documents keep the pointer
	const char* const LOADED_DOCUMENT_NAME = "Material: opened document";
	// No document has this serial: the name a recovered autosave file moves to is not the one of a document's autosave.
	constexpr u32 RECOVERED_AUTOSAVE_SERIAL = 0;
	// The range the inspector offers (the META_PROPERTY of NodeSettings::m_Width).
	constexpr f32 MINIMUM_NODE_WIDTH = 160.0f;
	constexpr f32 MAXIMUM_NODE_WIDTH = 480.0f;

	void SetDocumentFileError(std::string* error, const std::string& text)
	{
		if (error != nullptr)
		{
			*error = text;
		}
	}

	// The text of the document's file; false with `error` set when it must not be written.
	bool SerializeDocument(
		const reflect::Registry& registry,
		const editor::MaterialDocument& document,
		std::string& text,
		std::string* error
	)
	{
		const editor::DocumentFile file = editor::DescribeDocumentFile(document);

		// a file that Open would refuse is not written: it would replace one that opens
		if (!editor::ValidateDocumentFile(file, error))
		{
			return false;
		}

		text = editor::WriteDocumentText(registry, file);

		if (text.empty())
		{
			SetDocumentFileError(error, "editor::DocumentFile is not registered");

			return false;
		}

		return true;
	}

	// The document as a file at `path`, written atomically. `stamp` (may be null) receives the stamp of what was written.
	bool WriteDocumentFile(
		const reflect::Registry& registry,
		const editor::MaterialDocument& document,
		const char* path,
		platform::FailedReplaceOp failedReplace,
		std::string* error,
		platform::FileStamp* stamp
	)
	{
		std::string text;

		if (!SerializeDocument(registry, document, text, error))
		{
			return false;
		}

		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::PlatformStatus status = platform::WriteFileAtomically(path, bytes, failedReplace);

		if (status != platform::PlatformStatus::OK)
		{
			SetDocumentFileError
			(
				error,
				std::string("cannot write ") + path + " (" + platform::GetPlatformStatusName(status) + ")"
			);

			return false;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		return true;
	}

	// A path as UTF-8 text.
	std::string MakePathText(const std::filesystem::path& path)
	{
		const std::u8string text = path.u8string();

		return std::string(reinterpret_cast<const char*>(text.data()), text.size());
	}

	// Gives the file at `from` the name `to`, in place of a file that has it.
	bool RenameFile(const std::string& from, const std::string& to)
	{
		std::error_code error;
		std::filesystem::rename(platform::MakeFilePath(from), platform::MakeFilePath(to), error);

		return !error;
	}

	// After a save that failed: puts the backup back as it was. `error` gains where the old backup is when it cannot
	// take its name again.
	void RestoreBackup(
		editor::BackupRestoreOp restore,
		const std::string& backupPath,
		const std::string& setAsidePath,
		std::string* error
	)
	{
		if (restore == editor::BackupRestoreOp::REMOVE_NEW_BACKUP)
		{
			std::error_code ignored; // the save has failed already, and its error says why
			std::filesystem::remove(platform::MakeFilePath(backupPath), ignored);

			return;
		}

		if (restore != editor::BackupRestoreOp::RESTORE_SET_ASIDE_BACKUP)
		{
			return;
		}

		const bool isRestored = RenameFile(setAsidePath, backupPath);

		if (isRestored || error == nullptr)
		{
			return;
		}

		*error += "; the previous backup is at " + setAsidePath;
	}

	// The record of the open document's autosave.
	bool WriteDocumentRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath)
	{
		return editor::WriteRecoveryRecord
		(
			workspace,
			autosavePath,
			{
				.m_DocumentPath = editor::MakeAbsolutePathText(workspace.m_DocumentPath),
				.m_ScenePath = "",
				.m_DocumentHash = workspace.m_DocumentStamp.m_Hash,
				.m_DocumentSize = workspace.m_DocumentStamp.m_Size,
				.m_IsDocumentKnown = workspace.m_DocumentStamp.m_IsKnown,
			}
		);
	}

	// False when the file cannot be read, is not a record or is of another version.
	bool ReadRecoveryRecord(const reflect::Registry& registry, const char* path, editor::RecoveryRecord& record)
	{
		const reflect::TypeInfo* recordType = reflect::FindType(registry, "editor::RecoveryRecord");

		std::string text;

		if (recordType == nullptr)
		{
			return false;
		}

		const bool isRead = platform::TryReadWholeFile(path, text, editor::MAXIMUM_RECOVERY_FILE_BYTES);

		if (!isRead)
		{
			return false;
		}

		record = editor::RecoveryRecord();
		record.m_Version = 0; // the file has to name its version
		const reflect::JSONResult result = reflect::ReadJSON(text, &record, *recordType);

		return result.m_IsOk && record.m_Version == editor::RECOVERY_RECORD_VERSION;
	}

	// The hash of the document a file holds (HashDocumentState), so spacing and line ends do not count; false when the file
	// cannot be read as a document.
	bool ReadDocumentHash(const reflect::Registry& registry, const std::string& path, u64& hash)
	{
		std::string text;
		editor::DocumentFile file;

		const bool isRead = platform::TryReadWholeFile(path.c_str(), text, editor::MAXIMUM_DOCUMENT_FILE_BYTES) &&
			editor::ReadDocumentText(registry, text, file, nullptr);

		if (isRead)
		{
			hash = editor::HashDocumentState(registry, file);
		}

		return isRead;
	}

	// Whether the two files hold one and the same document. A file that cannot be read is not known to.
	bool HoldsSameDocument(const reflect::Registry& registry, const std::string& first, const std::string& second)
	{
		u64 firstHash = 0;
		u64 secondHash = 0;

		const bool isFirstRead = ReadDocumentHash(registry, first, firstHash);
		const bool isSecondRead = ReadDocumentHash(registry, second, secondHash);

		return isFirstRead && isSecondRead && firstHash == secondHash;
	}

	// The time of the last write, in the file system's clock; false when there is no file to ask.
	bool ReadFileWriteTime(const std::string& path, i64& writeTime)
	{
		std::error_code error;
		const std::filesystem::file_time_type written = std::filesystem::last_write_time(platform::MakeFilePath(path), error);

		if (error)
		{
			return false;
		}

		writeTime = static_cast<i64>(written.time_since_epoch().count());

		return true;
	}

	// How long ago the file was written; 0 when that is not known or its time lies in the future.
	u64 FileAgeMilliseconds(const std::string& path)
	{
		std::error_code error;
		const std::filesystem::file_time_type written = std::filesystem::last_write_time(platform::MakeFilePath(path), error);

		if (error)
		{
			return 0;
		}

		const auto age = std::filesystem::file_time_type::clock::now() - written;
		const i64 milliseconds = static_cast<i64>(std::chrono::duration_cast<std::chrono::milliseconds>(age).count());

		return static_cast<u64>(std::max<i64>(milliseconds, 0));
	}

	// Asked for a name with an extension. True when the text behind the last dot is a part of the name and no file type:
	// "rust 1.2", "rust v1.2b", "rust 1.2 dark".
	bool IsDotInsideName(const std::filesystem::path& path)
	{
		constexpr size_t FIRST_CHARACTER = 1; // behind the dot
		const std::filesystem::path extension = path.extension();
		const std::filesystem::path::string_type& text = extension.native();
		const bool isDotLast = text.size() <= FIRST_CHARACTER;

		if (isDotLast)
		{
			return true;
		}

		const bool startsWithDigit = text[FIRST_CHARACTER] >= '0' && text[FIRST_CHARACTER] <= '9';
		const bool hasSpace = std::ranges::find(text, std::filesystem::path::value_type(' ')) != text.end();

		return startsWithDigit || hasSpace;
	}

	// False when the recent file at `path` is gone: it leaves the list, and the log says so. `path` must not be an
	// entry of that list.
	bool CheckRecentFileExists(editor::Workspace& workspace, const char* path)
	{
		if (!editor::IsFileMissing(path))
		{
			return true;
		}

		LogToWorkspace(workspace, editor::LogLevel::WARN, "Not there any more, removed from the recent files: %s", path);

		editor::RemoveRecentFile(workspace.m_RecentFiles, path);

		return false;
	}

	// Takes one incoming link off every destination; a destination left with none is ready to be peeled.
	void ReleaseDestinations(const std::vector<u32>& destinations, std::vector<u32>& incomingCount, std::vector<u32>& ready)
	{
		for (u32 destination : destinations)
		{
			if (--incomingCount[destination] == 0)
			{
				ready.push_back(destination);
			}
		}
	}

	// True when following the links from some node leads back to it. Kahn's algorithm: nodes with no incoming link are peeled
	// off repeatedly; whatever is left sits on a cycle (or downstream of one). The links are already range-checked.
	bool HasLinkCycle(const editor::DocumentFile& file)
	{
		std::vector<u32> incomingCount(file.m_Nodes.size(), 0);
		std::vector<std::vector<u32>> outgoing(file.m_Nodes.size());

		for (const editor::DocumentLink& link : file.m_Links)
		{
			++incomingCount[link.m_ToNode];
			outgoing[link.m_FromNode].push_back(link.m_ToNode);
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

			ReleaseDestinations(outgoing[node], incomingCount, ready);
		}

		return peeledCount != file.m_Nodes.size();
	}
} // namespace

namespace editor
{
	std::string MakeAbsolutePathText(const std::string& path)
	{
		const bool isEmptyPath = path.empty();
		const bool isContentURI = platform::IsContentURI(path.c_str());

		if (isEmptyPath || isContentURI)
		{
			return path;
		}

		std::error_code error;
		const std::filesystem::path givenPath(reinterpret_cast<const char8_t*>(path.c_str())); // the result is stored and shown
		const std::filesystem::path absolutePath = std::filesystem::absolute(givenPath, error);

		return error ? path : MakePathText(absolutePath);
	}

	bool IsSamePathText(const std::string& first, const std::string& second)
	{
		const std::filesystem::path firstPath(reinterpret_cast<const char8_t*>(first.c_str()));
		const std::filesystem::path secondPath(reinterpret_cast<const char8_t*>(second.c_str()));

		return firstPath.lexically_normal().generic_u8string() == secondPath.lexically_normal().generic_u8string();
	}

	f32 ClampStoredNodeWidth(f32 width)
	{
		if (width == 0.0f) // 0 stands for the default card width
		{
			return width;
		}

		return std::isfinite(width) ? std::clamp(width, MINIMUM_NODE_WIDTH, MAXIMUM_NODE_WIDTH)
			: NodeSettings{}.m_Width;
	}

	editor::DocumentFile DescribeDocumentFile(const editor::MaterialDocument& document)
	{
		const material::NodeCatalog& catalogue = MaterialCatalogue();
		const material::MaterialDescription description = document.Describe();
		editor::DocumentFile file;
		// Describe() skips nodes the catalogue does not know, so its list and the canvas list can differ. The settings are looked
		// up by node slot, in the order Describe() lists the nodes (graph::ListNodes, skipping the same nodes).
		std::vector<graph::NodeHandle> graphNodes;
		graph::ListNodes(document.Graph(), graphNodes);
		std::vector<u32> describedSlots;
		const u32 catalogueTypeCount = catalogue.Count();

		for (graph::NodeHandle handle : graphNodes)
		{
			graph::NodeRecord record;
			const graph::Error findError = graph::FindNodeRecord(document.Graph(), handle, &record);

			if (findError == graph::Error::NONE && record.m_Type < catalogueTypeCount)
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
				i < describedSlots.size()
				? document.StoredNodeSettingsOfSlot(describedSlots[i])
				: NodeSettings{};
		}

		for (const material::DescriptionLink& link : description.m_Links)
		{
			file.m_Links.push_back(
			{
				.m_FromNode = link.m_FromNode,
				.m_FromOutput = link.m_FromOutput,
				.m_ToNode = link.m_ToNode,
				.m_ToInput = link.m_ToInput,
			});
		}

		for (const material::DescriptionValue& value : description.m_Values)
		{
			file.m_Values.push_back(
			{
				.m_Node = value.m_Node,
				.m_Input = value.m_Input,
				.m_Value = { value.m_Value.x, value.m_Value.y, value.m_Value.z, value.m_Value.w },
			});
		}

		for (const ui::FrameRow& frame : document.View().m_Frames)
		{
			file.m_Frames.push_back(
			{
				.m_Title = frame.m_Title,
				.m_Position = { frame.m_Position.x, frame.m_Position.y },
				.m_Size = { frame.m_Size.x, frame.m_Size.y },
				.m_NestingDepth = frame.m_NestingDepth,
			});
		}

		return file;
	}

	// Resolves the type of every node into `types`; false with `error` set when one is unknown.
	static bool ResolveNodeTypes(
		const editor::DocumentFile& file,
		const material::NodeCatalog& catalogue,
		std::vector<u32>& nodeTypes,
		std::string* error
	)
	{
		for (size_t i = 0; i < file.m_Nodes.size(); ++i)
		{
			const u32 nodeType = material::FindNodeType(catalogue, file.m_Nodes[i].m_Type);

			if (nodeType == material::INVALID_TYPE)
			{
				SetDocumentFileError
				(
					error,
					"node " + std::to_string(i) + " has the unknown node type \"" + file.m_Nodes[i].m_Type + "\""
				);

				return false;
			}

			nodeTypes.push_back(nodeType);
		}

		return true;
	}

	// Every link names nodes and sockets that exist, and no input is fed twice.
	static bool ValidateDocumentLinks(
		const editor::DocumentFile& file,
		const material::NodeCatalog& catalogue,
		const std::vector<u32>& nodeTypes,
		std::string* error
	)
	{
		const size_t nodeCount = nodeTypes.size();

		for (size_t i = 0; i < file.m_Links.size(); ++i)
		{
			const editor::DocumentLink& link = file.m_Links[i];

			if (link.m_FromNode >= nodeCount || link.m_ToNode >= nodeCount ||
				link.m_FromOutput >= catalogue.m_OutputCount[nodeTypes[link.m_FromNode]] ||
				link.m_ToInput >= catalogue.m_InputCount[nodeTypes[link.m_ToNode]])
			{
				SetDocumentFileError(error, "link " + std::to_string(i) + " names a node or socket that does not exist");

				return false;
			}
		}

		// One link per input: a second one would silently replace the first when the document is built.
		std::vector<size_t> order(file.m_Links.size());

		for (size_t i = 0; i < order.size(); ++i)
		{
			order[i] = i;
		}

		// stable, so the report names the two lowest link indices that feed the same input, the same pair every time
		std::stable_sort
		(
			order.begin(),
			order.end(),
			[&file](size_t first, size_t second)
			{
				const DocumentLink& a = file.m_Links[first];
				const DocumentLink& b = file.m_Links[second];

				return std::pair(a.m_ToNode, a.m_ToInput) < std::pair(b.m_ToNode, b.m_ToInput);
			}
		);

		for (size_t index = 1; index < order.size(); ++index)
		{
			const size_t i = order[index - 1];
			const size_t j = order[index];

			if (file.m_Links[i].m_ToNode == file.m_Links[j].m_ToNode &&
				file.m_Links[i].m_ToInput == file.m_Links[j].m_ToInput)
			{
				SetDocumentFileError
				(
					error,
					"links " + std::to_string(i) + " and " + std::to_string(j) + " both feed input " +
						std::to_string(file.m_Links[i].m_ToInput) + " of node " + std::to_string(file.m_Links[i].m_ToNode)
				);

				return false;
			}
		}

		return true;
	}

	// True when every component of the stored value is a finite number.
	static bool IsStoredValueFinite(const DocumentValue& value)
	{
		for (f32 component : value.m_Value)
		{
			if (!std::isfinite(component))
			{
				return false;
			}
		}

		return true;
	}

	// Every stored value names a node and input that exist.
	static bool ValidateDocumentValues(
		const editor::DocumentFile& file,
		const material::NodeCatalog& catalogue,
		const std::vector<u32>& nodeTypes,
		std::string* error
	)
	{
		const size_t nodeCount = nodeTypes.size();

		for (size_t i = 0; i < file.m_Values.size(); ++i)
		{
			const DocumentValue& value = file.m_Values[i];

			if (value.m_Node >= nodeCount ||
				value.m_Input >= catalogue.m_InputCount[nodeTypes[value.m_Node]])
			{
				SetDocumentFileError(error, "value " + std::to_string(i) + " names a node or input that does not exist");

				return false;
			}

			const bool isValueFinite = IsStoredValueFinite(value);

			if (!isValueFinite)
			{
				SetDocumentFileError(error, "value " + std::to_string(i) + " contains a non-finite component");

				return false;
			}
		}

		return true;
	}

	// Node positions and frame geometry are finite numbers.
	static bool ValidateDocumentGeometry(const editor::DocumentFile& file, std::string* error)
	{
		for (size_t i = 0; i < file.m_Nodes.size(); ++i)
		{
			const DocumentNode& node = file.m_Nodes[i];

			const bool isPositionXFinite = std::isfinite(node.m_Position[0]);
			const bool isPositionYFinite = std::isfinite(node.m_Position[1]);

			if (!isPositionXFinite || !isPositionYFinite)
			{
				SetDocumentFileError(error, "node " + std::to_string(i) + " has a position that is not a finite number");

				return false;
			}
		}

		// Fit and the minimap compute their bounds from the frames: one NaN or infinity breaks both.
		for (size_t i = 0; i < file.m_Frames.size(); ++i)
		{
			const DocumentFrame& frame = file.m_Frames[i];
			const bool isPositionXFinite = std::isfinite(frame.m_Position[0]);
			const bool isPositionYFinite = std::isfinite(frame.m_Position[1]);
			const bool isSizeWidthFinite = std::isfinite(frame.m_Size[0]);
			const bool isSizeHeightFinite = std::isfinite(frame.m_Size[1]);
			const bool isPositionFinite = isPositionXFinite && isPositionYFinite;
			const bool isSizeFinite = isSizeWidthFinite && isSizeHeightFinite;

			if (!isPositionFinite || !isSizeFinite || frame.m_Size[0] < 0.0f || frame.m_Size[1] < 0.0f)
			{
				SetDocumentFileError
				(
					error,
					"frame " + std::to_string(i) + " has a position or size that is not a finite number, or a negative size"
				);

				return false;
			}
		}

		return true;
	}

	bool ValidateDocumentFile(const editor::DocumentFile& file, std::string* error)
	{
		// the version first: a file from a newer build says so, whatever else is wrong with it
		if (file.m_Version > DOCUMENT_FILE_VERSION)
		{
			SetDocumentFileError
			(
				error,
				"the file is version " + std::to_string(file.m_Version) + ", this build reads up to " +
					std::to_string(DOCUMENT_FILE_VERSION)
			);

			return false;
		}

		const size_t largestTable =
			std::max({ file.m_Nodes.size(), file.m_Links.size(), file.m_Values.size(), file.m_Frames.size() });

		if (largestTable > MAXIMUM_DOCUMENT_ITEM_COUNT)
		{
			const std::string limit = std::to_string(MAXIMUM_DOCUMENT_ITEM_COUNT);
			SetDocumentFileError(error, "document exceeds the maximum item count of " + limit);

			return false;
		}

		if (file.m_Type != DOCUMENT_TYPE_MATERIAL)
		{
			SetDocumentFileError(error, "document type \"" + file.m_Type + "\" is not supported");

			return false;
		}

		if (!IsMaterialSceneAvailable())
		{
			SetDocumentFileError(error, "this build has no material node catalogue");

			return false;
		}

		const material::NodeCatalog& catalogue = MaterialCatalogue();
		std::vector<u32> nodeTypes;

		const bool areNodeTypesResolved = ResolveNodeTypes(file, catalogue, nodeTypes, error);

		if (!areNodeTypesResolved)
		{
			return false;
		}

		const bool areLinksValid = ValidateDocumentLinks(file, catalogue, nodeTypes, error);

		if (!areLinksValid)
		{
			return false;
		}

		if (HasLinkCycle(file))
		{
			SetDocumentFileError(error, "the links form a cycle");

			return false;
		}

		const bool areValuesValid = ValidateDocumentValues(file, catalogue, nodeTypes, error);

		if (!areValuesValid)
		{
			return false;
		}

		const bool isGeometryValid = ValidateDocumentGeometry(file, error);

		return isGeometryValid;
	}

	std::unique_ptr<editor::MaterialDocument> BuildDocumentFromFile(
		const editor::DocumentFile& file,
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
			description.m_Nodes.push_back(
			{
				.m_Type = material::FindNodeType(catalogue, node.m_Type),
				.m_Position = { node.m_Position[0], node.m_Position[1] },
			});
		}

		for (const editor::DocumentLink& link : file.m_Links)
		{
			description.m_Links.push_back(
			{
				.m_FromNode = link.m_FromNode,
				.m_FromOutput = link.m_FromOutput,
				.m_ToNode = link.m_ToNode,
				.m_ToInput = link.m_ToInput,
			});
		}

		for (const DocumentValue& value : file.m_Values)
		{
			description.m_Values.push_back(
			{
				.m_Node = value.m_Node,
				.m_Input = value.m_Input,
				.m_Value =
				{
					.x = value.m_Value[0],
					.y = value.m_Value[1],
					.z = value.m_Value[2],
					.w = value.m_Value[3],
				},
			});
		}

		std::unique_ptr<editor::MaterialDocument> document =
			MakeMaterialDocument(description, name != nullptr ? name : LOADED_DOCUMENT_NAME, skippedLinkCount);

		if (!document)
		{
			SetDocumentFileError(error, "the document could not be created");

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
			frame.m_Position = { .x = saved.m_Position[0], .y = saved.m_Position[1] };
			frame.m_Size = { .x = saved.m_Size[0], .y = saved.m_Size[1] };
			frame.m_NestingDepth = static_cast<u8>(saved.m_NestingDepth);
			document->AddStoredFrame(frame, saved.m_Title);
		}

		document->ResetHistory();

		return document;
	}

	std::string WriteDocumentText(const reflect::Registry& registry, const editor::DocumentFile& file)
	{
		const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::DocumentFile");

		if (fileType == nullptr)
		{
			return "";
		}

		std::string text;
		reflect::WriteJSON(text, &file, *fileType, { .m_UsePrettyPrint = true });
		text += '\n';

		return text;
	}

	bool ReadDocumentText(
		const reflect::Registry& registry,
		std::string_view text,
		editor::DocumentFile& file,
		std::string* error
	)
	{
		const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::DocumentFile");

		if (fileType == nullptr)
		{
			SetDocumentFileError(error, "editor::DocumentFile is not registered");

			return false;
		}

		editor::DocumentFile parsed;
		// Every document names its version and its type. Missing keys keep their value, so with the defaults in place `{}`
		// or another program's JSON would open as an empty material, and the next save would write over that file.
		parsed.m_Version = 0;
		parsed.m_Type.clear();
		// One more than allowed: ValidateDocumentFile names the limit; a file with far more must not fill the memory first.
		const reflect::JSONOptions options = { .m_MaximumElementCount = MAXIMUM_DOCUMENT_ITEM_COUNT + 1ull };
		const reflect::JSONResult result = reflect::ReadJSON(text, &parsed, *fileType, options);

		if (!result.m_IsOk)
		{
			SetDocumentFileError(error, result.m_Message + " at offset " + std::to_string(result.m_Offset));

			return false;
		}

		const bool hasType = !parsed.m_Type.empty();

		if (parsed.m_Version == 0 || !hasType)
		{
			SetDocumentFileError(error, "not a document: m_Version or m_Type is missing");

			return false;
		}

		file = std::move(parsed);

		return true;
	}

	std::string UndoFilePath(const char* documentPath)
	{
		return std::string(documentPath) + UNDO_FILE_SUFFIX;
	}

	u64 HashDocumentState(const reflect::Registry& registry, const editor::DocumentFile& file)
	{
		const std::string text = editor::WriteDocumentText(registry, file);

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
			SetDocumentFileError
			(
				error,
				std::string("cannot save the undo history (") + undo::GetUndoFileStatusName(written) + ")"
			);

			return false;
		}

		const std::string path = UndoFilePath(documentPath);
		const platform::PlatformStatus status = platform::WriteFileAtomically(path.c_str(), bytes);

		if (status != platform::PlatformStatus::OK)
		{
			SetDocumentFileError(error, "cannot write " + path + " (" + platform::GetPlatformStatusName(status) + ")");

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

		if (platform::ReadWholeFile(path.c_str(), bytes, MAXIMUM_UNDO_FILE_BYTES) != platform::PlatformStatus::OK)
		{
			SetDocumentFileError(error, "cannot read " + path);

			return false;
		}

		undo::UndoFileContext agedContext = context;
		agedContext.m_FileAgeMs = FileAgeMilliseconds(path);
		const undo::UndoFileStatus status = undo::ReadHistory(bytes, agedContext, history);

		if (status != undo::UndoFileStatus::OK)
		{
			SetDocumentFileError(error, path + ": " + undo::GetUndoFileStatusName(status));

			return false;
		}

		return true;
	}

	// Step 1 of a save: the old backup, if there is one, steps aside whole. `hasOldBackup` tells whether it did.
	static bool SetAsideOldBackup(
		const std::string& backupPath,
		const std::string& setAsidePath,
		bool& hasOldBackup,
		std::string* error
	)
	{
		std::error_code statusError; // the type below says all that is needed
		const std::filesystem::file_type backupType =
			std::filesystem::status(platform::MakeFilePath(backupPath), statusError).type();

		hasOldBackup = backupType == std::filesystem::file_type::regular;

		if (!hasOldBackup && backupType != std::filesystem::file_type::not_found)
		{
			SetDocumentFileError(error, "cannot write " + backupPath + ": what is there is not a file that can be replaced");

			return false;
		}

		// Nothing has changed if the old backup cannot be moved.
		bool isSetAside = true; // with no old backup there is nothing to move

		if (hasOldBackup)
		{
			isSetAside = RenameFile(backupPath, setAsidePath);
		}

		if (!isSetAside)
		{
			SetDocumentFileError(error, "cannot write " + backupPath + ": the old backup cannot be moved to " + setAsidePath);

			return false;
		}

		return true;
	}

	// After the file was replaced: makes sure that what the save read, and what another program wrote since, are still
	// somewhere. A backup that holds something else than `previous` is such a write, and the next save would replace it: it
	// moves to a file of its own, whose path `otherWritePath` receives, and `previous` becomes the backup again. When it
	// cannot move, it stays the backup, `otherWritePath` receives that path and `previous` is not kept.
	static void KeepReplacedContent(
		const char* path,
		const std::string& backupPath,
		const std::vector<u8>& previous,
		bool hasNewBackup,
		std::string* otherWritePath
	)
	{
		const bool isBackupMissing = !hasNewBackup && IsFileMissing(backupPath.c_str());

		// the file was gone by the time it was replaced: what the save read is what there is to keep
		if (isBackupMissing)
		{
			const platform::PlatformStatus kept =
				platform::WriteFileAtomically(backupPath.c_str(), previous, platform::FailedReplaceOp::REMOVE_TEMPORARY);

			if (kept != platform::PlatformStatus::OK)
			{
				CORE_LOG_WARNING("cannot write %s", backupPath.c_str());
			}

			return;
		}

		std::vector<u8> replaced;
		const platform::PlatformStatus read = platform::ReadWholeFile(backupPath.c_str(), replaced);

		if (read != platform::PlatformStatus::OK)
		{
			CORE_LOG_WARNING
			(
				"cannot read %s back to see whether another program wrote %s during the save",
				backupPath.c_str(),
				path
			);

			return;
		}

		if (replaced == previous)
		{
			return;
		}

		std::string keptPath = editor::FreeReplacedFilePath(path);
		// a move, not a copy: a program that still writes to the file it holds open writes to what is kept
		const bool isKept = !keptPath.empty() && RenameFile(backupPath, keptPath);

		if (isKept)
		{
			const platform::PlatformStatus restored =
				platform::WriteFileAtomically(backupPath.c_str(), previous, platform::FailedReplaceOp::REMOVE_TEMPORARY);

			if (restored != platform::PlatformStatus::OK)
			{
				CORE_LOG_WARNING("cannot write %s: what %s held before the save is not kept", backupPath.c_str(), path);
			}

			// The new backup is no more open to others than the file it held. Some file systems have no permissions.
			std::error_code permissionError;
			const std::filesystem::perms permissions =
				std::filesystem::status(platform::MakeFilePath(keptPath), permissionError).permissions();

			if (!permissionError)
			{
				std::filesystem::permissions(platform::MakeFilePath(backupPath), permissions, permissionError);
			}
		}

		if (otherWritePath != nullptr)
		{
			// what could not move is in the backup
			*otherWritePath = isKept ? std::move(keptPath) : backupPath;
		}
	}

	bool SaveDocumentFile(
		const reflect::Registry& registry,
		const editor::MaterialDocument& document,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp,
		std::string* otherWritePath,
		const SaveStep& beforeReplace
	)
	{
		if (otherWritePath != nullptr)
		{
			otherWritePath->clear();
		}

		// An Android SAF URI cannot take a sibling .bak file: the document is written without a backup.
		if (platform::IsContentURI(path))
		{
			return WriteDocumentFile(registry, document, path, platform::FailedReplaceOp::REMOVE_TEMPORARY, error, stamp);
		}

		std::vector<u8> previous;
		const platform::PlatformStatus readStatus = platform::ReadWholeFile(path, previous);

		if (readStatus == platform::PlatformStatus::NOT_FOUND) // a new file: there is nothing to keep
		{
			return WriteDocumentFile(registry, document, path, platform::FailedReplaceOp::KEEP_TEMPORARY, error, stamp);
		}

		if (readStatus != platform::PlatformStatus::OK)
		{
			SetDocumentFileError
			(
				error,
				std::string("cannot read ") + path + " to back it up (" + platform::GetPlatformStatusName(readStatus) + ")"
			);

			return false;
		}

		std::string text;

		if (!SerializeDocument(registry, document, text, error))
		{
			return false;
		}

		const std::string backupPath = std::string(path) + BACKUP_FILE_SUFFIX;
		// Each process sets the backup aside under a name of its own: two editors saving one file cannot take each other's.
		const std::string setAsidePath =
			std::string(path) + SET_ASIDE_BACKUP_SUFFIX + "." + std::to_string(editor::CurrentProcessNumber());

		bool hasOldBackup = false;

		if (!SetAsideOldBackup(backupPath, setAsidePath, hasOldBackup, error))
		{
			return false;
		}

		if (beforeReplace.m_Run != nullptr)
		{
			beforeReplace.m_Run(beforeReplace.m_UserData);
		}

		// Step 2: the new content takes the place of the file, which becomes the backup.
		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::BackupWriteResult written = platform::WriteFileAtomicallyWithBackup(path, bytes, backupPath.c_str());

		if (written.m_Status != platform::PlatformStatus::OK)
		{
			const std::string refused = written.m_IsBackupRefused ? backupPath : std::string(path);
			SetDocumentFileError
			(
				error,
				"cannot write " + refused + " (" + platform::GetPlatformStatusName(written.m_Status) + ")"
			);

			RestoreBackup(ChooseBackupRestore(hasOldBackup, written.m_HasBackup), backupPath, setAsidePath, error);

			return false;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		KeepReplacedContent(path, backupPath, previous, written.m_HasBackup, otherWritePath);

		if (hasOldBackup)
		{
			// the save has succeeded: a file that cannot be removed only stays behind
			std::error_code ignored;
			std::filesystem::remove(platform::MakeFilePath(setAsidePath), ignored);
		}

		return true;
	}

	std::unique_ptr<editor::MaterialDocument> LoadDocumentFile(
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		u32* skippedLinkCount,
		platform::FileStamp* stamp
	)
	{
		if (skippedLinkCount != nullptr)
		{
			*skippedLinkCount = 0;
		}

		std::string text;

		if (!platform::TryReadWholeFile(path, text, MAXIMUM_DOCUMENT_FILE_BYTES))
		{
			SetDocumentFileError(error, std::string("cannot read ") + path);

			return nullptr;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		editor::DocumentFile file;

		if (!ReadDocumentText(registry, text, file, error))
		{
			return nullptr;
		}

		return BuildDocumentFromFile(file, LOADED_DOCUMENT_NAME, error, skippedLinkCount);
	}

	const editor::MaterialDocument* AsMaterialDocument(const editor::Workspace& workspace)
	{
		const editor::IDocument* document = workspace.m_Document.get();

		if (document == nullptr)
		{
			return nullptr;
		}

		const bool isMaterial = std::strcmp(document->TypeName(), DOCUMENT_TYPE_MATERIAL) == 0;

		return isMaterial ? static_cast<const editor::MaterialDocument*>(document) : nullptr;
	}

	editor::MaterialDocument* AsMaterialDocument(editor::Workspace& workspace)
	{
		const editor::Workspace& constWorkspace = workspace;

		return const_cast<editor::MaterialDocument*>(AsMaterialDocument(constWorkspace));
	}

	bool CanSaveDocument(const editor::Workspace& workspace)
	{
		const bool hasRegistry = workspace.m_Engine.m_Registry != nullptr;
		const bool hasMaterialDocument = AsMaterialDocument(workspace) != nullptr;

		return hasRegistry && hasMaterialDocument;
	}

	// Why a save leaves what stands at `path` as it is: a file of the user's, or one that cannot be read. Null when a save
	// may write there: nothing there, an empty file or an undo history.
	static const char* ReasonToKeepUndoFile(const std::string& path)
	{
		std::vector<u8> bytes;
		const platform::PlatformStatus status = platform::ReadWholeFile(path.c_str(), bytes, MAXIMUM_UNDO_FILE_BYTES);
		const bool isReadable = status == platform::PlatformStatus::OK;
		const size_t size = bytes.size();
		const bool isMissing = status == platform::PlatformStatus::NOT_FOUND;

		if (isMissing || (isReadable && size == 0))
		{
			return nullptr;
		}

		if (!isReadable)
		{
			return "cannot be read";
		}

		u32 magic = 0;

		if (size >= sizeof(magic))
		{
			std::memcpy(&magic, bytes.data(), sizeof(magic));
		}

		return magic == undo::UNDO_FILE_MAGIC ? nullptr : "is not an undo history";
	}

	// Writes the undo tree beside the saved file, so the history survives a restart. The hash is of the document as saved: an edit
	// made outside the editor makes the file stale and the next Open refuses it. A graph that was ever edited by deleting leaves
	// slots a rebuilt graph does not have, so its history is not saved (and an older undo file is removed).
	static void SaveUndoBesideDocument(editor::Workspace& workspace, const editor::MaterialDocument& document, const char* path)
	{
		// The user granted access to the picked document alone: Android refuses the URI of a file beside it with an exception.
		if (platform::IsContentURI(path))
		{
			return;
		}

		const reflect::Registry& registry = *workspace.m_Engine.m_Registry;
		const std::string undoPath = UndoFilePath(path);

		if (const char* const reason = ReasonToKeepUndoFile(undoPath))
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Save: %s %s and is left as it is; no history is kept",
				undoPath.c_str(),
				reason
			);

			return;
		}

		if (!IsGraphLayoutReproducible(document.Graph()))
		{
			std::error_code ignored;
			std::filesystem::remove(platform::MakeFilePath(undoPath), ignored);

			return;
		}

		const u64 hash = HashDocumentState(registry, editor::DescribeDocumentFile(document));
		const undo::UndoFileContext context = MakeMaterialUndoContext(registry, document.Graph(), hash);
		std::string error;

		if (!SaveUndoFile(document.Graph().m_History, context, path, &error))
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Save: undo history not kept: %s", error.c_str());
		}
	}

	// Restores the undo tree saved beside `path` into a document just built from that file. Silent when there is none; a stale or
	// foreign file is reported and the document keeps its empty history.
	static void LoadUndoBesideDocument(editor::Workspace& workspace, editor::MaterialDocument& document, const char* path)
	{
		if (platform::IsContentURI(path)) // no undo file was written beside it (see SaveUndoBesideDocument)
		{
			return;
		}

		std::error_code existsError;
		const bool hasUndoFile = std::filesystem::exists(platform::MakeFilePath(UndoFilePath(path)), existsError);

		if (!hasUndoFile && !existsError)
		{
			return;
		}

		const reflect::Registry& registry = *workspace.m_Engine.m_Registry;
		const u64 hash = HashDocumentState(registry, editor::DescribeDocumentFile(document));
		const undo::UndoFileContext context = MakeMaterialUndoContext(registry, document.Graph(), hash);
		std::string error;

		if (!LoadUndoFile(document.RestorableHistory(), context, path, &error))
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Open: undo history not restored: %s", error.c_str());
		}
	}

	std::string AddMissingExtension(const std::string& path, const char* extension)
	{
		const bool isEmptyPath = path.empty();
		const bool isContentURI = platform::IsContentURI(path.c_str());
		const std::filesystem::path name = platform::MakeFilePath(path);
		const bool hasExtension = name.has_extension() && !IsDotInsideName(name);

		if (isEmptyPath || isContentURI || hasExtension)
		{
			return path;
		}

		const std::string longer = path + extension;
		std::error_code error;
		const bool isTaken = std::filesystem::exists(platform::MakeFilePath(longer), error);
		const bool isUnknown = static_cast<bool>(error);

		return isTaken || isUnknown ? path : longer;
	}

	bool SaveDocumentToPath(editor::Workspace& workspace, const char* path)
	{
		const editor::MaterialDocument* document = AsMaterialDocument(workspace);

		if (document == nullptr || workspace.m_Engine.m_Registry == nullptr)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Save: the open document is not a material graph (File > New: Material scene)"
			);

			return false;
		}

		std::string error;
		platform::FileStamp stamp;
		std::string otherWritePath;

		if (!SaveDocumentFile(*workspace.m_Engine.m_Registry, *document, path, &error, &stamp, &otherWritePath))
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Save: %s", error.c_str());

			return false;
		}

		// the undo tree remembers the saved state: IsModified() is false until the next edit
		workspace.m_Document->MarkSaved();
		LogToWorkspace(workspace, editor::LogLevel::OK, "Saved %s", path);

		if (!otherWritePath.empty())
		{
			const bool isInBackup = otherWritePath == std::string(path) + BACKUP_FILE_SUFFIX;

			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Save: another program wrote %s while it was being saved; what it wrote is kept in %s%s",
				path,
				otherWritePath.c_str(),
				isInBackup ? " until the next save" : ""
			);
		}

		SaveUndoBesideDocument(workspace, *document, path);
		// Last: `path` may be the text of m_DocumentPath itself.
		workspace.m_DocumentPath = std::string(path);
		workspace.m_DocumentStamp = stamp;
		workspace.m_IsOverwriteQuestionOpen = false;
		// A question about this document's changes has its answer, also when the save was started before it was asked.
		workspace.m_IsDiscardWaitingForSave = workspace.m_PendingDiscard != DiscardAction::NONE;
		AddRecentFile(workspace.m_RecentFiles, workspace.m_DocumentPath);
		// The changes are in a file of the user's now: nothing is left to recover, whether the autosave file goes or not.
		RemoveOwnRecoveryRecord(workspace, FindWrittenAutosave(workspace.m_Autosave, workspace.m_DocumentSerial));

		const std::string autosavePath =
			TakeAutosaveToRemove(workspace.m_Autosave, workspace.m_DocumentSerial, workspace.m_DocumentPath);

		if (!autosavePath.empty())
		{
			RemoveAutosaveFile(workspace, autosavePath);
		}

		return true;
	}

	bool OpenDocumentFromPath(editor::Workspace& workspace, const char* path)
	{
		if (workspace.m_Engine.m_Registry == nullptr)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Open: the workspace has no reflection registry");

			return false;
		}

		std::string error;
		u32 skippedLinkCount = 0;
		platform::FileStamp stamp;
		std::unique_ptr<editor::MaterialDocument> document =
			LoadDocumentFile(*workspace.m_Engine.m_Registry, path, &error, &skippedLinkCount, &stamp);

		if (!document)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Open %s: %s", path, error.c_str());

			return false;
		}

		if (skippedLinkCount > 0)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Open %s: %u link(s) were left out because the graph refuses them (type rule); saving would drop them",
				path,
				static_cast<u32>(skippedLinkCount)
			);
		}

		// Copied first: `path` may be the text of m_DocumentPath, which ReplaceDocument clears.
		const std::string openedPath = path;
		LoadUndoBesideDocument(workspace, *document, openedPath.c_str());
		ReplaceDocument(workspace, std::move(document));
		LogToWorkspace(workspace, editor::LogLevel::OK, "Opened %s", openedPath.c_str());
		AddRecentFile(workspace.m_RecentFiles, openedPath);

		if (skippedLinkCount == 0)
		{
			workspace.m_DocumentPath = openedPath;
			workspace.m_DocumentStamp = stamp;
		}
		else
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Save asks for a file name, so that this file stays complete");
		}

		return true;
	}

	// Another program changed the document's file: the popup asks what to do. Nobody answers it in an unattended run, which
	// leaves the file alone and fails.
	static void AskBeforeOverwrite(editor::Workspace& workspace)
	{
		if (!editor::IsUnattendedRun(workspace))
		{
			workspace.m_IsOverwriteQuestionOpen = true;

			return;
		}

		LogToWorkspace
		(
			workspace,
			editor::LogLevel::ERR,
			"Save: another program changed %s since this editor read or wrote it; nothing was written",
			workspace.m_DocumentPath.c_str()
		);

		if (workspace.m_StartupFailure.empty())
		{
			workspace.m_StartupFailure = workspace.m_Log.back().m_Text;
		}
	}

	void SaveOpenDocument(editor::Workspace& workspace)
	{
		const bool hasPath = !workspace.m_DocumentPath.empty();

		if (hasPath)
		{
			const bool isFileChanged = platform::HasFileChanged(workspace.m_DocumentPath.c_str(), workspace.m_DocumentStamp);

			if (isFileChanged)
			{
				AskBeforeOverwrite(workspace);

				return;
			}

			const bool isSaved = SaveDocumentToPath(workspace, workspace.m_DocumentPath.c_str());

			if (isSaved)
			{
				return;
			}
		}

		workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT;
	}

	void AnswerOverwriteQuestion(editor::Workspace& workspace, editor::OverwriteAnswer answer)
	{
		if (!workspace.m_IsOverwriteQuestionOpen)
		{
			return;
		}

		workspace.m_IsOverwriteQuestionOpen = false;

		switch (answer)
		{
			case editor::OverwriteAnswer::OVERWRITE:
			{
				const bool isSaved = SaveDocumentToPath(workspace, workspace.m_DocumentPath.c_str());

				if (!isSaved)
				{
					workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT; // as SaveOpenDocument does after a failed write
				}

				break;
			}
			case editor::OverwriteAnswer::SAVE_AS: workspace.m_FileRequest = FileRequest::SAVE_DOCUMENT; break;
			case editor::OverwriteAnswer::CANCEL: workspace.m_IsDiscardWaitingForSave = false; break;
		}
	}

	void RequestOpenRecentDocument(editor::Workspace& workspace, const char* path)
	{
		const std::string recentPath = path; // `path` may be an entry of the list the check changes

		if (CheckRecentFileExists(workspace, recentPath.c_str()))
		{
			RequestDiscard(workspace, DiscardAction::OPEN_RECENT_DOCUMENT, recentPath.c_str());
		}
	}

	bool OpenRecentDocument(editor::Workspace& workspace, const char* path)
	{
		const std::string recentPath = path;
		const bool isRecentPresent = CheckRecentFileExists(workspace, recentPath.c_str());

		if (!isRecentPresent)
		{
			return false;
		}

		const bool isOpened = OpenDocumentFromPath(workspace, recentPath.c_str());

		return isOpened;
	}

	void EnableAutosave(editor::Workspace& workspace, const char* folder, u64 sessionId)
	{
		workspace.m_Autosave.m_Folder = folder;
		workspace.m_Autosave.m_SessionId = sessionId;
		LogToWorkspace(workspace, editor::LogLevel::INFO, "Autosave files go to %s", folder);
	}

	void UpdateAutosave(editor::Workspace& workspace, f32 elapsedSeconds)
	{
		UpdateSceneAutosave(workspace, elapsedSeconds);

		AutosaveState& state = workspace.m_Autosave;

		const bool hasFolder = !state.m_Folder.empty();
		const bool canSave = CanSaveDocument(workspace);

		const bool isUnattended = editor::IsUnattendedRun(workspace) && !state.m_IsWrittenUnattended;

		if (isUnattended || !hasFolder || !canSave)
		{
			return;
		}

		const AutosaveDocument openDocument
		{
			.m_Serial = workspace.m_DocumentSerial,
			.m_Revision = workspace.m_Document->Revision(),
			.m_IsModified = workspace.m_Document->IsModified(),
		};

		// Back at its saved state, by undo: there is nothing to recover. A later change writes the file and record again.
		if (!openDocument.m_IsModified)
		{
			RemoveOwnRecoveryRecord(workspace, FindWrittenAutosave(state, openDocument.m_Serial));
			const std::string useless = TakeAutosaveToRemove(state, openDocument.m_Serial, workspace.m_DocumentPath);

			if (!useless.empty())
			{
				RemoveAutosaveFile(workspace, useless);
			}
		}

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
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: no free file name in %s", state.m_Folder.c_str());

			return;
		}

		const editor::MaterialDocument& document = static_cast<const editor::MaterialDocument&>(*workspace.m_Document);

		std::string error;

		// A failed write is tried again after the next interval; its temporary file is not kept.
		if (!WriteDocumentFile
			(
				*workspace.m_Engine.m_Registry,
				document,
				path.c_str(),
				platform::FailedReplaceOp::REMOVE_TEMPORARY,
				&error,
				nullptr
			))
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: %s", error.c_str());

			return;
		}

		RecordAutosave(state, openDocument, path);

		if (!WriteDocumentRecoveryRecord(workspace, path))
		{
			// the next interval writes the same file and its record again
			state.m_HasWritten = false;
		}

		LogToWorkspace(workspace, editor::LogLevel::INFO, "Autosaved to %s", path.c_str());
		CORE_LOG_INFO("autosaved to %s", path.c_str());
	}

	void FindRecoveryOffers(editor::Workspace& workspace)
	{
		AutosaveState& state = workspace.m_Autosave;
		state.m_RecoveryOffers.clear();

		const bool hasFolder = !state.m_Folder.empty();

		const bool isUnattended = editor::IsUnattendedRun(workspace);

		if (isUnattended || !hasFolder || workspace.m_Engine.m_Registry == nullptr)
		{
			return;
		}

		std::vector<std::filesystem::path> entries; // a folder that cannot be listed offers nothing
		platform::ListFolder(platform::MakeFilePath(state.m_Folder), entries);

		for (const std::filesystem::path& entry : entries)
		{
			const std::string recordPath = MakePathText(entry);
			const std::string autosavePath(AutosavePathOfRecord(recordPath));
			editor::RecoveryRecord record;

			if (autosavePath.empty())
			{
				continue;
			}

			const bool isRecordRead = ReadRecoveryRecord(*workspace.m_Engine.m_Registry, recordPath.c_str(), record);

			if (!isRecordRead)
			{
				continue;
			}

			RecoveryFacts facts
			{
				.m_IsOfThisRun =
					record.m_SessionId == state.m_SessionId &&
				record.m_ProcessNumber == editor::CurrentProcessNumber(),
				.m_IsWriterRunning =
				IsOtherProcessRunning(record.m_ProcessNumber, record.m_ProcessStartTime),
			};

			i64 autosaveTime = 0;
			i64 documentTime = 0;
			facts.m_HasAutosaveFile = ReadFileWriteTime(autosavePath, autosaveTime);
			facts.m_HasDocumentFile = !record.m_IsOutlinerScene && // its path is the model, which the edits do not change
				!record.m_DocumentPath.empty() && ReadFileWriteTime(record.m_DocumentPath, documentTime);

			const platform::FileStamp documentStamp
			{
				.m_Hash = record.m_DocumentHash,
				.m_Size = record.m_DocumentSize,
				.m_IsKnown = record.m_IsDocumentKnown,
			};

			facts.m_IsAutosaveInDocument = facts.m_HasDocumentFile &&
				HoldsSameDocument(*workspace.m_Engine.m_Registry, autosavePath, record.m_DocumentPath);

			if (ShouldOfferRecovery(facts))
			{
				state.m_RecoveryOffers.push_back(
				{
					.m_AutosavePath = autosavePath,
					.m_DocumentPath = record.m_DocumentPath,
					.m_IsOutlinerScene = record.m_IsOutlinerScene,
					.m_ScenePath = record.m_ScenePath,
					.m_DocumentStamp = documentStamp,
					.m_AutosaveTime = autosaveTime,
					.m_IsDocumentSavedSince =
						facts.m_HasDocumentFile &&
					platform::HasFileChanged(record.m_DocumentPath.c_str(), documentStamp),
				});
			}
		}

		std::ranges::sort(state.m_RecoveryOffers, std::ranges::greater{}, &RecoveryOffer::m_AutosaveTime);

		for (const RecoveryOffer& offer : state.m_RecoveryOffers)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Unsaved changes of an earlier run: %s%s",
				offer.m_AutosavePath.c_str(),
				offer.m_IsDocumentSavedSince ? " (their file was saved again since)" : ""
			);
		}
	}

	// The autosave file moves to a name of this run before anything is replaced: another editor that was offered the same
	// file cannot recover it too. False when the file is gone or cannot be moved. `takenPath` stays empty when the file is
	// left where it is (links were left out).
	static bool TakeAutosaveFile(
		editor::Workspace& workspace,
		const RecoveryOffer& offer,
		u32 skippedLinkCount,
		std::string& takenPath
	)
	{
		AutosaveState& state = workspace.m_Autosave;

		if (skippedLinkCount != 0)
		{
			return true;
		}

		takenPath = FreeAutosaveFilePath(state.m_Folder, offer.m_DocumentPath, state.m_SessionId, RECOVERED_AUTOSAVE_SERIAL);

		bool isMoved = false;
		const bool hasTakenPath = !takenPath.empty();

		if (hasTakenPath)
		{
			isMoved = editor::MoveAutosaveWithRecord(offer.m_AutosavePath, takenPath);
		}

		if (!isMoved)
		{
			state.m_RecoveryOffers.erase(state.m_RecoveryOffers.begin());
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Recover %s: another editor took the file, or it cannot be moved",
				offer.m_AutosavePath.c_str()
			);

			return false;
		}

		return true;
	}

	// After a clean recovery: the document keeps its path unless the file was changed after the autosave, and the autosave
	// record moves to the file of this run.
	static void AdoptRecoveredAutosave(editor::Workspace& workspace, const RecoveryOffer& offer, const std::string& takenPath)
	{
		AutosaveState& state = workspace.m_Autosave;

		// A file saved since the autosave holds work that a Save of the recovered content would write over. A later time alone
		// does not say so: a copy, an archive or another clock can give an unchanged file one.
		i64 documentTime = 0;
		bool isDocumentNewer = false;
		const bool hasDocumentPath = !offer.m_DocumentPath.empty();

		if (hasDocumentPath)
		{
			const bool isTimeRead = ReadFileWriteTime(offer.m_DocumentPath, documentTime);
			const bool hasLaterTime = isTimeRead && documentTime > offer.m_AutosaveTime;
			const bool isChanged = platform::HasFileChanged(offer.m_DocumentPath.c_str(), offer.m_DocumentStamp);
			isDocumentNewer = hasLaterTime && isChanged;
		}

		if (isDocumentNewer)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Recover: %s changed after this autosave; Save asks for a file name",
				offer.m_DocumentPath.c_str()
			);
		}
		else
		{
			workspace.m_DocumentPath = offer.m_DocumentPath;
			// What the lost run knew of the file, not what it holds now: Save asks before it replaces a change made since.
			workspace.m_DocumentStamp = offer.m_DocumentStamp;
		}

		// The autosave file is this run's now: the next autosave writes it again, and a save removes it.
		const AutosaveDocument recovered
		{
			.m_Serial = workspace.m_DocumentSerial,
			.m_Revision = workspace.m_Document->Revision(),
			.m_IsModified = true,
		};

		RecordAutosave(state, recovered, takenPath);

		// The record names the file Save writes: none when that file has changed.
		if (!WriteDocumentRecoveryRecord(workspace, takenPath))
		{
			state.m_HasWritten = false; // the next interval writes the file and its record again

			// Without a record nothing offers the taken file: it goes back to the name its old record has.
			if (RenameFile(takenPath, offer.m_AutosavePath))
			{
				RemoveRecoveryRecord(workspace, takenPath); // the copy made before the file was taken

				return;
			}
		}

		RemoveRecoveryRecord(workspace, offer.m_AutosavePath); // it names a file that has moved
	}

	bool MoveAutosaveWithRecord(const std::string& autosavePath, const std::string& takenPath)
	{
		const std::filesystem::path record = platform::MakeFilePath(editor::RecoveryRecordPath(autosavePath));
		const std::filesystem::path takenRecord = platform::MakeFilePath(editor::RecoveryRecordPath(takenPath));
		std::error_code copyError; // without the copy the file still moves, and the recovery writes a record
		const bool isCopied = std::filesystem::copy_file(record, takenRecord, copyError);
		const bool isMoved = RenameFile(autosavePath, takenPath);

		if (!isMoved && isCopied)
		{
			std::error_code ignored;
			std::filesystem::remove(takenRecord, ignored);
		}

		return isMoved;
	}

	bool RecoverAutosave(editor::Workspace& workspace)
	{
		AutosaveState& state = workspace.m_Autosave;

		const bool hasOffers = !state.m_RecoveryOffers.empty();

		if (!hasOffers || workspace.m_Engine.m_Registry == nullptr)
		{
			return false;
		}

		const RecoveryOffer offer = state.m_RecoveryOffers.front();

		if (offer.m_IsOutlinerScene)
		{
			return RecoverSceneAutosave(workspace);
		}

		std::string error;
		u32 skippedLinkCount = 0;
		std::unique_ptr<editor::MaterialDocument> document =
			LoadDocumentFile(*workspace.m_Engine.m_Registry, offer.m_AutosavePath.c_str(), &error, &skippedLinkCount);

		if (!document)
		{
			// The record stays: the next start offers it again.
			state.m_RecoveryOffers.erase(state.m_RecoveryOffers.begin());
			LogToWorkspace(workspace, editor::LogLevel::ERR, "Recover %s: %s", offer.m_AutosavePath.c_str(), error.c_str());

			return false;
		}

		std::string takenPath;

		if (!TakeAutosaveFile(workspace, offer, skippedLinkCount, takenPath))
		{
			return false;
		}

		// one document can be open: the records of the others stay for the next start
		std::erase_if
		(
			state.m_RecoveryOffers,
			[](const RecoveryOffer& other) { return !other.m_IsOutlinerScene; }
		);

		document->MarkUnsaved();
		ReplaceDocument(workspace, std::move(document));
		LogToWorkspace(workspace, editor::LogLevel::OK, "Recovered %s", offer.m_AutosavePath.c_str());

		if (skippedLinkCount > 0)
		{
			// The autosave file and its record are left alone: they hold what the graph refused.
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Recover: %u link(s) were left out (type rule); Save asks for a file name",
				static_cast<u32>(skippedLinkCount)
			);

			return true;
		}

		AdoptRecoveredAutosave(workspace, offer, takenPath);

		return true;
	}

	void DiscardRecoveryOffer(editor::Workspace& workspace)
	{
		AutosaveState& state = workspace.m_Autosave;

		if (state.m_RecoveryOffers.empty())
		{
			return;
		}

		const RecoveryOffer offer = state.m_RecoveryOffers.front();
		state.m_RecoveryOffers.erase(state.m_RecoveryOffers.begin());
		RemoveRecoveryRecord(workspace, offer.m_AutosavePath);
		LogToWorkspace
		(
			workspace,
			editor::LogLevel::INFO,
			"Recovery discarded; the autosave file stays: %s",
			offer.m_AutosavePath.c_str()
		);
	}

	void RemoveRecoveryRecords(editor::Workspace& workspace)
	{
		const std::vector<std::string> recorded = std::exchange(workspace.m_Autosave.m_RecordedAutosaves, {});

		for (const std::string& autosavePath : recorded)
		{
			RemoveRecoveryRecord(workspace, autosavePath);
		}
	}

	void WriteRecoveryFilesNow(editor::Workspace& workspace)
	{
		const u32 chosenInterval = workspace.m_AutosaveIntervalSeconds;
		// off is chosen for the timed writes: here the work would be lost without this one
		workspace.m_AutosaveIntervalSeconds = chosenInterval == AUTOSAVE_OFF ? 1u : chosenInterval;
		UpdateAutosave(workspace, static_cast<f32>(workspace.m_AutosaveIntervalSeconds));
		workspace.m_AutosaveIntervalSeconds = chosenInterval;
	}

	void EndDocumentSession(editor::Workspace& workspace)
	{
		if (workspace.m_IsQuitRequested)
		{
			RemoveRecoveryRecords(workspace); // the user was asked about unsaved changes

			return;
		}

		WriteRecoveryFilesNow(workspace);
	}

	bool WriteRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath, RecoveryRecord record)
	{
		const reflect::TypeInfo* recordType = reflect::FindType(*workspace.m_Engine.m_Registry, "editor::RecoveryRecord");

		if (recordType == nullptr)
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave: editor::RecoveryRecord is not registered");

			return false;
		}

		record.m_Version = editor::RECOVERY_RECORD_VERSION;
		record.m_SessionId = workspace.m_Autosave.m_SessionId;
		record.m_ProcessNumber = editor::CurrentProcessNumber();
		record.m_ProcessStartTime = editor::ProcessStartTime(record.m_ProcessNumber);

		std::string text;
		reflect::WriteJSON(text, &record, *recordType, { .m_UsePrettyPrint = true });
		const std::vector<u8> bytes(text.begin(), text.end());
		const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
		const platform::PlatformStatus status =
			platform::WriteFileAtomically(recordPath.c_str(), bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		if (status != platform::PlatformStatus::OK)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Autosave: cannot write %s (%s)",
				recordPath.c_str(),
				platform::GetPlatformStatusName(status)
			);

			return false;
		}

		RememberRecoveryRecord(workspace.m_Autosave, autosavePath);

		return true;
	}

	void RemoveRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath)
	{
		const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
		std::error_code error;
		std::filesystem::remove(platform::MakeFilePath(recordPath), error);

		if (error)
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Recovery record not removed: %s", recordPath.c_str());
		}
	}

	void RemoveAutosaveFile(editor::Workspace& workspace, const std::string& path)
	{
		std::error_code error;
		std::filesystem::remove(platform::MakeFilePath(path), error);

		if (error)
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "Autosave file not removed: %s", path.c_str());
		}
	}

	void RemoveOwnRecoveryRecord(editor::Workspace& workspace, const std::string& autosavePath)
	{
		if (ForgetRecoveryRecord(workspace.m_Autosave, autosavePath))
		{
			RemoveRecoveryRecord(workspace, autosavePath);
		}
	}
} // namespace editor
