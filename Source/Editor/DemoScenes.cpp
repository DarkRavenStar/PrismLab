// Source/Editor/DemoScenes.cpp
// Built-in demo scenes so the look can be checked without input: "material" (a small material graph), "stress"
// (200 nodes, all socket types, frames and reroutes), "showcase" (every card state) and "empty".

#include <cstring>

#include "Editor/Document.h"
#include "Editor/DocumentEditConstants.h"
#include "Editor/GraphDocument.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MockDocument.h"
#include "Editor/MockNodeTypes.h"
#include "UI/Canvas.h"

namespace
{
	constexpr const char* MOCK_SCENE_NAMES[] = { "material", "stress", "showcase", "empty" };

	// Adds a node without an undo entry (scene building).
	u32 AddSceneNode(editor::MockDocument& document, const char* nodeTypeName, f32 x, f32 y, u32 flags = 0)
	{
		const u32 nodeTypeIndex = editor::FindNodeType(nodeTypeName);
		const u32 node = document.AddNode(nodeTypeIndex, { .x = x, .y = y });

		if (node == ui::INVALID_INDEX)
		{
			return node; // a misspelt type name adds nothing
		}

		document.Rows().m_Nodes[node].m_Flags |= flags;

		return node;
	}

	u32 OwnerNode(const editor::MockGraphRows& data, u32 socket)
	{
		for (u32 i = 0; i < data.m_Nodes.size(); ++i)
		{
			const ui::NodeRow& node = data.m_Nodes[i];

			if (socket >= node.m_FirstSocket && socket < node.m_FirstSocket + node.m_OutputCount + node.m_InputCount)
			{
				return i;
			}
		}

		return 0;
	}

	u32 FindSocket(const editor::MockGraphRows& data, u32 nodeIndex, const char* name, bool output)
	{
		if (nodeIndex >= data.m_Nodes.size())
		{
			return ui::INVALID_INDEX; // the node was never added (a misspelt type name)
		}

		const ui::NodeRow& node = data.m_Nodes[nodeIndex];
		const u32 begin = output ? 0u : node.m_OutputCount;
		const u32 end = output ? node.m_OutputCount : static_cast<u32>(node.m_OutputCount) + node.m_InputCount;

		for (u32 socketOffset = begin; socketOffset < end; ++socketOffset)
		{
			if (std::strcmp(data.m_Sockets[node.m_FirstSocket + socketOffset].m_Name, name) == 0)
			{
				return node.m_FirstSocket + socketOffset;
			}
		}

		return ui::INVALID_INDEX;
	}

	void Link(editor::MockDocument& document, u32 fromNode, const char* outputName, u32 toNode, const char* inputName)
	{
		const u32 outputSocket = FindSocket(document.Rows(), fromNode, outputName, true);
		const u32 inputSocket = FindSocket(document.Rows(), toNode, inputName, false);

		if (outputSocket != ui::INVALID_INDEX && inputSocket != ui::INVALID_INDEX)
		{
			document.Rows().m_Links.push_back
			(
				{
					.m_FromSocket = outputSocket,
					.m_ToSocket = inputSocket,
				}
			);
		}
	}

	std::unique_ptr<editor::MockDocument> BuildMaterialScene()
	{
		auto document = std::make_unique<editor::MockDocument>("Material: copper");
		const u32 textureCoordinate = AddSceneNode(*document, "Texture Coordinate", 0, 140);
		const u32 mapping = AddSceneNode(*document, "Mapping", 310, 70);
		const u32 noise = AddSceneNode(*document, "Noise Texture", 640, -40);
		const u32 image = AddSceneNode(*document, "Image Texture", 640, 420, ui::NODE_COMPILING);
		const u32 ramp = AddSceneNode(*document, "Color Ramp", 970, -40);
		const u32 normalMap = AddSceneNode(*document, "Normal Map", 970, 420);
		const u32 mix = AddSceneNode(*document, "Mix Color", 1300, 40);
		const u32 value = AddSceneNode(*document, "Value", 1300, 400);
		const u32 principled = AddSceneNode(*document, "Principled BSDF", 1640, -20, ui::NODE_ACTIVE);

		const u32 emission = AddSceneNode(*document, "Emission", 1640, 410, ui::NODE_BYPASSED);
		const u32 output = AddSceneNode(*document, "Material Output", 1980, 110);
		const u32 reroute = document->AddReroute({ .x = 1585, .y = 443 }, ui::SocketType::FLOAT);

		if (mix != ui::INVALID_INDEX)
		{
			document->Rows().m_Nodes[mix].m_Width = 250.0f;
		}

		Link(*document, textureCoordinate, "UV", mapping, "Vector");
		Link(*document, mapping, "Vector", noise, "Vector");
		Link(*document, mapping, "Vector", image, "Vector");
		Link(*document, noise, "Fac", ramp, "Fac");
		Link(*document, ramp, "Color", mix, "A");
		Link(*document, image, "Color", mix, "B");
		Link(*document, image, "Color", normalMap, "Color");
		Link(*document, mix, "Result", principled, "Base Color");
		Link(*document, normalMap, "Normal", principled, "Normal");
		Link(*document, value, "Value", reroute, "");
		Link(*document, reroute, "", principled, "Roughness");
		Link(*document, principled, "BSDF", output, "Surface");
		Link(*document, emission, "Emission", output, "Volume");
		document->AddFrame("Procedural colour", { .x = 612.0f, .y = -96.0f }, { .x = 632.0f, .y = 366.0f }, 0);

		document->AddFrame("Surface detail", { .x = 612.0f, .y = 356.0f }, { .x = 632.0f, .y = 330.0f }, 1);

		document->ResetHistory();

		return document;
	}

	struct Lcg
	{
		u32 m_State = 12345;

		u32 Next()
		{
			m_State = m_State * 1664525u + 1013904223u;

			return m_State >> 8;
		}
	};

	// Links the first output of `from` whose type fits the input `inSocket`; returns false if none fits.
	bool LinkFirstCompatibleOutput(editor::MockGraphRows& rows, const ui::NodeRow& from, u32 inSocket)
	{
		for (u32 o = 0; o < from.m_OutputCount; ++o)
		{
			const u32 outSocket = from.m_FirstSocket + o;

			if (!editor::AreMockSocketTypesCompatible(rows.m_Sockets[outSocket].m_Type, rows.m_Sockets[inSocket].m_Type))
			{
				continue;
			}

			rows.m_Links.push_back({ .m_FromSocket = outSocket, .m_ToSocket = inSocket });

			return true;
		}

		return false;
	}

	// Gives the grid node at (row, column) up to two inputs linked from random nodes of the previous column.
	void LinkNodeInputsFromPreviousColumn
	(
		editor::MockGraphRows& rows,
		const std::vector<u32>& grid,
		Lcg& random,
		u32 row,
		u32 column,
		u32 rowCount,
		u32 columnCount
	)
	{
		const ui::NodeRow& toNode = rows.m_Nodes[grid[row * columnCount + column]];
		u32 linkedInputCount = 0;

		for (u32 i = 0; i < toNode.m_InputCount && linkedInputCount < 2; ++i)
		{
			const u32 inSocket = toNode.m_FirstSocket + toNode.m_OutputCount + i;
			const u32 pickRow = (row + random.Next() % 3 + rowCount - 1) % rowCount;
			const ui::NodeRow& from = rows.m_Nodes[grid[pickRow * columnCount + (column - 1)]];

			if (LinkFirstCompatibleOutput(rows, from, inSocket))
			{
				++linkedInputCount;
			}
		}
	}

	// Reroutes sit on a few links: remove the link and route it through a dot.
	void AddStressReroutes(editor::MockDocument& document, Lcg& random, u32 rerouteCount, f32 columnSpacing)
	{
		editor::MockGraphRows& rows = document.Rows();

		for (u32 k = 0; k < rerouteCount && rows.m_Links.size() > 8; ++k)
		{
			const u32 linkIndex = random.Next() % static_cast<u32>(rows.m_Links.size());
			const ui::LinkRow link = rows.m_Links[linkIndex];
			const u32 fromNode = OwnerNode(rows, link.m_FromSocket);
			const ui::Vec2 reroutePosition =
				rows.m_Nodes[fromNode].m_Position +
				ui::Vec2{ .x = columnSpacing * 0.5f + 60.0f, .y = 30.0f };

			const u32 reroute = document.AddReroute(reroutePosition, rows.m_Sockets[link.m_FromSocket].m_Type);

			const u32 rerouteInput = rows.m_Nodes[reroute].m_FirstSocket + 1;
			const u32 rerouteOutput = rows.m_Nodes[reroute].m_FirstSocket;
			rows.m_Links[linkIndex].m_ToSocket = rerouteInput;
			rows.m_Links.push_back({ .m_FromSocket = rerouteOutput, .m_ToSocket = link.m_ToSocket });
		}
	}

	// Six frames over blocks of cells; levels 0..2 cycle through the three hues.
	void AddStressFrames(editor::MockDocument& document, f32 columnSpacing, f32 rowSpacing)
	{
		static const char* const FRAME_TITLES[] = { "Albedo", "Normals", "Roughness",
			"Detail", "Mask", "Emission" };

		for (u32 f = 0; f < 6; ++f)
		{
			const u32 firstColumn = 1 + (f % 3) * 6;
			const u32 firstRow = (f / 3) * 5;
			const ui::Vec2 position =
			{
				.x = static_cast<f32>(firstColumn) * columnSpacing - 30.0f,
				.y = static_cast<f32>(firstRow) * rowSpacing - 60.0f,
			};

			document.AddFrame
			(
				FRAME_TITLES[f],
				position,
				{ .x = columnSpacing * 2.0f + 250.0f, .y = rowSpacing * 2.0f + 40.0f },
				static_cast<u8>(f % editor::FRAME_HUE_COUNT)
			);
		}
	}

	u32 StressNodeFlags(u32 roll)
	{
		if (roll == 0)
		{
			return ui::NODE_ERROR;
		}

		if (roll == 1)
		{
			return ui::NODE_BYPASSED;
		}

		if (roll == 2)
		{
			return ui::NODE_COLLAPSED;
		}

		return 0;
	}

	std::unique_ptr<editor::MockDocument> BuildStressScene()
	{
		constexpr u32 COLUMNS = 19;
		constexpr u32 ROWS = 10;
		constexpr u32 REROUTE_COUNT = 10;
		constexpr f32 COLUMN_SPACING = 310.0f;
		constexpr f32 ROW_SPACING = 340.0f;
		auto document = std::make_unique<editor::MockDocument>("Stress: 200 nodes (190 cards, 10 reroutes)");

		const std::vector<editor::NodeType>& nodeTypes = editor::MockNodeTypes();
		Lcg random;
		std::vector<u32> grid(COLUMNS * ROWS, ui::INVALID_INDEX);

		for (u32 c = 0; c < COLUMNS; ++c)
		{
			for (u32 r = 0; r < ROWS; ++r)
			{
				const u32 nodeType = random.Next() % static_cast<u32>(nodeTypes.size());
				const f32 jitterY = static_cast<f32>(random.Next() % 40);
				const u32 roll = random.Next() % 40;
				const u32 flags = StressNodeFlags(roll);

				const u32 node = document->AddNode
				(
					nodeType,
					{
						.x = static_cast<f32>(c) * COLUMN_SPACING,
						.y = static_cast<f32>(r) * ROW_SPACING + jitterY,
					}
				);

				document->Rows().m_Nodes[node].m_Flags |= flags;
				grid[r * COLUMNS + c] = node;
			}
		}

		// Links: every node after the first column takes up to two inputs from the previous column.
		editor::MockGraphRows& rows = document->Rows();

		for (u32 c = 1; c < COLUMNS; ++c)
		{
			for (u32 r = 0; r < ROWS; ++r)
			{
				LinkNodeInputsFromPreviousColumn(rows, grid, random, r, c, ROWS, COLUMNS);
			}
		}

		AddStressReroutes(*document, random, REROUTE_COUNT, COLUMN_SPACING);

		rows.m_Nodes[grid[3 * COLUMNS + 6]].m_Flags |= ui::NODE_ACTIVE;
		AddStressFrames(*document, COLUMN_SPACING, ROW_SPACING);

		document->ResetHistory();

		return document;
	}

	std::unique_ptr<editor::MockDocument> BuildShowcaseScene()
	{
		auto document = std::make_unique<editor::MockDocument>("Showcase: card states");
		constexpr f32 COLUMN_SPACING = 310.0f;
		constexpr f32 ROW_SPACING = 380.0f;
		AddSceneNode(*document, "Principled BSDF", 0 * COLUMN_SPACING, 0, ui::NODE_ACTIVE);
		AddSceneNode(*document, "Noise Texture", 1 * COLUMN_SPACING, 0, ui::NODE_ERROR);
		AddSceneNode(*document, "Mix Color", 2 * COLUMN_SPACING, 0, ui::NODE_BYPASSED);
		AddSceneNode(*document, "Math", 3 * COLUMN_SPACING, 0, ui::NODE_COLLAPSED);
		AddSceneNode(*document, "Voronoi Texture", 4 * COLUMN_SPACING, 0, ui::NODE_COMPILING);
		AddSceneNode(*document, "Boolean Math", 0 * COLUMN_SPACING, ROW_SPACING);
		AddSceneNode(*document, "Integer", 1 * COLUMN_SPACING, ROW_SPACING);
		AddSceneNode(*document, "Sampler", 2 * COLUMN_SPACING, ROW_SPACING);
		AddSceneNode(*document, "Threshold", 3 * COLUMN_SPACING, ROW_SPACING, ui::NODE_SEARCH_MATCH);

		AddSceneNode(*document, "Mapping", 4 * COLUMN_SPACING, ROW_SPACING);
		const u32 textureCoordinate = AddSceneNode(*document, "Texture Coordinate", 0 * COLUMN_SPACING, 2 * ROW_SPACING);

		const u32 imageTexture = AddSceneNode(*document, "Image Texture", 1 * COLUMN_SPACING, 2 * ROW_SPACING);

		const u32 checkerTexture = AddSceneNode(*document, "Checker Texture", 2 * COLUMN_SPACING, 2 * ROW_SPACING);

		const u32 diffuse = AddSceneNode(*document, "Diffuse BSDF", 3 * COLUMN_SPACING, 2 * ROW_SPACING);

		const u32 output = AddSceneNode(*document, "Material Output", 4 * COLUMN_SPACING, 2 * ROW_SPACING);

		Link(*document, textureCoordinate, "UV", imageTexture, "Vector");
		Link(*document, textureCoordinate, "Object", checkerTexture, "Vector");
		Link(*document, checkerTexture, "Color", diffuse, "Color");
		Link(*document, diffuse, "BSDF", output, "Surface");
		document->AddFrame
		(
			"Card states",
			{ .x = -30.0f, .y = -70.0f },
			{ .x = COLUMN_SPACING * 5.0f - 20.0f, .y = ROW_SPACING - 20.0f },
			0
		);

		document->ResetHistory();

		return document;
	}
} // namespace

namespace editor
{
	const char* const* SceneNames(u32& count)
	{
		static const char* const SCENE_NAMES_WITH_MATERIAL[] =
		{
			"pbr",
			"pbr_error",
			"material",
			"stress",
			"showcase",
			"empty",
		};

		if (IsMaterialSceneAvailable())
		{
			count = static_cast<u32>(sizeof(SCENE_NAMES_WITH_MATERIAL) / sizeof(SCENE_NAMES_WITH_MATERIAL[0]));

			return SCENE_NAMES_WITH_MATERIAL;
		}

		count = static_cast<u32>(sizeof(MOCK_SCENE_NAMES) / sizeof(MOCK_SCENE_NAMES[0]));

		return MOCK_SCENE_NAMES;
	}

	std::unique_ptr<IDocument> MakeSceneWithBackend(const char* name, bool useGraph)
	{
		if (name == nullptr)
		{
			return nullptr;
		}

		const bool isPbr = std::strcmp(name, "pbr") == 0;
		const bool isPbrError = std::strcmp(name, "pbr_error") == 0;

		if (isPbr || isPbrError)
		{
			return MakeMaterialScene(name);
		}

		const bool isNewDocument = std::strcmp(name, NEW_DOCUMENT_SCENE) == 0;
		const bool isEmptyMaterial = std::strcmp(name, "material_empty") == 0;

		const bool isMaterialDocumentWanted = (isEmptyMaterial || isNewDocument) && useGraph;

		if (isMaterialDocumentWanted)
		{
			const bool isMaterialSceneAvailable = IsMaterialSceneAvailable();

			if (isMaterialSceneAvailable && isEmptyMaterial)
			{
				return MakeEmptyMaterialDocument();
			}

			if (isMaterialSceneAvailable && isNewDocument)
			{
				return MakeNewMaterialDocument();
			}
		}

		std::unique_ptr<MockDocument> mock;
		const bool isEmptyName = std::strcmp(name, "empty") == 0;

		if (std::strcmp(name, "material") == 0)
		{
			mock = BuildMaterialScene();
		}
		else if (std::strcmp(name, "stress") == 0)
		{
			mock = BuildStressScene();
		}
		else if (std::strcmp(name, "showcase") == 0)
		{
			mock = BuildShowcaseScene();
		}
		else if (isEmptyName || isNewDocument || isEmptyMaterial)
		{
			mock = std::make_unique<MockDocument>("Empty");
		}
		else
		{
			return nullptr;
		}

		if (!useGraph)
		{
			return mock;
		}

		return std::make_unique<GraphDocument>(mock->Name(), mock->Rows());
	}

	std::unique_ptr<IDocument> MakeScene(const char* name)
	{
		return MakeSceneWithBackend(name, true);
	}
} // namespace editor
