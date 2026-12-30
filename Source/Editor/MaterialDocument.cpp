// Source/Editor/MaterialDocument.cpp
// MaterialDocument: material catalogue as node types, recompile on every edit, diagnostics and thumbnails.

#include "Editor/MaterialDocument.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>

#include "Core/Hash.h"
#include "Editor/DocumentFile.h"
#include "Jobs/JobSystem.h"
#include "Material/HLSLBackend.h"
#include "Material/MaterialX.h"
#include "Profile/Profile.h"
#include "Reflect/Registry.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace
{
	// One count for all documents: the renderer keeps its pipeline while MaterialResult::m_Version stays the same, so
	// the first result of a newly opened document must not repeat a number of the document before it.
	std::atomic<u64> lastMaterialVersion{ 0 };

	struct MaterialNodeLibrary
	{
		material::NodeCatalog m_Catalogue;
		std::vector<editor::NodeType> m_NodeTypes;
		graph::TypeRules m_TypeRules;
		bool m_IsValid = false;
	};

	ui::SocketType ToUISocketType(material::SocketType type)
	{
		switch (type)
		{
			case material::SocketType::FLOAT: return ui::SocketType::FLOAT;
			case material::SocketType::VEC2:
			case material::SocketType::VEC3: return ui::SocketType::VECTOR;
			case material::SocketType::COLOR: return ui::SocketType::COLOR;
			case material::SocketType::SURFACE: return ui::SocketType::SHADER;
			case material::SocketType::COUNT:
			default: return ui::SocketType::UNKNOWN;
		}
	}

	ui::NodeCategory ToUICategory(const std::string& name)
	{
		if (name == "Input")
		{
			return ui::NodeCategory::INPUT;
		}

		if (name == "Vector")
		{
			return ui::NodeCategory::VECTOR;
		}

		if (name == "Color")
		{
			return ui::NodeCategory::COLOR;
		}

		if (name == "Texture")
		{
			return ui::NodeCategory::TEXTURE;
		}

		if (name == "Shader")
		{
			return ui::NodeCategory::SHADER;
		}

		if (name == "Output")
		{
			return ui::NodeCategory::OUTPUT;
		}

		return ui::NodeCategory::UTILITY; // Math
	}

	// The numbers a socket of this type holds one by one: the components of a vector, 1 for every other type.
	u32 ComponentCountOfType(material::SocketType type)
	{
		if (type == material::SocketType::VEC2)
		{
			return 2;
		}

		return type == material::SocketType::VEC3 ? 3u : 1u;
	}

	editor::SocketDeclaration MakeSocketDeclaration(const material::NodeCatalog& catalog, u32 socket, bool input)
	{
		const material::SocketTable& sockets = catalog.m_Sockets;
		editor::SocketDeclaration declaration;
		declaration.m_Name = sockets.m_Name[socket].c_str();
		declaration.m_Type = ToUISocketType(sockets.m_Type[socket]);
		declaration.m_TypeId = static_cast<u8>(sockets.m_Type[socket]);
		declaration.m_Shape = ui::SocketShape::CIRCLE;
		declaration.m_HasValue = input &&
			sockets.m_DefaultType[socket] == material::DefaultType::VALUE &&
			sockets.m_Type[socket] != material::SocketType::SURFACE;
		declaration.m_Value = sockets.m_Default[socket].x;
		declaration.m_Color =
		{
			.r = sockets.m_Default[socket].x,
			.g = sockets.m_Default[socket].y,
			.b = sockets.m_Default[socket].z,
			.a = 1.0f,
		};

		declaration.m_Vector = { sockets.m_Default[socket].x, sockets.m_Default[socket].y, sockets.m_Default[socket].z };

		declaration.m_ComponentCount = static_cast<u8>(ComponentCountOfType(sockets.m_Type[socket]));

		return declaration;
	}

	// The first free slot of the open-addressing table that the hash `primary` probes to; the table is never full.
	std::size_t FindFreeTableSlot(const std::vector<u32>& table, u64 primary)
	{
		const std::size_t mask = table.size() - 1;
		std::size_t slot = static_cast<std::size_t>(primary) & mask;

		while (table[slot] != ui::INVALID_INDEX)
		{
			slot = (slot + 1) & mask;
		}

		return slot;
	}

	// Appends the output and input sockets that the catalogue gives node type `nodeTypeIndex`.
	void AddNodeTypeSockets(const material::NodeCatalog& catalog, u32 nodeTypeIndex, editor::NodeType& nodeType)
	{
		for (u32 i = 0; i < catalog.m_OutputCount[nodeTypeIndex]; ++i)
		{
			editor::SocketDeclaration declaration =
				MakeSocketDeclaration(catalog, catalog.m_OutputBegin[nodeTypeIndex] + i, false);

			if (catalog.m_Sockets.m_Op[catalog.m_OutputBegin[nodeTypeIndex] + i] == material::Op::ATTRIBUTE)
			{
				declaration.m_Shape = ui::SocketShape::DIAMOND; // varies per pixel
			}

			nodeType.m_Outputs.push_back(declaration);
		}

		for (u32 i = 0; i < catalog.m_InputCount[nodeTypeIndex]; ++i)
		{
			nodeType.m_Inputs.push_back(MakeSocketDeclaration(catalog, catalog.m_InputBegin[nodeTypeIndex] + i, true));
		}
	}

	MaterialNodeLibrary BuildMaterialNodeLibrary()
	{
		MaterialNodeLibrary kit;
		reflect::Registry registry = reflect::MakeRegistry();

		material::RegisterNodeRecords(registry);
		std::string errors;

		if (!material::BuildNodeCatalog(registry, kit.m_Catalogue, &errors))
		{
			return kit;
		}

		const material::NodeCatalog& catalog = kit.m_Catalogue;

		for (u32 nodeTypeIndex = 0; nodeTypeIndex < catalog.Count(); ++nodeTypeIndex)
		{
			editor::NodeType nodeType;
			nodeType.m_Name = catalog.m_Name[nodeTypeIndex].c_str();
			nodeType.m_Category = ToUICategory(catalog.m_Category[nodeTypeIndex]);
			nodeType.m_Description = catalog.m_Description[nodeTypeIndex].c_str();

			AddNodeTypeSockets(catalog, nodeTypeIndex, nodeType);

			const bool hasOutputs = !nodeType.m_Outputs.empty();
			const bool isSurface = hasOutputs && nodeType.m_Outputs[0].m_Type == ui::SocketType::SHADER;
			nodeType.m_Flags = ui::NODE_SHOW_PREVIEW;

			if (isSurface)
			{
				nodeType.m_Flags = ui::NODE_SHOW_PREVIEW | ui::NODE_PREVIEW_SPHERE;
			}
			else if (nodeType.m_Category == ui::NodeCategory::OUTPUT)
			{
				nodeType.m_Flags = 0u;
			}

			nodeType.m_PreviewColor =
			{
				.r = 0.439f,
				.g = 0.439f,
				.b = 0.471f,
				.a = 1.0f,
			};

			kit.m_NodeTypes.push_back(std::move(nodeType));
		}

		kit.m_TypeRules = material::MakeTypeRules();
		kit.m_IsValid = catalog.Count() > 0;

		return kit;
	}

	const MaterialNodeLibrary& GetMaterialNodeLibrary()
	{
		// lives for the process: documents point into it
		static const MaterialNodeLibrary kit = BuildMaterialNodeLibrary();

		return kit;
	}

	u64 HashCombine64(u64 hash, u64 value)
	{
		hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);

		return hash * 0x100000001b3ull;
	}

	// A second, different mixing step for the check half of a thumbnail key: a rotate and two odd multipliers (the constants of
	// the MurmurHash3 64-bit finaliser), where HashCombine64 adds and shifts. A pair of values that collides under one step
	// does not also collide under the other.
	constexpr i32 CHECK_HASH_ROTATE_BITS = 23;
	constexpr u32 CHECK_HASH_SHIFT_BITS = 32;
	constexpr u64 CHECK_HASH_MULTIPLIER_A = 0xff51afd7ed558ccdull;
	constexpr u64 CHECK_HASH_MULTIPLIER_B = 0xc4ceb9fe1a85ec53ull;
	// seed of the check hash of a constant or parameter value, apart from the seed (0) of the primary one
	constexpr u64 CHECK_VALUE_SEED = 0x2545f4914f6cdd1dull;

	u64 HashCombineCheck64(u64 hash, u64 value)
	{
		hash = std::rotl(hash, CHECK_HASH_ROTATE_BITS) ^ (value * CHECK_HASH_MULTIPLIER_A);
		hash *= CHECK_HASH_MULTIPLIER_B;

		return hash ^ (hash >> CHECK_HASH_SHIFT_BITS);
	}

	// The check hash of one constant or parameter value (the primary one is editor::HashPreviewValue).
	u64 HashPreviewValueCheck(const material::Vec4& value)
	{
		static_assert(sizeof(material::Vec4) == 4 * sizeof(f32), "padding bytes would enter the hash");

		return core::HashBytes64(&value, sizeof(value), CHECK_VALUE_SEED);
	}

	// Adds one step to both halves of a key; `primaryValue` and `checkValue` are the same number except for the values of
	// constants and parameters, which each half hashes its own way.
	editor::MaterialDocument::ThumbnailKey CombineKey
	(
		const editor::MaterialDocument::ThumbnailKey& key,
		u64 primaryValue,
		u64 checkValue
	)
	{
		return
		{
			.m_Primary = HashCombine64(key.m_Primary, primaryValue),
			.m_Check = HashCombineCheck64(key.m_Check, checkValue),
		};
	}

	// Encodes linear 0..1 to display values (gamma 2.2), packed in ImGui's colour layout.
	u32 EncodeDisplayColor(f32 r, f32 g, f32 b)
	{
		return ui::PackDisplayColor
		(
			{
				.r = r,
				.g = g,
				.b = b,
				.a = 1.0f,
			}
		);
	}

	// Display colour of one thumbnail sample: scalars show as grey, 2-vectors as red/green, everything else as RGB.
	u32 EncodeThumbnailPixel(material::ValueType type, const material::Vec4& color)
	{
		switch (type)
		{
			case material::ValueType::F1: return EncodeDisplayColor(color.x, color.x, color.x);
			case material::ValueType::F2: return EncodeDisplayColor(color.x, color.y, 0.0f);
			default: return EncodeDisplayColor(color.x, color.y, color.z);
		}
	}

	// The socket block of a node: where its outputs start and how many there are (its inputs follow them).
	struct NodeSocketRange
	{
		u32 m_FirstSocket = 0;
		u32 m_OutputCount = 0;
	};

	// Copies of the socket rows of the nodes `viewNodes`: the view spans are valid only until the next change of the document,
	// and Connect and the value setters are changes.
	std::vector<NodeSocketRange> CopySocketRanges(const ui::GraphView& view, const std::vector<u32>& viewNodes)
	{
		std::vector<NodeSocketRange> ranges;

		for (const u32 viewIndex : viewNodes)
		{
			const ui::NodeRow& row = view.m_Nodes[viewIndex];

			ranges.push_back({ .m_FirstSocket = row.m_FirstSocket, .m_OutputCount = row.m_OutputCount });
		}

		return ranges;
	}
} // namespace

namespace editor
{
	u64 HashPreviewValue(const material::Vec4& value)
	{
		static_assert(sizeof(material::Vec4) == 4 * sizeof(f32), "padding bytes would enter the hash");

		return core::HashBytes64(&value, sizeof(value));
	}

	bool IsMaterialSceneAvailable()
	{
		return GetMaterialNodeLibrary().m_IsValid;
	}

	MaterialDocument::MaterialDocument(const char* name, const std::vector<NodeType>* nodeTypes, const graph::TypeRules* rules)
		: GraphDocument(name, nodeTypes, rules) {}

	const char* MaterialDocument::TypeName() const
	{
		return DOCUMENT_TYPE_MATERIAL;
	}

	u32 MaterialDocument::AddSceneNode(const char* nodeTypeName, ui::Vec2 pos)
	{
		const material::NodeCatalog& catalog = GetMaterialNodeLibrary().m_Catalogue;

		return AddNode(material::FindNodeType(catalog, nodeTypeName), pos);
	}

	u32 MaterialDocument::FindInput(u32 node, const char* input) const
	{
		const ui::GraphView view = View();
		const ui::NodeRow& row = view.m_Nodes[node];

		for (u32 s = 0; s < row.m_InputCount; ++s)
		{
			const u32 socket = row.m_FirstSocket + row.m_OutputCount + s;

			if (std::strcmp(view.m_Sockets[socket].m_Name, input) == 0)
			{
				return socket;
			}
		}

		return ui::INVALID_INDEX;
	}

	bool MaterialDocument::ConnectByName(u32 fromNode, const char* output, u32 toNode, const char* input)
	{
		const ui::GraphView view = View();
		const ui::NodeRow& row = view.m_Nodes[fromNode];

		for (u32 s = 0; s < row.m_OutputCount; ++s)
		{
			if (std::strcmp(view.m_Sockets[row.m_FirstSocket + s].m_Name, output) != 0)
			{
				continue;
			}

			const u32 inputs = FindInput(toNode, input);
			bool isConnected = false;

			if (inputs != ui::INVALID_INDEX)
			{
				isConnected = Connect(row.m_FirstSocket + s, inputs);
			}

			// a demo scene link that is refused counts like a refused link of a loaded document
			m_LoadIssueCount += isConnected ? 0u : 1u;

			return isConnected;
		}

		++m_LoadIssueCount;

		return false;
	}

	void MaterialDocument::SetInputValue(u32 node, const char* input, f32 value)
	{
		const u32 socket = FindInput(node, input);

		if (socket != ui::INVALID_INDEX)
		{
			SetSocketValue(socket, value);
		}
	}

	void MaterialDocument::SetInputColor(u32 node, const char* input, const ui::ColorRGBA& color)
	{
		const u32 socket = FindInput(node, input);

		if (socket != ui::INVALID_INDEX)
		{
			SetSocketColor(socket, color);
		}
	}

	void MaterialDocument::ResetHistory()
	{
		ResetDocumentHistory(m_Tables);
		BumpRevision(m_Tables);
	}

	const char* MaterialDocument::NodeDiagnostic(u32 node) const
	{
		const graph::NodeHandle handle = NodeAt(m_Tables, node);

		const std::size_t diagnosticSlotCount = m_NodeDiagnostics.size();

		if (handle.m_Generation == 0 || handle.m_Index >= diagnosticSlotCount)
		{
			return nullptr;
		}

		const bool hasDiagnostic = !m_NodeDiagnostics[handle.m_Index].empty();

		if (!hasDiagnostic)
		{
			return nullptr;
		}

		return m_NodeDiagnostics[handle.m_Index].c_str();
	}

	void MaterialDocument::DecorateViewNode(u32, graph::NodeHandle node, ui::NodeRow& row) const
	{
		const std::size_t diagnosticSlotCount = m_NodeDiagnostics.size();
		const std::size_t surfaceColorCount = m_NodeSurfaceColors.size();
		const std::size_t thumbnailSlotCount = m_NodeThumbnails.size();
		bool hasDiagnostic = false;

		if (node.m_Index < diagnosticSlotCount)
		{
			hasDiagnostic = !m_NodeDiagnostics[node.m_Index].empty();
		}

		if (hasDiagnostic)
		{
			row.m_Flags |= ui::NODE_ERROR;
		}

		if (node.m_Index < surfaceColorCount && m_NodeSurfaceColors[node.m_Index] != 0)
		{
			row.m_Flags |= ui::NODE_PREVIEW_SPHERE;
			row.m_PreviewColor = ui::UnpackColor(m_NodeSurfaceColors[node.m_Index]);
		}
		else if (node.m_Index < thumbnailSlotCount &&
			m_NodeThumbnails[node.m_Index] != ui::INVALID_INDEX)
		{
			row.m_Flags &= ~ui::NODE_PREVIEW_SPHERE;
			row.m_PreviewPixels = m_Thumbnails.m_Pixels[m_NodeThumbnails[node.m_Index]].data();
			row.m_PreviewResolution = THUMBNAIL_SIZE;
		}
	}

	void MaterialDocument::ThumbnailCache::Clear()
	{
		m_Keys.clear();
		m_Pixels.clear();
		std::fill(m_Table.begin(), m_Table.end(), ui::INVALID_INDEX);
	}

	u32 MaterialDocument::ThumbnailCache::Find(const ThumbnailKey& key) const
	{
		if (m_Table.empty())
		{
			return ui::INVALID_INDEX;
		}

		const std::size_t mask = m_Table.size() - 1;

		// The table slot comes from the primary hash only. An entry with the same primary hash and another check hash is a
		// different expression: the probe goes on past it.
		for (std::size_t slot = static_cast<std::size_t>(key.m_Primary) & mask;; slot = (slot + 1) & mask)
		{
			const u32 index = m_Table[slot];

			if (index == ui::INVALID_INDEX || m_Keys[index] == key)
			{
				return index;
			}
		}
	}

	u32 MaterialDocument::ThumbnailCache::Insert(const ThumbnailKey& key)
	{
		if (const u32 found = Find(key); found != ui::INVALID_INDEX)
		{
			return found;
		}

		// Keep the table at most half full so a probe ends quickly.
		if (m_Table.size() < (m_Keys.size() + 1) * 2)
		{
			m_Table.assign(std::max<std::size_t>(64, m_Table.size() * 2), ui::INVALID_INDEX);

			for (u32 index = 0; index < m_Keys.size(); ++index)
			{
				m_Table[FindFreeTableSlot(m_Table, m_Keys[index].m_Primary)] = index;
			}
		}

		const std::size_t slot = FindFreeTableSlot(m_Table, key.m_Primary);

		const u32 index = static_cast<u32>(m_Keys.size());
		m_Table[slot] = index;
		m_Keys.push_back(key);
		m_Pixels.emplace_back();

		return index;
	}

	// Content hash per instruction: the op, its immediate (constants and parameter values by value) and the hashes of its operands.
	// Every step goes into both halves of the key (see MaterialDocument::ThumbnailKey).
	void ComputeInstructionKeys(const material::IR& ir, std::vector<MaterialDocument::ThumbnailKey>& hashes)
	{
		hashes.resize(ir.Count());

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			MaterialDocument::ThumbnailKey key =
			{
				.m_Primary = core::FNV1A_64_OFFSET_BASIS,
				.m_Check = CHECK_VALUE_SEED,
			};

			const u64 op = static_cast<u64>(ir.m_Op[i]);
			const u64 type = static_cast<u64>(ir.m_Type[i]);
			key = CombineKey(key, op, op);
			key = CombineKey(key, type, type);

			if (ir.m_Op[i] == material::Op::CONSTANT)
			{
				const material::Vec4& value = ir.m_Constants[ir.m_Immediate[i]];
				key = CombineKey(key, HashPreviewValue(value), HashPreviewValueCheck(value));
			}
			else if (ir.m_Op[i] == material::Op::PARAMETER)
			{
				const material::Vec4& value = ir.m_Parameters[ir.m_Immediate[i]];
				key = CombineKey(key, HashPreviewValue(value), HashPreviewValueCheck(value));
			}
			else
			{
				const u64 immediate = ir.m_Immediate[i];
				key = CombineKey(key, immediate, immediate);
			}

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				const MaterialDocument::ThumbnailKey& argument = hashes[ir.m_Arguments[ir.m_ArgumentBegin[i] + a]];
				key = CombineKey(key, argument.m_Primary, argument.m_Check);
			}

			hashes[i] = key;
		}
	}

	// The instruction that holds each node's result: the last one of its first output (slot 0), which a node such as
	// ImageTexture reaches through helper instructions; else its last instruction.
	static void FindResultInstructions
	(
		const material::IR& ir,
		u32 slotCount,
		std::vector<u32>& resultInstruction,
		std::vector<u8>& preferred
	)
	{
		resultInstruction.assign(slotCount, material::INVALID_VALUE);
		preferred.assign(slotCount, 0);

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			const material::SourceRef& source = ir.m_Source[i];

			if (source.m_Node.m_Generation == 0 || source.m_Node.m_Index >= slotCount)
			{
				continue;
			}

			const bool isFirstOutput = source.m_IsOutput == 1 && source.m_Slot == 0;

			if (preferred[source.m_Node.m_Index] && !isFirstOutput)
			{
				continue;
			}

			resultInstruction[source.m_Node.m_Index] = i;
			preferred[source.m_Node.m_Index] = isFirstOutput ? 1 : 0;
		}
	}

	void MaterialDocument::FindMissingThumbnailNodes(const material::IR& ir, u32 slotCount)
	{
		const std::vector<ThumbnailKey>& hashes = m_InstructionHashes;
		const std::vector<u32>& resultInstruction = m_ResultInstruction;
		std::vector<u32>& missingNodes = m_MissingNodes;

		if (m_Thumbnails.m_Keys.size() > THUMBNAIL_CACHE_LIMIT)
		{
			m_Thumbnails.Clear();
		}

		m_NodeThumbnails.assign(slotCount, ui::INVALID_INDEX);
		m_NodeSurfaceColors.assign(slotCount, 0);
		missingNodes.clear();

		for (u32 nodeSlot = 0; nodeSlot < slotCount; ++nodeSlot)
		{
			if (resultInstruction[nodeSlot] == material::INVALID_VALUE ||
				ir.m_Type[resultInstruction[nodeSlot]] == material::ValueType::NONE)
			{
				continue;
			}

			if (ir.m_Type[resultInstruction[nodeSlot]] == material::ValueType::SURFACE)
			{
				continue; // sphere, below
			}

			const ThumbnailKey& key = hashes[resultInstruction[nodeSlot]];

			if (m_Thumbnails.Find(key) == ui::INVALID_INDEX)
			{
				missingNodes.push_back(nodeSlot);
				m_Thumbnails.Insert(key);
			}
		}

		m_LastEvaluationCount = static_cast<u32>(missingNodes.size());
	}

	void MaterialDocument::RenderMissingThumbnails(const material::IR& ir)
	{
		const std::vector<ThumbnailKey>& hashes = m_InstructionHashes;
		const std::vector<u32>& resultInstruction = m_ResultInstruction;
		const std::vector<u32>& missingNodes = m_MissingNodes;
		// One interpreter pass over the thumbnail grid for every node whose thumbnail is missing (rows on the job system).
		std::vector<u32>& valueIds = m_MissingValues;
		valueIds.clear();

		for (u32 nodeSlot : missingNodes)
		{
			valueIds.push_back(resultInstruction[nodeSlot]);
		}

		std::vector<material::Vec4>& colors = m_ThumbnailColors;
		const bool hasMissingNodes = !missingNodes.empty();

		if (!hasMissingNodes)
		{
			return;
		}

		material::InterpretImage(m_Context, ir, {}, THUMBNAIL_SIZE, THUMBNAIL_SIZE, valueIds, colors, m_ImageScratch);

		for (size_t k = 0; k < missingNodes.size(); ++k)
		{
			const material::ValueType type = ir.m_Type[valueIds[k]];
			Thumbnail& thumbnail = m_Thumbnails.m_Pixels[m_Thumbnails.Find(hashes[valueIds[k]])];

			for (u32 pixelIndex = 0; pixelIndex < THUMBNAIL_SIZE * THUMBNAIL_SIZE; ++pixelIndex)
			{
				const material::Vec4& color = colors[pixelIndex * missingNodes.size() + k];
				thumbnail[pixelIndex] = EncodeThumbnailPixel(type, color);
			}
		}
	}

	void MaterialDocument::AssignNodeThumbnails(const material::IR& ir, u32 slotCount)
	{
		const std::vector<ThumbnailKey>& hashes = m_InstructionHashes;
		const std::vector<u32>& resultInstruction = m_ResultInstruction;
		// Every value at the centre of the grid: a surface node shows its own base colour there.
		std::vector<material::Vec4>& centerValues = m_CenterValues;
		material::Interpret
		(
			ir,
			material::ImagePixelInputs(THUMBNAIL_SIZE / 2, THUMBNAIL_SIZE / 2, THUMBNAIL_SIZE, THUMBNAIL_SIZE),
			{},
			centerValues,
			nullptr
		);

		for (u32 nodeSlot = 0; nodeSlot < slotCount; ++nodeSlot)
		{
			if (resultInstruction[nodeSlot] == material::INVALID_VALUE)
			{
				continue;
			}

			if (ir.m_Type[resultInstruction[nodeSlot]] == material::ValueType::SURFACE)
			{
				const u32 argument =
					ir.m_ArgumentBegin[resultInstruction[nodeSlot]] +
					static_cast<u32>(material::SurfaceField::BASE_COLOR);

				const material::Vec4& baseColor = centerValues[ir.m_Arguments[argument]];
				m_NodeSurfaceColors[nodeSlot] = EncodeDisplayColor(baseColor.x, baseColor.y, baseColor.z);
			}
			else if (ir.m_Type[resultInstruction[nodeSlot]] != material::ValueType::NONE)
			{
				m_NodeThumbnails[nodeSlot] = m_Thumbnails.Find(hashes[resultInstruction[nodeSlot]]);
			}
		}
	}

	void MaterialDocument::BuildThumbnails(const material::IR& ir)
	{
		ComputeInstructionKeys(ir, m_InstructionHashes);
		const u32 slotCount = m_Tables.m_Graph.m_Nodes.m_Pool.m_Slots.m_Capacity;
		FindResultInstructions(ir, slotCount, m_ResultInstruction, m_IsResultPreferred);

		// A bypassed node that passes a value through computes nothing of its own: what carries its name is the values of
		// its inputs, so it has no thumbnail.
		for (u32 slot = 0; slot < slotCount && slot < m_IsBypassed.size(); ++slot)
		{
			if (m_IsBypassed[slot] != 0 && m_IsResultPreferred[slot] == 0)
			{
				m_ResultInstruction[slot] = material::INVALID_VALUE;
			}
			else if (m_ResultInstruction[slot] == material::INVALID_VALUE)
			{
				// a Value or RGB node fed by a link has no instruction of its own: it shows what the link brings
				m_ResultInstruction[slot] = m_FirstOutputValues[slot];
			}
		}

		FindMissingThumbnailNodes(ir, slotCount);
		RenderMissingThumbnails(ir);
		AssignNodeThumbnails(ir, slotCount);
	}

	// Values typed into unlinked inputs, by graph socket slot.
	material::SocketDefaults MaterialDocument::BuildDefaults() const
	{
		material::SocketDefaults defaults;
		std::vector<graph::NodeHandle> nodes;
		FillDefaults(defaults, nodes);

		return defaults;
	}

	// The default a value socket of type `type` starts from: its row's value in every lane, a colour's channels, or a vector's.
	static material::Vec4 MakeDefaultValue(material::SocketType type, const ui::SocketRow& row)
	{
		if (type == material::SocketType::COLOR)
		{
			return
			{
				.x = row.m_Color.r,
				.y = row.m_Color.g,
				.z = row.m_Color.b,
				.w = 1.0f,
			};
		}

		if (ComponentCountOfType(type) > 1)
		{
			return
			{
				.x = row.m_Vector[0],
				.y = row.m_Vector[1],
				.z = row.m_Vector[2],
				.w = 0.0f,
			};
		}

		return
		{
			.x = row.m_Value,
			.y = row.m_Value,
			.z = row.m_Value,
			.w = row.m_Value,
		};
	}

	// Records the default of every value socket of node `handle`, whose type is catalogue entry `typeIndex`.
	static void AddNodeDefaults
	(
		const DocumentTables& tables,
		const material::NodeCatalog& catalog,
		graph::NodeHandle handle,
		u32 typeIndex,
		material::SocketDefaults& defaults
	)
	{
		for (u32 i = 0; i < catalog.m_InputCount[typeIndex]; ++i)
		{
			const u32 catalogSocket = catalog.m_InputBegin[typeIndex] + i;

			if (catalog.m_Sockets.m_DefaultType[catalogSocket] != material::DefaultType::VALUE)
			{
				continue;
			}

			const graph::SocketHandle socket = graph::FindSocket(tables.m_Graph, handle, graph::Direction::INPUT, i);

			const ui::SocketRow& row = tables.m_Sidecar.m_Sockets[socket.m_Index];
			const material::SocketType type = catalog.m_Sockets.m_Type[catalogSocket];
			const material::Vec4 defaultValue = MakeDefaultValue(type, row);

			material::SetDefault(defaults, socket, defaultValue);
		}
	}

	void MaterialDocument::FillDefaults(material::SocketDefaults& defaults, std::vector<graph::NodeHandle>& nodes) const
	{
		const material::NodeCatalog& catalog = GetMaterialNodeLibrary().m_Catalogue;
		defaults.m_Value.clear();
		defaults.m_IsSet.clear();
		graph::ListNodes(m_Tables.m_Graph, nodes);
		const u32 catalogTypeCount = catalog.Count();

		for (graph::NodeHandle handle : nodes)
		{
			graph::NodeRecord record;
			const graph::Error findError = graph::FindNodeRecord(m_Tables.m_Graph, handle, &record);

			if (findError != graph::Error::NONE || record.m_Type >= catalogTypeCount)
			{
				continue;
			}

			AddNodeDefaults(m_Tables, catalog, handle, record.m_Type, defaults);
		}
	}

	// Appends the text of each diagnostic to the slot of its node; every slot written first lands in `writtenSlots`.
	static void RecordDiagnostics
	(
		std::vector<std::string>& nodeDiagnostics,
		const std::vector<material::Diagnostic>& diagnostics,
		std::vector<u32>& writtenSlots
	)
	{
		const std::size_t slotCount = nodeDiagnostics.size();

		for (const material::Diagnostic& declaration : diagnostics)
		{
			const bool isSlotKnown = declaration.m_Node.m_Generation != 0 && declaration.m_Node.m_Index < slotCount;

			if (!isSlotKnown)
			{
				continue;
			}

			std::string& text = nodeDiagnostics[declaration.m_Node.m_Index];

			if (text.empty())
			{
				writtenSlots.push_back(declaration.m_Node.m_Index);
			}
			else
			{
				text += '\n';
			}

			text += material::DiagnosticCodeName(declaration.m_Code);
			text += ": ";
			text += declaration.m_Message;
		}
	}

	// The material's look at the centre of the surface, for the preview before the renderer has a picture.
	static void SummarizeSurface(const material::IR& ir, std::vector<material::Vec4>& values, MaterialResult& result)
	{
		material::MaterialInputs inputs;
		inputs.m_Uv =
		{
			.x = 0.5f,
			.y = 0.5f,
			.z = 0.0f,
			.w = 0.0f,
		};

		inputs.m_Normal =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		inputs.m_ViewDirection =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		material::MaterialSurface surface;
		material::Interpret(ir, inputs, {}, values, &surface);
		result.m_BaseColor[0] = surface.m_BaseColor.x;
		result.m_BaseColor[1] = surface.m_BaseColor.y;
		result.m_BaseColor[2] = surface.m_BaseColor.z;
		result.m_Metalness = surface.m_BaseMetalness;
		result.m_Roughness = surface.m_SpecularRoughness;
		result.m_Emission[0] = surface.m_EmissionColor.x;
		result.m_Emission[1] = surface.m_EmissionColor.y;
		result.m_Emission[2] = surface.m_EmissionColor.z;
	}

	// A graph with more values than the renderer's parameter block holds has them written into the shader text, so
	// there every value edit recompiles it. Lowers m_IR again; the diagnostics repeat the recorded ones.
	bool MaterialDocument::BakeValuesThatDoNotFit(core::Allocator allocator)
	{
		if (material::ParameterRowCount(m_PlacesScratch) <= material::MAX_PARAMETER_ROWS)
		{
			return true;
		}

		m_Diagnostics.clear();
		material::Lower
		(
			m_Tables.m_Graph,
			GetMaterialNodeLibrary().m_Catalogue,
			m_Defaults,
			{ .m_BakeDefaults = true, .m_IsBypassed = m_IsBypassed },
			m_IR,
			m_Diagnostics,
			allocator
		);

		material::Optimize(m_IR, m_OptimizeSpare, allocator);
		material::PlaceParameters(m_IR, m_PlacesScratch);

		// folded values are written into the shader text, where an overflow is not a number any compiler reads
		std::vector<material::Diagnostic> overflows;
		const bool isFinite = material::CheckFiniteConstants(m_IR, overflows);
		RecordDiagnostics(m_NodeDiagnostics, overflows, m_DiagnosticSlots);
		m_Diagnostics.insert(m_Diagnostics.end(), overflows.begin(), overflows.end());

		return isFinite;
	}

	// Writes the shader text, its parameters and the surface summary of the optimised `ir` into the result.
	void MaterialDocument::EmitShaderText(const material::IR& ir)
	{
		const material::HLSLOptions options;
		material::EmitHLSL(ir, options, m_PlacesScratch, m_HlslScratch);
		// value edits change m_Parameters only: the renderer keeps its pipeline, unless the opacity starts or stops being 1
		const bool hasTextChanged = m_HlslScratch != m_Result.m_Hlsl;
		const render::AlphaMode alphaMode =
			material::IsSurfaceOpaque(ir) ? render::AlphaMode::OPAQUE_SURFACE : render::AlphaMode::BLEND;
		const bool hasAlphaModeChanged = alphaMode != m_Result.m_AlphaMode;
		m_Result.m_AlphaMode = alphaMode;
		m_Result.m_ParameterPlaces.swap(m_PlacesScratch);
		m_Result.m_Parameters.clear();

		for (const material::Vec4& p : ir.m_Parameters)
		{
			m_Result.m_Parameters.insert(m_Result.m_Parameters.end(), { p.x, p.y, p.z, p.w });
		}

		m_Result.m_InstructionCount = ir.Count();
		SummarizeSurface(ir, m_CenterValues, m_Result);

		if (hasTextChanged)
		{
			// the old text stays in the scratch string, whose memory the next recompile reuses
			m_Result.m_Hlsl.swap(m_HlslScratch);
		}

		if (hasTextChanged || hasAlphaModeChanged)
		{
			m_Result.m_Version = ++lastMaterialVersion;
		}
	}

	// False when lowering stopped inside a node, or made something the interpreter must not run.
	static bool HasCompleteInstructions(const std::vector<material::Diagnostic>& diagnostics)
	{
		return std::ranges::none_of
		(
			diagnostics,
			[](const material::Diagnostic& diagnostic)
			{
				return diagnostic.m_Code == material::DiagnosticCode::INVALID_IR ||
					diagnostic.m_Code == material::DiagnosticCode::OUT_OF_MEMORY;
			}
		);
	}

	void MaterialDocument::Update()
	{
		if (m_CompiledRevision == Revision())
		{
			return;
		}

		m_CompiledRevision = Revision();
		PROFILE_ZONE("material.update");
		const u64 start = profile::CurrentTimeMicroseconds();
		const material::NodeCatalog& catalog = GetMaterialNodeLibrary().m_Catalogue;

		FillDefaults(m_Defaults, m_DefaultsNodes);
		const material::SocketDefaults& defaults = m_Defaults;

		// The lowering tables live in the calling thread's scratch arena and are released when this function returns. The slot
		// comes from the job system (the caller is not always the main thread); without one the scope takes the heap.
		static const core::MemoryContext HEAP_ONLY{ .m_Persistent = core::HeapAllocator() };
		const u32 scratchSlot =
			m_Context.m_Jobs != nullptr
				? jobs::CurrentScratchSlot(*m_Context.m_Jobs)
				: core::NO_SCRATCH_SLOT;
		core::ScratchScope scratch(m_Context.m_Memory != nullptr ? *m_Context.m_Memory : HEAP_ONLY, scratchSlot);

		std::vector<u8>& isBypassed = m_IsBypassed;
		const size_t nodeRowCount = m_Tables.m_Sidecar.m_Nodes.size();
		isBypassed.assign(nodeRowCount, 0);
		m_FirstOutputValues.assign(nodeRowCount, material::INVALID_VALUE);

		for (size_t i = 0; i < nodeRowCount; ++i)
		{
			isBypassed[i] = (m_Tables.m_Sidecar.m_Nodes[i].m_Flags & ui::NODE_BYPASSED) != 0 ? 1u : 0u;
		}

		// The IR and the diagnostics live in members, so their memory is reused from one recompile to the next.
		material::IR& ir = m_IR;
		std::vector<material::Diagnostic>& diagnostics = m_Diagnostics;
		diagnostics.clear();
		const bool isLowered = material::Lower
		(
			m_Tables.m_Graph,
			catalog,
			defaults,
			{
				.m_BakeDefaults = false,
				.m_IsBypassed = isBypassed,
				.m_FirstOutputValues = m_FirstOutputValues,
			},
			ir,
			diagnostics,
			scratch.m_Allocator
		);

		// Only the slots the last update wrote hold text: empty those (their memory kept), then size the column to the slots.
		for (const u32 slot : m_DiagnosticSlots)
		{
			if (slot < m_NodeDiagnostics.size())
			{
				m_NodeDiagnostics[slot].clear();
			}
		}

		m_DiagnosticSlots.clear();
		m_NodeDiagnostics.resize(m_Tables.m_Graph.m_Nodes.m_Pool.m_Slots.m_Capacity);
		RecordDiagnostics(m_NodeDiagnostics, diagnostics, m_DiagnosticSlots);

		m_Result.m_ErrorCount = material::CountErrorDiagnostics(diagnostics);
		m_Result.m_IsEmptyGraph = graph::NodeCount(m_Tables.m_Graph) == 0;
		m_Result.m_IsOk = isLowered;

		// On the unoptimised IR: every node, even an unlinked one, still has its own instructions. A node with an error has
		// none, nor has what depends on it, so they show no picture; the other nodes keep showing their present values.
		if (HasCompleteInstructions(diagnostics))
		{
			BuildThumbnails(ir);
		}

		if (isLowered)
		{
			material::Optimize(ir, m_OptimizeSpare, scratch.m_Allocator);
			// the places are computed once: the text reads them, and the renderer packs the parameters with them
			material::PlaceParameters(ir, m_PlacesScratch);

			if (BakeValuesThatDoNotFit(scratch.m_Allocator))
			{
				EmitShaderText(ir);
			}
			else
			{
				// the preview keeps the last good text
				m_Result.m_ErrorCount = material::CountErrorDiagnostics(m_Diagnostics);
				m_Result.m_IsOk = false;
			}
		}

		m_Result.m_CompileMs = static_cast<f32>(profile::CurrentTimeMicroseconds() - start) * 0.001f;
		// the canvas rows carry thumbnails and error flags: rebuild them
		m_Tables.m_View.m_BuiltRevision = 0;
	}

	std::unique_ptr<IDocument> MakeMaterialScene(const char* name)
	{
		const MaterialNodeLibrary& kit = GetMaterialNodeLibrary();
		const bool hasOutputLink = std::strcmp(name, "pbr") == 0;

		const bool isErrorScene = std::strcmp(name, "pbr_error") == 0;

		if (!kit.m_IsValid || (!hasOutputLink && !isErrorScene))
		{
			return nullptr;
		}

		auto document = std::make_unique<MaterialDocument>
		(
			hasOutputLink ? "Material: copper checker" : "Material: unlinked output",
			&kit.m_NodeTypes,
			&kit.m_TypeRules
		);

		const u32 uv = document->AddSceneNode("TextureCoordinate", { .x = 0.0f, .y = 60.0f });
		const u32 checker = document->AddSceneNode("CheckerTexture", { .x = 300.0f, .y = -10.0f });
		const u32 tint = document->AddSceneNode("RGB", { .x = 300.0f, .y = 290.0f });
		const u32 fresnel = document->AddSceneNode("Fresnel", { .x = 300.0f, .y = 540.0f });
		const u32 mix = document->AddSceneNode("MixColor", { .x = 620.0f, .y = 40.0f });
		const u32 roughness = document->AddSceneNode("Value", { .x = 620.0f, .y = 330.0f });
		const u32 surface = document->AddSceneNode("OpenPbrSurface", { .x = 940.0f, .y = -30.0f });
		const u32 output = document->AddSceneNode("MaterialOutput", { .x = 1260.0f, .y = 120.0f });
		document->SetInputColor
		(
			tint,
			"color",
			{
				.r = 0.851f,
				.g = 0.451f,
				.b = 0.227f,
				.a = 1.0f,
			}
		);

		document->SetInputValue(checker, "scale", 6.0f);
		document->SetInputValue(roughness, "value", 0.35f);
		document->SetInputValue(mix, "factor", 0.35f);
		document->ConnectByName(uv, "uv", checker, "uv");
		document->ConnectByName(checker, "color", mix, "a");
		document->ConnectByName(tint, "color", mix, "b");
		document->ConnectByName(fresnel, "factor", surface, "base_metalness");
		document->ConnectByName(mix, "result", surface, "base_color");
		document->ConnectByName(roughness, "value", surface, "specular_roughness");

		if (hasOutputLink)
		{
			document->ConnectByName(surface, "surface", output, "surface");
		}

		document->SetActiveNode(output);
		const ui::SelectionBitset baseColorNodes = { 1, 1, 1, 1, 1, 0, 0, 0 };
		document->WrapInFrame(baseColorNodes, "Base colour");
		document->ResetHistory();

		return document;
	}

	std::unique_ptr<MaterialDocument> MakeNewMaterialDocument()
	{
		const MaterialNodeLibrary& kit = GetMaterialNodeLibrary();

		if (!kit.m_IsValid)
		{
			return nullptr;
		}

		auto document = std::make_unique<MaterialDocument>("Material: untitled", &kit.m_NodeTypes, &kit.m_TypeRules);

		const u32 surface = document->AddSceneNode("OpenPbrSurface", { .x = 0.0f, .y = 0.0f });
		const u32 output = document->AddSceneNode("MaterialOutput", { .x = 320.0f, .y = 0.0f });
		document->ConnectByName(surface, "surface", output, "surface");
		document->SetActiveNode(output);
		document->ResetHistory();

		return document;
	}

	std::unique_ptr<MaterialDocument> MakeEmptyMaterialDocument()
	{
		const MaterialNodeLibrary& kit = GetMaterialNodeLibrary();

		if (!kit.m_IsValid)
		{
			return nullptr;
		}

		auto document = std::make_unique<MaterialDocument>("Material: empty", &kit.m_NodeTypes, &kit.m_TypeRules);

		document->ResetHistory();

		return document;
	}

	const material::NodeCatalog& MaterialCatalogue()
	{
		return GetMaterialNodeLibrary().m_Catalogue;
	}

	material::MaterialDescription MaterialDocument::Describe() const
	{
		std::vector<material::Vec2> positions(m_Tables.m_Sidecar.m_Nodes.size());

		for (size_t i = 0; i < positions.size(); ++i)
		{
			positions[i] = m_Tables.m_Sidecar.m_Nodes[i].m_Position;
		}

		return material::DescribeGraph(m_Tables.m_Graph, MaterialCatalogue(), BuildDefaults(), positions);
	}

	material::MaterialDescription MaterialDocument::DescribeWithBypass(material::Report& report) const
	{
		const material::NodeCatalog& catalogue = MaterialCatalogue();
		material::MaterialDescription description = Describe();
		// Describe() lists the nodes in graph::ListNodes order and skips the ones the catalogue does not know
		std::vector<graph::NodeHandle> graphNodes;
		graph::ListNodes(m_Tables.m_Graph, graphNodes);
		std::vector<u8> isBypassed;
		const u32 typeCount = catalogue.Count();

		for (graph::NodeHandle handle : graphNodes)
		{
			graph::NodeRecord record;
			const graph::Error findError = graph::FindNodeRecord(m_Tables.m_Graph, handle, &record);

			if (findError != graph::Error::NONE || record.m_Type >= typeCount)
			{
				continue;
			}

			const bool isNodeBypassed = handle.m_Index < m_Tables.m_Sidecar.m_Nodes.size() &&
				(m_Tables.m_Sidecar.m_Nodes[handle.m_Index].m_Flags & ui::NODE_BYPASSED) != 0;
			isBypassed.push_back(isNodeBypassed ? 1u : 0u);
		}

		material::ApplyBypass(description, catalogue, isBypassed, report);

		return description;
	}

	std::unique_ptr<MaterialDocument> MakeMaterialDocument
	(
		const material::MaterialDescription& description,
		const char* name,
		u32* skippedLinkCount
	)
	{
		if (skippedLinkCount != nullptr)
		{
			*skippedLinkCount = 0;
		}

		const MaterialNodeLibrary& kit = GetMaterialNodeLibrary();

		if (!kit.m_IsValid)
		{
			return nullptr;
		}

		auto document = std::make_unique<MaterialDocument>(name, &kit.m_NodeTypes, &kit.m_TypeRules);

		std::vector<u32> viewNode;

		for (const material::DescriptionNode& node : description.m_Nodes)
		{
			const u32 viewIndex = document->AddNode(node.m_Type, node.m_Position);

			if (viewIndex == ui::INVALID_INDEX)
			{
				// a node type the catalogue does not have: the description cannot be built
				return nullptr;
			}

			viewNode.push_back(viewIndex);
		}

		const std::vector<NodeSocketRange> socketRanges = CopySocketRanges(document->View(), viewNode);

		for (const material::DescriptionLink& link : description.m_Links)
		{
			const NodeSocketRange& from = socketRanges[link.m_FromNode];
			const NodeSocketRange& to = socketRanges[link.m_ToNode];
			// The graph refuses a link that breaks a type rule, closes a cycle or doubles an input. Count it, so that the
			// caller can warn that the document differs from its file.
			const bool isConnected =
				document->Connect(from.m_FirstSocket + link.m_FromOutput, to.m_FirstSocket + to.m_OutputCount + link.m_ToInput);

			if (!isConnected && skippedLinkCount != nullptr)
			{
				++*skippedLinkCount;
			}
		}

		const material::NodeCatalog& catalog = kit.m_Catalogue;

		for (const material::DescriptionValue& value : description.m_Values)
		{
			const NodeSocketRange& row = socketRanges[value.m_Node];
			const u32 socket = row.m_FirstSocket + row.m_OutputCount + value.m_Input;
			const u32 nodeType = description.m_Nodes[value.m_Node].m_Type;
			const material::SocketType type = catalog.m_Sockets.m_Type[catalog.m_InputBegin[nodeType] + value.m_Input];

			if (type == material::SocketType::COLOR)
			{
				document->SetSocketColor
				(
					socket,
					{
						.r = value.m_Value.x,
						.g = value.m_Value.y,
						.b = value.m_Value.z,
						.a = 1.0f,
					}
				);

				continue;
			}

			const std::array<f32, ui::MAX_VECTOR_COMPONENTS> components =
			{
				value.m_Value.x,
				value.m_Value.y,
				value.m_Value.z,
			};

			for (u32 component = 0; component < ComponentCountOfType(type); ++component)
			{
				document->SetSocketComponent(socket, component, components[component]);
			}
		}

		document->ResetHistory();

		return document;
	}
} // namespace editor
