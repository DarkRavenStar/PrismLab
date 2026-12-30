// Source/Editor/DocumentFile.cpp

#include "Editor/DocumentFile.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "Core/ErrorText.h"
#include "Core/Hash.h"
#include "Reflect/JSON.h"

namespace
{
	// documents keep the pointer
	const char* const LOADED_DOCUMENT_NAME = "Material: opened document";
	// The range the inspector offers (the META_PROPERTY of NodeSettings::m_Width).
	constexpr f32 MINIMUM_NODE_WIDTH = 160.0f;
	constexpr f32 MAXIMUM_NODE_WIDTH = 480.0f;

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
	f32 ClampStoredNodeWidth(f32 width)
	{
		if (width == 0.0f) // 0 stands for the default card width
		{
			return width;
		}

		return std::isfinite(width)
			? std::clamp(width, MINIMUM_NODE_WIDTH, MAXIMUM_NODE_WIDTH)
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
			file.m_Links.push_back
			(
				{
					.m_FromNode = link.m_FromNode,
					.m_FromOutput = link.m_FromOutput,
					.m_ToNode = link.m_ToNode,
					.m_ToInput = link.m_ToInput,
				}
			);
		}

		for (const material::DescriptionValue& value : description.m_Values)
		{
			file.m_Values.push_back
			(
				{
					.m_Node = value.m_Node,
					.m_Input = value.m_Input,
					.m_Value = { value.m_Value.x, value.m_Value.y, value.m_Value.z, value.m_Value.w },
				}
			);
		}

		for (const ui::FrameRow& frame : document.View().m_Frames)
		{
			file.m_Frames.push_back
			(
				{
					.m_Title = frame.m_Title,
					.m_Position = { frame.m_Position.x, frame.m_Position.y },
					.m_Size = { frame.m_Size.x, frame.m_Size.y },
					.m_NestingDepth = frame.m_NestingDepth,
				}
			);
		}

		return file;
	}

	// Resolves the type of every node into `types`; false with `error` set when one is unknown.
	static bool ResolveNodeTypes
	(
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
				core::SetErrorText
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
	static bool ValidateDocumentLinks
	(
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

			if (link.m_FromNode >= nodeCount ||
				link.m_ToNode >= nodeCount ||
				link.m_FromOutput >= catalogue.m_OutputCount[nodeTypes[link.m_FromNode]] ||
				link.m_ToInput >= catalogue.m_InputCount[nodeTypes[link.m_ToNode]])
			{
				core::SetErrorText(error, "link " + std::to_string(i) + " names a node or socket that does not exist");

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
				core::SetErrorText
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
	static bool ValidateDocumentValues
	(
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
				core::SetErrorText(error, "value " + std::to_string(i) + " names a node or input that does not exist");

				return false;
			}

			const bool isValueFinite = IsStoredValueFinite(value);

			if (!isValueFinite)
			{
				core::SetErrorText(error, "value " + std::to_string(i) + " contains a non-finite component");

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
				core::SetErrorText(error, "node " + std::to_string(i) + " has a position that is not a finite number");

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
				core::SetErrorText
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
			core::SetErrorText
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
			core::SetErrorText(error, "document exceeds the maximum item count of " + limit);

			return false;
		}

		if (file.m_Type != DOCUMENT_TYPE_MATERIAL)
		{
			core::SetErrorText(error, "document type \"" + file.m_Type + "\" is not supported");

			return false;
		}

		if (!IsMaterialSceneAvailable())
		{
			core::SetErrorText(error, "this build has no material node catalogue");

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
			core::SetErrorText(error, "the links form a cycle");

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

	std::unique_ptr<editor::MaterialDocument> BuildDocumentFromFile
	(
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
			description.m_Nodes.push_back
			(
				{
					.m_Type = material::FindNodeType(catalogue, node.m_Type),
					.m_Position = { node.m_Position[0], node.m_Position[1] },
				}
			);
		}

		for (const editor::DocumentLink& link : file.m_Links)
		{
			description.m_Links.push_back
			(
				{
					.m_FromNode = link.m_FromNode,
					.m_FromOutput = link.m_FromOutput,
					.m_ToNode = link.m_ToNode,
					.m_ToInput = link.m_ToInput,
				}
			);
		}

		for (const DocumentValue& value : file.m_Values)
		{
			description.m_Values.push_back
			(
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
				}
			);
		}

		std::unique_ptr<editor::MaterialDocument> document =
			MakeMaterialDocument(description, name != nullptr ? name : LOADED_DOCUMENT_NAME, skippedLinkCount);

		if (!document)
		{
			core::SetErrorText(error, "the document could not be created");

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

	bool ReadDocumentText
	(
		const reflect::Registry& registry,
		std::string_view text,
		editor::DocumentFile& file,
		std::string* error
	)
	{
		const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::DocumentFile");

		if (fileType == nullptr)
		{
			core::SetErrorText(error, "editor::DocumentFile is not registered");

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
			core::SetErrorText(error, result.m_Message + " at offset " + std::to_string(result.m_Offset));

			return false;
		}

		const bool hasType = !parsed.m_Type.empty();

		if (parsed.m_Version == 0 || !hasType)
		{
			core::SetErrorText(error, "not a document: m_Version or m_Type is missing");

			return false;
		}

		file = std::move(parsed);

		return true;
	}

	u64 HashDocumentState(const reflect::Registry& registry, const editor::DocumentFile& file)
	{
		const std::string text = editor::WriteDocumentText(registry, file);

		return core::HashBytes64(text.data(), text.size());
	}
} // namespace editor
