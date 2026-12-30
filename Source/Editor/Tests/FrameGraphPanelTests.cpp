// Source/Editor/Tests/FrameGraphPanelTests.cpp
// Frame Graph panel rows: the links equal those of a scan of every writer against every reader (the rule they implement:
// a reader is fed by the writers of its texture in the latest earlier pass), socket names point at interned text that equal
// names share, and texture sockets get their texture's shape.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/FrameGraphPanel.h"
#include "UI/Theme.h"

namespace
{
	struct SocketOfPass
	{
		u32 m_Pass = 0;
		std::string m_Name;
		bool m_IsOutput = false;
		u32 m_Socket = 0;
	};

	// The sockets of the panel's rows, with their pass: each node lists its outputs (the writes), then its inputs.
	std::vector<SocketOfPass> ReadSockets(const editor::FrameGraphPanel& panel)
	{
		std::vector<SocketOfPass> sockets;

		for (u32 pass = 0; pass < panel.m_Nodes.size(); ++pass)
		{
			const ui::NodeRow& node = panel.m_Nodes[pass];

			for (u32 i = 0; i < static_cast<u32>(node.m_OutputCount + node.m_InputCount); ++i)
			{
				const u32 socket = node.m_FirstSocket + i;
				sockets.push_back
				(
					{
						.m_Pass = pass,
						.m_Name = panel.m_Sockets[socket].m_Name,
						.m_IsOutput = i < node.m_OutputCount,
						.m_Socket = socket,
					}
				);
			}
		}

		return sockets;
	}

	// Every writer against every later reader of the same name, skipping pairs with another writer of the name in between.
	std::vector<ui::LinkRow> ScanLinks(const std::vector<SocketOfPass>& sockets)
	{
		std::vector<ui::LinkRow> links;

		for (const SocketOfPass& writer : sockets)
		{
			if (!writer.m_IsOutput)
			{
				continue;
			}

			for (const SocketOfPass& reader : sockets)
			{
				if (reader.m_IsOutput || reader.m_Pass <= writer.m_Pass || reader.m_Name != writer.m_Name)
				{
					continue;
				}

				bool hasLaterWriter = false;

				for (const SocketOfPass& candidate : sockets)
				{
					hasLaterWriter = hasLaterWriter ||
						(candidate.m_IsOutput &&
							candidate.m_Name == writer.m_Name &&
							candidate.m_Pass > writer.m_Pass &&
							candidate.m_Pass < reader.m_Pass);
				}

				if (!hasLaterWriter)
				{
					links.push_back
					(
						{
							.m_FromSocket = writer.m_Socket,
							.m_ToSocket = reader.m_Socket,
						}
					);
				}
			}
		}

		return links;
	}

	void CheckLinksMatchScan(const editor::FrameGraphPanel& panel)
	{
		const std::vector<ui::LinkRow> expected = ScanLinks(ReadSockets(panel));
		REQUIRE(panel.m_Links.size() == expected.size());

		for (u32 i = 0; i < expected.size(); ++i)
		{
			CHECK(panel.m_Links[i].m_FromSocket == expected[i].m_FromSocket);
			CHECK(panel.m_Links[i].m_ToSocket == expected[i].m_ToSocket);
		}
	}

	// Passes that write and read a few shared names, one pass writing a name twice, a buffer that is not a texture, a name
	// read before anything writes it and a name written again later.
	render::FrameGraphDebugView MakeTangledView()
	{
		render::FrameGraphDebugView view;
		const auto addPass = [&](const char* name, std::vector<std::string> writes, std::vector<std::string> reads)
		{
			render::FrameGraphDebugPass& pass = view.m_Passes.emplace_back();
			pass.m_Name = name;
			pass.m_Writes = std::move(writes);
			pass.m_Reads = std::move(reads);
		};

		addPass("early_read", {}, { "color" });
		addPass("first", { "color", "depth" }, {});
		addPass("twice", { "color", "color" }, { "color", "lights" });
		addPass("lights", { "lights" }, { "depth" });
		addPass("resolve", { "resolved" }, { "color", "depth", "lights" });
		addPass("rewrite", { "depth" }, { "resolved" });
		addPass("late", {}, { "depth", "color", "missing" });
		view.m_Textures.push_back
		(
			{
				.m_Name = "color",
				.m_Format = render::TextureFormat::RGBA8,
				.m_SharesSlotWith = {},
			}
		);

		view.m_Textures.push_back
		(
			{
				.m_Name = "depth",
				.m_Format = render::TextureFormat::D32F,
				.m_SharesSlotWith = {},
			}
		);

		view.m_Textures.push_back
		(
			{
				.m_Name = "resolved",
				.m_SharesSlotWith = {},
			}
		);

		return view;
	}
} // namespace

TEST_CASE("FrameGraphPanelLinksMatchWriterReaderScan")
{
	editor::FrameGraphPanel panel;
	editor::SetFrameGraph(panel, MakeTangledView(), false);
	CheckLinksMatchScan(panel);
	CHECK(!panel.m_Links.empty());

	editor::SetFrameGraph(panel, editor::MakeDemoFrameGraph(), false);
	CheckLinksMatchScan(panel);
	CHECK(!panel.m_Links.empty());
}

TEST_CASE("FrameGraphPanelSocketNamesAreInternedAndShaped")
{
	editor::FrameGraphPanel panel;
	editor::SetFrameGraph(panel, MakeTangledView(), false);
	const std::vector<SocketOfPass> sockets = ReadSockets(panel);
	const char* firstColor = nullptr;

	for (const SocketOfPass& socket : sockets)
	{
		const ui::SocketRow& row = panel.m_Sockets[socket.m_Socket];

		if (socket.m_Name == "color")
		{
			// every "color" socket points at the same stored text
			firstColor = firstColor ? firstColor : row.m_Name;
			CHECK(row.m_Name == firstColor);
			CHECK(row.m_Shape == ui::SocketShape::SQUARE);
		}
		else if (socket.m_Name == "depth")
		{
			CHECK(row.m_Shape == ui::SocketShape::DIAMOND);
		}
		else if (socket.m_Name == "lights" || socket.m_Name == "missing")
		{
			CHECK(row.m_Shape == ui::SocketShape::CIRCLE); // not a texture of the plan
		}
	}

	CHECK(firstColor != nullptr);
	CHECK(std::strcmp(panel.m_Nodes[2].m_Title, "twice") == 0);
}

TEST_CASE("FrameGraphPanelEmptyTextureNameStaysATexture")
{
	// "" interns to the null id; a texture of that name must still shape the sockets that use it.
	render::FrameGraphDebugView view;
	render::FrameGraphDebugPass& writer = view.m_Passes.emplace_back();
	writer.m_Name = "writer";
	writer.m_Writes = { "" };
	render::FrameGraphDebugPass& reader = view.m_Passes.emplace_back();
	reader.m_Name = "reader";
	reader.m_Reads = { "", "buffer" };
	view.m_Textures.push_back
	(
		{
			.m_Name = "",
			.m_Format = render::TextureFormat::D32F,
			.m_SharesSlotWith = {},
		}
	);

	editor::FrameGraphPanel panel;
	editor::SetFrameGraph(panel, view, false);
	u32 emptySockets = 0;

	for (const SocketOfPass& socket : ReadSockets(panel))
	{
		const ui::SocketRow& row = panel.m_Sockets[socket.m_Socket];

		if (socket.m_Name.empty())
		{
			++emptySockets;
			CHECK(row.m_Shape == ui::SocketShape::DIAMOND);
		}
		else
		{
			CHECK(row.m_Shape == ui::SocketShape::CIRCLE);
		}
	}

	CHECK(emptySockets == 2);
	CheckLinksMatchScan(panel);
}

// A frame wraps the nodes of each compiled pass that merged several declared passes; single passes and passes that
// belong to no compiled pass get none. Many merged passes stay one frame each.
TEST_CASE("FrameGraphPanelFramesOnlyMergedCompiledPasses")
{
	constexpr u32 MERGED_GROUPS = 400;
	render::FrameGraphDebugView view;

	for (u32 group = 0; group < MERGED_GROUPS; ++group)
	{
		view.m_CompiledPasses.emplace_back().m_PassNames = { "a", "b" };

		for (u32 member = 0; member < 2; ++member)
		{
			render::FrameGraphDebugPass& pass = view.m_Passes.emplace_back();
			pass.m_Name = "pass" + std::to_string(group * 2 + member);
			pass.m_CompiledPass = static_cast<i32>(group);
		}
	}

	view.m_CompiledPasses.emplace_back().m_PassNames = { "alone" }; // one declared pass: no frame
	view.m_Passes.emplace_back().m_CompiledPass = static_cast<i32>(MERGED_GROUPS);
	view.m_Passes.emplace_back().m_CompiledPass = -1; // in no compiled pass

	editor::FrameGraphPanel panel;
	editor::SetFrameGraph(panel, view, false);
	REQUIRE(panel.m_Frames.size() == MERGED_GROUPS);
	CHECK(std::string(panel.m_Frames[0].m_Title) == "Render pass 0 (merged)");
	CHECK(std::string(panel.m_Frames[MERGED_GROUPS - 1].m_Title) == "Render pass 399 (merged)");

	// each frame covers both of its nodes: the top-left corner and the right and bottom extent (the card height is not
	// stored, so the top of the card must lie inside the frame)
	constexpr f32 EXTENT_TOLERANCE = 0.01f; // rounding of the sum of the frame's position and size

	for (u32 group = 0; group < MERGED_GROUPS; ++group)
	{
		const ui::FrameRow& frame = panel.m_Frames[group];
		const f32 frameRight = frame.m_Position.x + frame.m_Size.x;
		const f32 frameBottom = frame.m_Position.y + frame.m_Size.y;

		for (u32 member = 0; member < 2; ++member)
		{
			const ui::NodeRow& node = panel.m_Nodes[group * 2 + member];
			const f32 nodeWidth = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			CHECK(node.m_Position.x >= frame.m_Position.x);
			CHECK(node.m_Position.y >= frame.m_Position.y);
			CHECK(node.m_Position.x + nodeWidth <= frameRight + EXTENT_TOLERANCE);
			CHECK(node.m_Position.y <= frameBottom + EXTENT_TOLERANCE);
		}
	}
}

namespace
{
	// One pass that draws into the backbuffer, and `extraPassCount` more after it.
	void BuildSmallGraph(render::FrameGraph& graph, render::FrameGraphPool& pool, u32 width, u32 extraPassCount)
	{
		render::ResetFrameGraph(graph);
		render::FrameGraphTexture backbuffer = render::ImportTexture
		(
			graph,
			{
				.m_DebugName = "Backbuffer",
				.m_Width = width,
				.m_Height = 720,
			},
			false,
			0
		);

		render::MarkOutput(graph, backbuffer);

		for (u32 pass = 0; pass < extraPassCount + 1; ++pass)
		{
			render::AddPass
			(
				graph,
				pass == 0 ? "Scene" : "Overlay",
				[&](render::FrameGraphPassBuilder& builder)
				{
					render::WriteColorAttachment(builder, backbuffer, { .m_HasClear = pass == 0 });
				},
				[](const render::FrameGraphPassContext&)
				{
				}
			);
		}

		render::CompileFrameGraph(graph, pool);
	}
} // namespace

TEST_CASE("ANewPictureSizeKeepsTheZoomOfTheLiveFrameGraph")
{
	render::FrameGraph graph;
	render::FrameGraphPool pool;
	editor::FrameGraphPanel panel;
	BuildSmallGraph(graph, pool, 1280, 0);
	REQUIRE(editor::RefreshLiveFrameGraph(panel, graph));
	CHECK(panel.m_Canvas.m_IsFitPending); // the first live graph
	panel.m_Canvas.m_IsFitPending = false; // drawn, then zoomed by the user

	BuildSmallGraph(graph, pool, 1312, 0);
	REQUIRE(editor::RefreshLiveFrameGraph(panel, graph));
	CHECK_FALSE(panel.m_Canvas.m_IsFitPending);

	BuildSmallGraph(graph, pool, 1312, 1);
	REQUIRE(editor::RefreshLiveFrameGraph(panel, graph));
	CHECK(panel.m_Canvas.m_IsFitPending); // another pass
}

namespace
{
	// Everything the Frame Graph panel shows of the demo frame while the pointer rests on a linked output of this shape.
	std::string TextWithPointerOnSocket(ui::SocketShape shape)
	{
		ImGuiContext* context = ImGui::CreateContext();
		ImGuiIO& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.DisplaySize = ImVec2(1600.0f, 900.0f);
		u8* pixels = nullptr;
		int width = 0;
		int height = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
		ui::Context fonts;
		ui::SetCurrentContext(&fonts);
		std::string shown;

		{
			constexpr u32 FRAME_COUNT = 6;
			editor::FrameGraphPanel panel;
			editor::SetFrameGraph(panel, editor::MakeDemoFrameGraph(), false);
			REQUIRE(!panel.m_Links.empty());

			for (u32 frame = 0; frame < FRAME_COUNT; ++frame)
			{
				ImGui::NewFrame();
				ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
				ImGui::SetNextWindowSize(ImVec2(1500.0f, 850.0f));
				ImGui::LogToBuffer(); // what the panel shows, as text
				editor::DrawFrameGraphPanel(panel);
				shown += context->LogBuffer.c_str();
				ImGui::LogFinish();
				ImGui::Render();

				// a linked output that is drawn: a graph wider than the panel starts partly out of view
				const ui::Rect visible = ui::VisibleWorldRect(panel.m_Canvas.m_View, panel.m_Canvas.m_ScreenSize);
				const auto inView = std::ranges::find_if
				(
					panel.m_Links,
					[&](const ui::LinkRow& link)
					{
						const bool isWanted = panel.m_Sockets[link.m_FromSocket].m_Shape == shape;

						return isWanted && ui::ContainsPoint(visible, panel.m_Canvas.m_SocketPositions[link.m_FromSocket]);
					}
				);

				REQUIRE(inView != panel.m_Links.end());
				const ui::Vec2 pointer = ui::WorldToScreen
				(
					panel.m_Canvas.m_View,
					panel.m_Canvas.m_ScreenOrigin,
					panel.m_Canvas.m_SocketPositions[inView->m_FromSocket]
				);

				io.AddMousePosEvent(pointer.x, pointer.y);
			}
		}

		ui::SetCurrentContext(nullptr);
		ImGui::DestroyContext(context);

		return shown;
	}
} // namespace

TEST_CASE("TheTooltipsOfTheFrameGraphOfferNoEdit")
{
	const std::string shown = TextWithPointerOnSocket(ui::SocketShape::SQUARE);
	CHECK(shown.find("color texture") != std::string::npos); // the tooltip of the socket is there
	CHECK(shown.find("removes") == std::string::npos);
}

// The canvas is that of the material graph, where a diamond is a value that varies per pixel. Here it is a depth texture.
TEST_CASE("TheTooltipsOfTheFrameGraphNameTheResource")
{
	const std::string shown = TextWithPointerOnSocket(ui::SocketShape::DIAMOND);
	CHECK(shown.find("depth texture") != std::string::npos);
	CHECK(shown.find("varying per pixel") == std::string::npos);
}

// The panel is narrow in the default layout: the summary and a long diagnostic wrap instead of ending at its edge.
TEST_CASE("FrameGraphPanelWrapsItsTextsInANarrowWindow")
{
	constexpr f32 NARROW_WIDTH = 444.0f;
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(1600.0f, 900.0f);
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	ui::Context uiContext;
	ui::SetCurrentContext(&uiContext);

	{
		constexpr u32 FRAME_COUNT = 4;
		editor::FrameGraphPanel panel;
		render::FrameGraphDebugView view = editor::MakeDemoFrameGraph();
		render::FrameGraphDebugDiagnostic& diagnostic = view.m_Diagnostics.emplace_back();
		diagnostic.m_Message = std::string(40, 'a') + " " + std::string(40, 'b') + " the end";
		editor::SetFrameGraph(panel, view, false);

		for (u32 frame = 0; frame < FRAME_COUNT; ++frame)
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(NARROW_WIDTH, 850.0f));
			editor::DrawFrameGraphPanel(panel);
			ImGui::Render();
		}

		const ImGuiWindow* window = ImGui::FindWindowByName("Frame Graph");
		REQUIRE(window != nullptr);
		CHECK(window->ContentSize.x <= NARROW_WIDTH);
	}

	ui::SetCurrentContext(nullptr);
	ImGui::DestroyContext(context);
}

// A width that is not a number reaches the window's content size, and truncating it to an integer is undefined. The
// first frame matters most: ImGui has measured nothing of a table it has just made.
TEST_CASE("FrameGraphPanelResourceTableHasFiniteWidthsFromItsFirstFrame")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(1600.0f, 900.0f);
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	ui::Context fonts;
	ui::SetCurrentContext(&fonts);

	{
		editor::FrameGraphPanel panel;
		editor::SetFrameGraph(panel, editor::MakeDemoFrameGraph(), false);

		for (u32 frame = 0; frame < 3; ++frame)
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowSize(ImVec2(900.0f, 600.0f));
			editor::DrawFrameGraphPanel(panel);
			ImGui::Render();

			const ImGuiWindow* window = ImGui::FindWindowByName("Frame Graph");
			REQUIRE(window != nullptr);
			const ImGuiTable* table = ImGui::TableFindByID(ImHashStr("##fg_resources", 0, window->ID));
			REQUIRE(table != nullptr);
			CAPTURE(frame);
			CHECK(std::isfinite(table->ColumnsAutoFitWidth));
			CHECK(std::isfinite(window->DC.IdealMaxPos.x));
		}
	}

	ui::SetCurrentContext(nullptr);
	ImGui::DestroyContext(context);
}
