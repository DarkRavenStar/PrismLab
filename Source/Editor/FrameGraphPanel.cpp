// Source/Editor/FrameGraphPanel.cpp
// Frame Graph panel: FrameGraphDebugView -> canvas rows, summary, resource table.

#include "Editor/FrameGraphPanel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/DocumentEditConstants.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr f32 PASS_COLUMN_SPACING = 270.0f;
	constexpr f32 PASS_TOP = 40.0f;
	constexpr f32 PASS_ROW_SPACING = 215.0f;
	constexpr u32 PASSES_PER_ROW = 3;  // longer plans wrap onto a second row
	constexpr f32 TABLE_MIN_HEIGHT = 120.0f;
	constexpr f32 SUMMARY_GAP_SPACINGS = 2.0f; // between the name of the frame and its counts, in item spacings
	constexpr f32 CANVAS_MIN_HEIGHT = 72.0f; // the graph stays readable in a low dock; the panel scrolls to the table
	constexpr f32 LIFETIME_BAR_WIDTH = 150.0f;
	constexpr f32 LIFETIME_BAR_ROUNDING = 3.0f;
	constexpr f32 TABLE_GAP = 6.0f; // between the graph canvas and the resource table
	constexpr const char* RESOURCE_TABLE = "##fg_resources"; // the ImGui ID of the texture table
	constexpr u32 NO_TEXTURE = ~0u; // a socket name that no texture of the plan has (a buffer)

	// The lifetime bar width at the UI scale (UI/Theme.h).
	f32 LifetimeBarWidth()
	{
		return ui::Scaled(LIFETIME_BAR_WIDTH);
	}

	std::string FormatBytes(u64 bytes)
	{
		char text[32];

		if (bytes >= (1u << 20))
		{
			std::snprintf(text, sizeof(text), "%.2f MiB", static_cast<double>(bytes) / (1 << 20));
		}
		else if (bytes >= 1024)
		{
			std::snprintf(text, sizeof(text), "%.1f KiB", static_cast<double>(bytes) / 1024.0);
		}
		else
		{
			std::snprintf(text, sizeof(text), "%llu B", static_cast<unsigned long long>(bytes));
		}

		return text;
	}

	// Interns `text` in the panel's name table and returns it as a C string that stays valid until the next SetFrameGraph.
	// Equal names (a texture on its writer's and its readers' sockets) are stored once.
	const char* StoreName(editor::FrameGraphPanel& panel, std::string_view text)
	{
		return core::GetStringIDText(panel.m_Names, core::InternStringID(panel.m_Names, text)).data();
	}

	// The header line, the byte sizes and the shared-slot lists of panel.m_View as text.
	void FormatPanelTexts(editor::FrameGraphPanel& panel)
	{
		const render::FrameGraphStats& stats = panel.m_View.m_Stats;
		char summary[512];
		std::snprintf
		(
			summary,
			sizeof(summary),
			"%u passes (%u culled, %u merged)   %u render, %u compute, %u transfer, %u copy   %u barriers   attachment "
			"traffic %s   transients %s -> pool %s (%u slots)",
			stats.m_DeclaredPassCount,
			stats.m_CulledPassCount,
			stats.m_MergedPassCount,
			stats.m_RenderPassCount,
			stats.m_ComputePassCount,
			stats.m_TransferPassCount,
			stats.m_CopyPassCount,
			stats.m_BarrierCount,
			FormatBytes(stats.m_AttachmentBytes).c_str(),
			FormatBytes(stats.m_TransientBytes).c_str(),
			FormatBytes(stats.m_PoolBytesUsed).c_str(),
			stats.m_UsedPoolSlotCount
		);

		panel.m_SummaryText = summary;
		const std::size_t textureCount = panel.m_View.m_Textures.size();
		panel.m_TextureTexts.resize(textureCount);

		for (std::size_t i = 0; i < textureCount; ++i)
		{
			const render::FrameGraphDebugTexture& resource = panel.m_View.m_Textures[i];
			editor::FrameGraphTextureText& text = panel.m_TextureTexts[i];
			text.m_Bytes = FormatBytes(resource.m_Bytes);
			text.m_SharesSlotWith.clear();

			for (const std::string& other : resource.m_SharesSlotWith)
			{
				text.m_SharesSlotWith += (text.m_SharesSlotWith.empty() ? "" : ", ") + other;
			}
		}

		const std::size_t bufferCount = panel.m_View.m_Buffers.size();
		panel.m_BufferSizeTexts.resize(bufferCount);

		for (std::size_t i = 0; i < bufferCount; ++i)
		{
			panel.m_BufferSizeTexts[i] = FormatBytes(panel.m_View.m_Buffers[i].m_Size);
		}
	}

	// socket index of (pass, resource name, output?) for the links
	struct ResourceSocket
	{
		u32 m_Pass;
		core::StringID m_Name;
		bool m_IsOutput;
		u32 m_Socket;
	};

	// (writer, reader) as indices into the ResourceSocket list; sorted, they give the links in the order of a writer-major scan
	struct LinkPair
	{
		u32 m_Writer;
		u32 m_Reader;
	};

	// The texture of each name, by StringID (the first texture of a name wins); textures are interned first, so their ids are
	// the low ones and every later name with a higher id is not a texture. The empty name is the null id, slot 0, so a texture
	// named "" still matches a socket named "".
	std::vector<u32> MapTexturesByName(editor::FrameGraphPanel& panel)
	{
		const render::FrameGraphDebugView& plan = panel.m_View;
		std::vector<u32> textureByName(1, NO_TEXTURE);

		for (u32 textureIndex = 0; textureIndex < plan.m_Textures.size(); ++textureIndex)
		{
			const core::StringID id = core::InternStringID(panel.m_Names, plan.m_Textures[textureIndex].m_Name);

			textureByName.resize(core::GetStringIDCount(panel.m_Names) + 1, NO_TEXTURE);

			if (textureByName[id.m_Value] == NO_TEXTURE)
			{
				textureByName[id.m_Value] = textureIndex;
			}
		}

		return textureByName;
	}

	// The canvas node of a declared pass without its sockets: title, header colour, culled flag, grid position and badge.
	ui::NodeRow MakePassNode(editor::FrameGraphPanel& panel, const render::FrameGraphDebugPass& pass, u32 passIndex)
	{
		ui::NodeRow node;
		node.m_Title = StoreName(panel, pass.m_Name);

		// Header colour by type: render passes shader, compute vector (blue), transfer input, copy utility.
		switch (pass.m_Type)
		{
			case render::FrameGraphPassType::COPY: node.m_Category = ui::NodeCategory::UTILITY; break;
			case render::FrameGraphPassType::COMPUTE: node.m_Category = ui::NodeCategory::VECTOR; break;
			case render::FrameGraphPassType::TRANSFER: node.m_Category = ui::NodeCategory::INPUT; break;
			case render::FrameGraphPassType::RENDER: node.m_Category = ui::NodeCategory::SHADER; break;
		}

		node.m_Flags = (pass.m_IsCulled ? ui::NODE_BYPASSED : 0u);
		node.m_Position =
		{
			.x = static_cast<f32>(passIndex % PASSES_PER_ROW) * PASS_COLUMN_SPACING,
			.y = PASS_TOP + static_cast<f32>(passIndex / PASSES_PER_ROW) * PASS_ROW_SPACING,
		};

		if (pass.m_CompiledPass >= 0)
		{
			const char* badgePrefix = "RP";

			if (pass.m_Type == render::FrameGraphPassType::COMPUTE)
			{
				badgePrefix = "CS";
			}
			else if (pass.m_Type == render::FrameGraphPassType::TRANSFER)
			{
				badgePrefix = "TR";
			}

			node.m_Badge = StoreName(panel, badgePrefix + std::to_string(pass.m_CompiledPass));
		}

		return node;
	}

	// Appends the socket of resource `name` on pass passIndex to panel.m_Sockets and its link key to resourceSockets.
	void AddPassSocket(
		editor::FrameGraphPanel& panel,
		const std::vector<u32>& textureByName,
		u32 passIndex,
		const std::string& name,
		bool output,
		std::vector<ResourceSocket>& resourceSockets
	)
	{
		const core::StringID nameId = core::InternStringID(panel.m_Names, name);
		const u32 textureIndex = nameId.m_Value < textureByName.size() ? textureByName[nameId.m_Value] : NO_TEXTURE;
		const render::FrameGraphDebugTexture* r = textureIndex == NO_TEXTURE ? nullptr : &panel.m_View.m_Textures[textureIndex];

		ui::SocketRow row;
		row.m_Name = core::GetStringIDText(panel.m_Names, nameId).data();
		// Textures are squares (depth: diamonds); buffers (imported tables, cull results, history) are circles.
		row.m_Type = r ? ui::SocketType::TEXTURE : ui::SocketType::MASK;
		row.m_Shape = ui::SocketShape::CIRCLE;

		if (r)
		{
			row.m_Shape = render::IsDepthFormat(r->m_Format) ? ui::SocketShape::DIAMOND
				: ui::SocketShape::SQUARE;
		}

		row.m_HasValue = false;
		resourceSockets.push_back({ .m_Pass = passIndex,
									.m_Name = nameId,
									.m_IsOutput = output,
									.m_Socket = static_cast<u32>(panel.m_Sockets.size()) });

		panel.m_Sockets.push_back(row);
	}

	// no writer of a name yet, in the lists of FindLinkPairs
	constexpr u32 NO_WRITER = 0xFFFFFFFFu;

	// The writer to keep as the newest of an earlier pass once `socket` writes its name: the newest writer so far when it
	// sits in another pass, else the one kept before.
	u32 NextEarlierWriter(
		const std::vector<ResourceSocket>& resourceSockets,
		const ResourceSocket& socket,
		u32 latest,
		u32 earlier
	)
	{
		if (latest == NO_WRITER || resourceSockets[latest].m_Pass == socket.m_Pass)
		{
			return earlier;
		}

		return latest;
	}

	// Links every writer of a texture to its later readers.
	//
	// Which writers:
	//   - A reader is fed by the writers of its texture in the latest pass before its own.
	//   - All of them when one pass writes the texture twice.
	//
	// How it works (O(N + E)):
	//   - One walk over the sockets, which are listed in pass order.
	//   - It tracks per name the latest writer and the latest writer of an earlier pass.
	//   - The writers of a name are chained backwards, so a reader visits only the writers it links to.
	//   - A stable counting sort by writer returns the pairs ordered by writer, then reader.
	std::vector<LinkPair> FindLinkPairs(const std::vector<ResourceSocket>& resourceSockets, u32 nameSlots)
	{
		// newest writer of the name (in the newest writing pass)
		std::vector<u32> latestWriter(nameSlots, NO_WRITER);

		// newest writer from a pass before the one of latestWriter
		std::vector<u32> earlierWriter(nameSlots, NO_WRITER);
		// the writer before this one, same name
		std::vector<u32> previousWriter(resourceSockets.size(), NO_WRITER);

		std::vector<LinkPair> readerMajor;

		for (u32 index = 0; index < resourceSockets.size(); ++index)
		{
			const ResourceSocket& socket = resourceSockets[index];
			const u32 name = socket.m_Name.m_Value;
			const u32 latest = latestWriter[name];

			if (socket.m_IsOutput)
			{
				earlierWriter[name] = NextEarlierWriter(resourceSockets, socket, latest, earlierWriter[name]);
				previousWriter[index] = latest;
				latestWriter[name] = index;
				continue;
			}

			// the newest writer from a pass before the reader's
			const u32 head =
				latest != NO_WRITER && resourceSockets[latest].m_Pass < socket.m_Pass ? latest : earlierWriter[name];

			if (head == NO_WRITER)
			{
				continue;
			}

			const u32 feedingPass = resourceSockets[head].m_Pass;

			for (u32 writer = head; writer != NO_WRITER && resourceSockets[writer].m_Pass == feedingPass;
				 writer = previousWriter[writer])
			{
				readerMajor.push_back({ .m_Writer = writer, .m_Reader = index });
			}
		}

		// stable counting sort by writer
		std::vector<u32> start(resourceSockets.size() + 1, 0);

		for (const LinkPair& pair : readerMajor)
		{
			++start[pair.m_Writer + 1];
		}

		for (size_t i = 0; i < resourceSockets.size(); ++i)
		{
			start[i + 1] += start[i];
		}

		std::vector<LinkPair> linkPairs(readerMajor.size());

		for (const LinkPair& pair : readerMajor)
		{
			linkPairs[start[pair.m_Writer]++] = pair;
		}

		return linkPairs;
	}

	// the bounding box of the nodes of one compiled pass
	struct GroupBounds
	{
		f32 m_MinX = 0.0f;
		f32 m_MinY = 0.0f;
		f32 m_MaxX = 0.0f;
		f32 m_MaxY = 0.0f;
		u32 m_MemberCount = 0;
	};

	// a frame around the passes of every compiled render pass that holds more than one declared pass.
	// One walk over the declared passes folds each node into the bounds of its compiled pass (O(passes)).
	void AddMergedPassFrames(editor::FrameGraphPanel& panel)
	{
		const render::FrameGraphDebugView& plan = panel.m_View;

		std::vector<GroupBounds> bounds(plan.m_CompiledPasses.size());
		const std::size_t groupCount = bounds.size();

		for (u32 passIndex = 0; passIndex < plan.m_Passes.size(); ++passIndex)
		{
			const i32 groupIndex = plan.m_Passes[passIndex].m_CompiledPass;

			if (groupIndex < 0 || static_cast<size_t>(groupIndex) >= groupCount)
			{
				continue;
			}

			const ui::NodeRow& node = panel.m_Nodes[passIndex];
			const f32 nodeWidth = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			GroupBounds& group = bounds[static_cast<size_t>(groupIndex)];

			if (group.m_MemberCount == 0)
			{
				group.m_MinX = node.m_Position.x;
				group.m_MinY = node.m_Position.y;
				group.m_MaxX = node.m_Position.x + nodeWidth;
				group.m_MaxY = node.m_Position.y;
			}
			else
			{
				group.m_MinX = std::min(group.m_MinX, node.m_Position.x);
				group.m_MinY = std::min(group.m_MinY, node.m_Position.y);
				group.m_MaxX = std::max(group.m_MaxX, node.m_Position.x + nodeWidth);
				group.m_MaxY = std::max(group.m_MaxY, node.m_Position.y);
			}

			++group.m_MemberCount;
		}

		for (u32 groupIndex = 0; groupIndex < bounds.size(); ++groupIndex)
		{
			const GroupBounds& group = bounds[groupIndex];
			const std::size_t passNameCount = plan.m_CompiledPasses[groupIndex].m_PassNames.size();

			if (passNameCount < 2 ||
				group.m_MemberCount == 0)
			{
				continue;
			}

			ui::FrameRow frame;
			frame.m_Title = StoreName(panel, "Render pass " + std::to_string(groupIndex) + " (merged)");

			frame.m_Position = { .x = group.m_MinX - 24.0f, .y = group.m_MinY - 60.0f };
			frame.m_Size = { .x = (group.m_MaxX - group.m_MinX) + 48.0f,
				.y = (group.m_MaxY - group.m_MinY) + 250.0f };

			frame.m_NestingDepth = static_cast<u8>(groupIndex % editor::FRAME_HUE_COUNT);
			panel.m_Frames.push_back(frame);
		}
	}
} // namespace

namespace editor
{
	struct DemoFrameGraphTextures
	{
		render::FrameGraphTexture m_Backbuffer;
		render::FrameGraphTexture m_Shadow;
		render::FrameGraphTexture m_SceneColor;
		render::FrameGraphTexture m_Depth;
		render::FrameGraphTexture m_Bloom;
	};

	static void DemoNoExecute(const render::FrameGraphPassContext&) {}

	static void AddDemoScenePasses(render::FrameGraph& graph, DemoFrameGraphTextures& textures)
	{
		render::FrameGraphTexture& shadow = textures.m_Shadow;
		render::FrameGraphTexture& sceneColor = textures.m_SceneColor;
		render::FrameGraphTexture& depth = textures.m_Depth;
		render::AddPass
		(
			graph,
			"ShadowMap",
			[&](render::FrameGraphPassBuilder& builder)
			{
				shadow = render::CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "ShadowMap",
						.m_Width = 1024,
						.m_Height = 1024,
						.m_Format = render::TextureFormat::D32F,
					}
				);

				render::WriteDepthAttachment
				(
					builder,
					shadow,
					{
						.m_HasClear = true,
						.m_ClearValue = { 1.0f },
					}
				);
			},
			DemoNoExecute
		);

		render::AddPass
		(
			graph,
			"Forward",
			[&](render::FrameGraphPassBuilder& builder)
			{
				render::SampleTexture(builder, shadow);
				sceneColor = render::CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "SceneColor",
						.m_Width = 1280,
						.m_Height = 720,
						.m_Format = render::TextureFormat::RGBA16F,
					}
				);

				depth = render::CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "Depth",
						.m_Width = 1280,
						.m_Height = 720,
						.m_Format = render::TextureFormat::D32F,
					}
				);

				render::WriteColorAttachment(builder, sceneColor, { .m_HasClear = true });
				render::WriteDepthAttachment
				(
					builder,
					depth,
					{
						.m_HasClear = true,
						.m_ClearValue = { 1.0f },
					}
				);
			},
			DemoNoExecute
		);

		render::AddPass
		(
			graph,
			"Particles",
			[&](render::FrameGraphPassBuilder& builder)
			{
				render::WriteColorAttachment(builder, sceneColor, { .m_KeepsContents = true });
				render::WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
			},
			DemoNoExecute
		);
	}

	static void AddDemoPostPasses(render::FrameGraph& graph, DemoFrameGraphTextures& textures)
	{
		const render::FrameGraphTexture backbuffer = textures.m_Backbuffer;
		const render::FrameGraphTexture sceneColor = textures.m_SceneColor;
		render::FrameGraphTexture& bloom = textures.m_Bloom;
		render::AddPass
		(
			graph,
			"Bloom",
			[&](render::FrameGraphPassBuilder& builder)
			{
				render::SampleTexture(builder, sceneColor);
				bloom = render::CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "BloomHalf",
						.m_Width = 640,
						.m_Height = 360,
						.m_Format = render::TextureFormat::RGBA16F,
					}
				);

				render::WriteColorAttachment(builder, bloom, { .m_HasClear = true });
			},
			DemoNoExecute
		);

		render::AddPass
		(
			graph,
			"Tonemap",
			[&](render::FrameGraphPassBuilder& builder)
			{
				render::SampleTexture(builder, sceneColor);
				render::SampleTexture(builder, bloom);
				render::WriteColorAttachment(builder, backbuffer, { .m_HasClear = true });
			},
			DemoNoExecute
		);

		render::AddPass
		(
			graph,
			"DebugOverlay", // nobody reads its result: culled
			[&](render::FrameGraphPassBuilder& builder)
			{
				const render::FrameGraphTexture debug = render::CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "DebugTex",
						.m_Width = 1280,
						.m_Height = 720,
					}
				);

				render::WriteColorAttachment(builder, debug, { .m_HasClear = true });
			},
			DemoNoExecute
		);

		render::AddPass
		(
			graph,
			"Screenshot",
			[&](render::FrameGraphPassBuilder& builder)
			{
				render::ReadbackTexture(builder, backbuffer);
				render::MarkSideEffect(builder);
			},
			DemoNoExecute
		);
	}

	render::FrameGraphDebugView MakeDemoFrameGraph()
	{
		render::FrameGraph graph;
		render::FrameGraphPool pool;
		render::ResetFrameGraph(graph);
		const render::FrameGraphTexture backbuffer = render::ImportTexture
		(
			graph,
			{
				.m_DebugName = "Backbuffer",
				.m_Width = 1280,
				.m_Height = 720,
			},
			false,
			0
		);

		render::MarkOutput(graph, backbuffer);
		DemoFrameGraphTextures textures{};
		textures.m_Backbuffer = backbuffer;
		AddDemoScenePasses(graph, textures);
		AddDemoPostPasses(graph, textures);

		render::CompileFrameGraph(graph, pool);

		return render::BuildDebugView(graph);
	}

	void SetFrameGraph(FrameGraphPanel& panel, const render::FrameGraphDebugView& view, bool live)
	{
		panel.m_View = view;
		panel.m_IsLive = live;
		panel.m_LivePlanHash = 0;
		FormatPanelTexts(panel);
		panel.m_Nodes.clear();
		panel.m_Sockets.clear();
		panel.m_Links.clear();
		panel.m_Frames.clear();
		core::ClearStringTable(panel.m_Names);
		++panel.m_GraphRevision;

		if (panel.m_GraphRevision == 0)
		{
			panel.m_GraphRevision = 1;
		}

		const render::FrameGraphDebugView& plan = panel.m_View;
		const std::vector<u32> textureByName = MapTexturesByName(panel);
		std::vector<ResourceSocket> resourceSockets;

		for (u32 passIndex = 0; passIndex < plan.m_Passes.size(); ++passIndex)
		{
			const render::FrameGraphDebugPass& pass = plan.m_Passes[passIndex];
			ui::NodeRow node = MakePassNode(panel, pass, passIndex);
			node.m_FirstSocket = static_cast<u32>(panel.m_Sockets.size());
			node.m_OutputCount = static_cast<u16>(pass.m_Writes.size());
			node.m_InputCount = static_cast<u16>(pass.m_Reads.size());

			for (const std::string& writtenName : pass.m_Writes)
			{
				AddPassSocket(panel, textureByName, passIndex, writtenName, true, resourceSockets);
			}

			for (const std::string& readName : pass.m_Reads)
			{
				AddPassSocket(panel, textureByName, passIndex, readName, false, resourceSockets);
			}

			panel.m_Nodes.push_back(node);
		}

		const u32 nameSlots = core::GetStringIDCount(panel.m_Names) + 1;

		for (const LinkPair& pair : FindLinkPairs(resourceSockets, nameSlots))
		{
			panel.m_Links.push_back(
			{
				.m_FromSocket = resourceSockets[pair.m_Writer].m_Socket,
				.m_ToSocket = resourceSockets[pair.m_Reader].m_Socket,
			});
		}

		AddMergedPassFrames(panel);
		panel.m_Canvas.m_IsFitPending = true;
		panel.m_Canvas.m_InitialMinZoom = 0.6f;
		panel.m_Options.m_ShowMinimap = false;
		panel.m_Options.m_EmptyHint = "No frame graph yet";
		panel.m_Options.m_IsReadOnly = true;
		panel.m_Options.m_AreSocketsResources = true;
	}

	// True when the canvas shows the same nodes and links for both: only sizes and formats may differ.
	static bool HaveSamePasses(const render::FrameGraphDebugView& a, const render::FrameGraphDebugView& b)
	{
		return std::ranges::equal
		(
			a.m_Passes,
			b.m_Passes,
			[](const render::FrameGraphDebugPass& x, const render::FrameGraphDebugPass& y)
			{
				return x.m_Name == y.m_Name && x.m_Writes == y.m_Writes && x.m_Reads == y.m_Reads;
			}
		);
	}

	bool RefreshLiveFrameGraph(FrameGraphPanel& panel, const render::FrameGraph& graph)
	{
		if (graph.m_Passes.empty())
		{
			return false;
		}

		const u64 planHash = render::HashFrameGraphPlan(graph);

		if (panel.m_IsLive && panel.m_LivePlanHash == planHash)
		{
			return false;
		}

		const render::FrameGraphDebugView view = render::BuildDebugView(graph);
		const bool isSameGraph = panel.m_IsLive && HaveSamePasses(panel.m_View, view);
		const bool isFitPending = panel.m_Canvas.m_IsFitPending || !isSameGraph;
		SetFrameGraph(panel, view, true);
		panel.m_Canvas.m_IsFitPending = isFitPending; // a new picture size leaves the user's zoom and pan alone
		panel.m_LivePlanHash = planHash;

		return true;
	}

	static void DrawFrameGraphDiagnostics(const FrameGraphPanel& panel)
	{
		ImGui::TextColored
		(
			ImGui::ColorConvertU32ToFloat4(ui::ThemeColor(ui::ColorRole::STATUS_ERROR)),
			"Frame graph diagnostics (%zu):",
			panel.m_View.m_Diagnostics.size()
		);

		for (const render::FrameGraphDebugDiagnostic& diagnostic : panel.m_View.m_Diagnostics)
		{
			const bool hasPassName = !diagnostic.m_PassName.empty();
			const bool hasTextureName = !diagnostic.m_TextureName.empty();
			ImGui::Bullet(); // BulletText does not wrap

			if (hasPassName && hasTextureName)
			{
				ImGui::TextWrapped
				(
					"%s (%s): %s",
					diagnostic.m_PassName.c_str(),
					diagnostic.m_TextureName.c_str(),
					diagnostic.m_Message.c_str()
				);
			}
			else if (hasPassName)
			{
				ImGui::TextWrapped("%s: %s", diagnostic.m_PassName.c_str(), diagnostic.m_Message.c_str());
			}
			else
			{
				ImGui::TextWrapped("%s", diagnostic.m_Message.c_str());
			}
		}
	}

	static void DrawLifetimeBar(const render::FrameGraphDebugTexture& r, i32 groupCount)
	{
		const ImVec2 barOrigin = ImGui::GetCursorScreenPos();
		const f32 barHeight = ImGui::GetTextLineHeight();
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			barOrigin,
			ImVec2(barOrigin.x + LifetimeBarWidth(), barOrigin.y + barHeight),
			ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND),
			ui::Scaled(LIFETIME_BAR_ROUNDING)
		);

		if (r.m_FirstCompiledPass >= 0)
		{
			const f32 groupWidth = LifetimeBarWidth() / static_cast<f32>(groupCount);
			drawList->AddRectFilled
			(
				ImVec2(barOrigin.x + groupWidth * static_cast<f32>(r.m_FirstCompiledPass), barOrigin.y),
				ImVec2
				(
					barOrigin.x + groupWidth * static_cast<f32>(std::min(r.m_LastCompiledPass + 1, groupCount)),
					barOrigin.y + barHeight
				),
				r.m_IsImported ? ui::ThemeColor(ui::ColorRole::ACCENT)
					: ui::ThemeColor(ui::ColorRole::STATUS_OK),
				ui::Scaled(LIFETIME_BAR_ROUNDING)
			);
		}

		ImGui::Dummy(ImVec2(LifetimeBarWidth(), barHeight));
	}

	// One row of the resource table: size, format, bytes, lifetime bar, pool slot and the textures sharing the slot.
	static void DrawFrameGraphResourceRow(
		const render::FrameGraphDebugTexture& r,
		const FrameGraphTextureText& text,
		i32 groupCount
	)
	{
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		ImGui::TextUnformatted(r.m_Name.c_str());

		if (r.m_IsImported)
		{
			ImGui::SameLine();
			ImGui::TextDisabled("imported%s", r.m_IsOutput ? ", output" : "");
		}

		ImGui::TableSetColumnIndex(1);
		ImGui::Text("%u x %u", r.m_Width, r.m_Height);
		ImGui::TableSetColumnIndex(2);
		ImGui::TextUnformatted(render::TextureFormatName(r.m_Format));
		ImGui::TableSetColumnIndex(3);
		ImGui::TextUnformatted(text.m_Bytes.c_str());
		ImGui::TableSetColumnIndex(4);
		DrawLifetimeBar(r, groupCount);
		ImGui::TableSetColumnIndex(5);

		if (r.m_PoolSlot >= 0)
		{
			ImGui::Text("%d", r.m_PoolSlot);
		}
		else
		{
			ImGui::TextDisabled("-");
		}

		ImGui::TableSetColumnIndex(6);
		ImGui::TextUnformatted(text.m_SharesSlotWith.c_str());
	}

	// The room the closed header of the buffers takes under the table; 0 when the plan has none.
	static f32 BufferSectionHeight(const FrameGraphPanel& panel)
	{
		const bool hasBufferSection = !panel.m_View.m_Buffers.empty() || !panel.m_View.m_Barriers.empty();

		return hasBufferSection ? ImGui::GetFrameHeightWithSpacing() : 0.0f;
	}

	static void DrawFrameGraphResourceTable(const FrameGraphPanel& panel)
	{
		// Every column is as wide as its texts; what does not fit in a narrow dock is reached by scrolling to the side. The
		// header of the buffers stays in view under the table, or below it in a dock too low for both.
		const f32 freeHeight = ImGui::GetContentRegionAvail().y - BufferSectionHeight(panel);
		const f32 height = std::max(freeHeight, ui::Scaled(TABLE_MIN_HEIGHT));

		if (ImGui::BeginTable
			(
				RESOURCE_TABLE,
				7,
				ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV |
					ImGuiTableFlags_SizingFixedFit,
				ImVec2(0.0f, height)
			))
		{
			ImGui::TableSetupColumn("Texture");
			ImGui::TableSetupColumn("Size");
			ImGui::TableSetupColumn("Format");
			ImGui::TableSetupColumn("Bytes");
			ImGui::TableSetupColumn("Lifetime (render passes)");
			ImGui::TableSetupColumn("Slot");
			ImGui::TableSetupColumn("Shares slot with");
			ImGui::TableHeadersRow();
			const i32 groupCount = static_cast<i32>(std::max<std::size_t>(panel.m_View.m_CompiledPasses.size(), 1));
			const std::size_t textureCount = panel.m_View.m_Textures.size();

			for (std::size_t i = 0; i < textureCount; ++i)
			{
				DrawFrameGraphResourceRow(panel.m_View.m_Textures[i], panel.m_TextureTexts[i], groupCount);
			}

			ImGui::EndTable();
		}
	}

	static void DrawFrameGraphBuffers(const FrameGraphPanel& panel)
	{
		bool areBuffersOpen = false;

		const bool hasBuffers = !panel.m_View.m_Buffers.empty();
		const bool hasBarriers = !panel.m_View.m_Barriers.empty();

		if (hasBuffers || hasBarriers)
		{
			areBuffersOpen = ImGui::CollapsingHeader("Buffers and barriers");
			ui::RecordWidget(panel.m_Widgets, "FrameGraphPanel/CollapsingHeader/Buffers and barriers");
			ui::ItemTooltip("Show the buffers with the passes that use them, and the barriers between passes.");
		}

		if (areBuffersOpen)
		{
			for (std::size_t i = 0; i < panel.m_View.m_Buffers.size(); ++i)
			{
				const render::FrameGraphDebugBuffer& b = panel.m_View.m_Buffers[i];
				ImGui::Text
				(
					"%-14s %s  passes %d..%d%s",
					b.m_Name.c_str(),
					panel.m_BufferSizeTexts[i].c_str(),
					b.m_FirstCompiledPass,
					b.m_LastCompiledPass,
					b.m_HasContent ? "  (has content)" : ""
				);
			}

			ImGui::Separator();

			for (const render::FrameGraphDebugBarrier& barrier : panel.m_View.m_Barriers)
			{
				ImGui::Text
				(
					"%s %s: pass %u -> %u (%s)",
					barrier.m_IsBuffer ? "buffer " : "texture",
					barrier.m_ResourceName.c_str(),
					barrier.m_FromCompiledPass,
					barrier.m_ToCompiledPass,
					render::HazardName(barrier.m_Hazard)
				);
			}
		}
	}

	void DrawFrameGraphPanel(FrameGraphPanel& panel)
	{
		if (!ImGui::Begin("Frame Graph"))
		{
			ImGui::End();

			return;
		}

		ImGui::TextDisabled("%s", panel.m_IsLive ? "live renderer" : "demo frame");
		// The gap is not part of the text: a wrapped line would start left of the first one.
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * SUMMARY_GAP_SPACINGS);
		ImGui::TextWrapped("%s", panel.m_SummaryText.c_str());

		if (!panel.m_View.m_Diagnostics.empty())
		{
			DrawFrameGraphDiagnostics(panel);
		}

		const f32 panelHeight = ImGui::GetContentRegionAvail().y;
		const f32 lowestTable = ui::Scaled(TABLE_MIN_HEIGHT) + BufferSectionHeight(panel);
		const f32 tableHeight = std::max(lowestTable, panelHeight * 0.38f);
		const f32 canvasHeight = std::max(panelHeight - tableHeight - ui::Scaled(TABLE_GAP), ui::Scaled(CANVAS_MIN_HEIGHT));

		ImGui::BeginChild
		(
			"##fg_canvas",
			ImVec2(0, canvasHeight),
			ImGuiChildFlags_None,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
		);

		const ui::GraphView graph{ .m_Nodes = std::span<const ui::NodeRow>(panel.m_Nodes),
								   .m_Sockets = std::span<const ui::SocketRow>(panel.m_Sockets),
								   .m_Links = std::span<const ui::LinkRow>(panel.m_Links),
								   .m_Frames = std::span<const ui::FrameRow>(panel.m_Frames),
								   .m_TypeCompatibility = {},
								   .m_TypeCount = 0,
								   .m_Revision = panel.m_GraphRevision };

		// read only: the events are ignored
		ui::DrawCanvas(panel.m_Canvas, graph, panel.m_Options, panel.m_Events);

		ImGui::EndChild();
		ui::RecordWidget(panel.m_Widgets, "FrameGraphPanel/BeginChild/##fg_canvas");

		DrawFrameGraphResourceTable(panel);

		DrawFrameGraphBuffers(panel);

		ImGui::End();
	}
} // namespace editor
