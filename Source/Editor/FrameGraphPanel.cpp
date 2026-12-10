// Source/Editor/FrameGraphPanel.cpp
// Frame Graph panel: FrameGraphDebugView -> canvas rows, summary, resource table.
#include "Editor/FrameGraphPanel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	using namespace editor;

	constexpr f32 PASS_COLUMN_SPACING = 270.0f;
	constexpr f32 PASS_TOP = 40.0f;
	constexpr f32 PASS_ROW_SPACING = 215.0f;
	constexpr u32 PASSES_PER_ROW = 3;  // longer plans wrap onto a second row
	constexpr f32 TABLE_MIN_HEIGHT = 120.0f;
	constexpr f32 LIFETIME_BAR_WIDTH = 150.0f;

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

	const render::FrameGraphDebugTexture* FindDebugResource(
		const render::FrameGraphDebugView& view,
		const std::string& name
	)
	{
		for (const render::FrameGraphDebugTexture& resource : view.m_Textures)
		{
			if (resource.m_Name == name)
			{
				return &resource;
			}
		}

		return nullptr;
	}

	const char* StoreName(FrameGraphPanel& panel, const std::string& text)
	{
		panel.m_Names.push_back(text);

		return panel.m_Names.back().c_str();
	}

	// The header line, the byte sizes and the shared-slot lists of panel.m_View as text.
	void FormatPanelTexts(FrameGraphPanel& panel)
	{
		const render::FrameGraphStats& stats = panel.m_View.m_Stats;
		char summary[512];
		std::snprintf
		(
			summary,
			sizeof(summary),
			"   %u passes (%u culled, %u merged)   %u render, %u compute, %u transfer, %u copy   %u barriers   attachment "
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
		panel.m_TextureTexts.resize(panel.m_View.m_Textures.size());
		for (std::size_t i = 0; i < panel.m_View.m_Textures.size(); ++i)
		{
			const render::FrameGraphDebugTexture& resource = panel.m_View.m_Textures[i];
			FrameGraphTextureText& text = panel.m_TextureTexts[i];
			text.m_Bytes = FormatBytes(resource.m_Bytes);
			text.m_SharesSlotWith.clear();
			for (const std::string& other : resource.m_SharesSlotWith)
			{
				text.m_SharesSlotWith += (text.m_SharesSlotWith.empty() ? "" : ", ") + other;
			}
		}

		panel.m_BufferSizeTexts.resize(panel.m_View.m_Buffers.size());
		for (std::size_t i = 0; i < panel.m_View.m_Buffers.size(); ++i)
		{
			panel.m_BufferSizeTexts[i] = FormatBytes(panel.m_View.m_Buffers[i].m_Size);
		}
	}
}  // namespace

namespace editor
{
	render::FrameGraphDebugView MakeDemoFrameGraph()
	{
		using namespace render;
		FrameGraph graph;
		FrameGraphPool pool;
		ResetFrameGraph(graph);
		const auto noExecute = [](const FrameGraphPassContext&)
		{
		};

		const FrameGraphTexture backbuffer = ImportTexture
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

		MarkOutput(graph, backbuffer);
		FrameGraphTexture shadow{};
		FrameGraphTexture sceneColor{};
		FrameGraphTexture depth{};
		FrameGraphTexture bloom{};
		AddPass
		(
			graph,
			"ShadowMap",
			[&](FrameGraphPassBuilder& builder)
			{
				shadow = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "ShadowMap",
						.m_Width = 1024,
						.m_Height = 1024,
						.m_Format = TextureFormat::D32F,
					}
				);

				WriteDepthAttachment
				(
					builder,
					shadow,
					{
						.m_HasClear = true,
						.m_ClearValue = { 1.0f },
					}
				);
			},
			noExecute
		);

		AddPass
		(
			graph,
			"Forward",
			[&](FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, shadow);
				sceneColor = CreateTransientTexture
				(
					builder,
					{ .m_DebugName = "SceneColor",
					  .m_Width = 1280,
					  .m_Height = 720,
					  .m_Format = TextureFormat::RGBA16F }
				);

				depth = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "Depth",
						.m_Width = 1280,
						.m_Height = 720,
						.m_Format = TextureFormat::D32F,
					}
				);

				WriteColorAttachment(builder, sceneColor, { .m_HasClear = true });
				WriteDepthAttachment
				(
					builder,
					depth,
					{
						.m_HasClear = true,
						.m_ClearValue = { 1.0f },
					}
				);
			},
			noExecute
		);

		AddPass
		(
			graph,
			"Particles",
			[&](FrameGraphPassBuilder& builder)
			{
				WriteColorAttachment(builder, sceneColor, { .m_KeepsContents = true });
				WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
			},
			noExecute
		);

		AddPass
		(
			graph,
			"Bloom",
			[&](FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, sceneColor);
				bloom = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "BloomHalf",
						.m_Width = 640,
						.m_Height = 360,
						.m_Format = TextureFormat::RGBA16F,
					}
				);

				WriteColorAttachment(builder, bloom, { .m_HasClear = true });
			},
			noExecute
		);

		AddPass
		(
			graph,
			"Tonemap",
			[&](FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, sceneColor);
				SampleTexture(builder, bloom);
				WriteColorAttachment(builder, backbuffer, { .m_HasClear = true });
			},
			noExecute
		);

		AddPass
		(
			graph,
			"DebugOverlay",  // nobody reads its result: culled
			[&](FrameGraphPassBuilder& builder)
			{
				const FrameGraphTexture debug = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "DebugTex",
						.m_Width = 1280,
						.m_Height = 720,
					}
				);

				WriteColorAttachment(builder, debug, { .m_HasClear = true });
			},
			noExecute
		);

		AddPass
		(
			graph,
			"Screenshot",
			[&](FrameGraphPassBuilder& builder)
			{
				ReadbackTexture(builder, backbuffer);
				MarkSideEffect(builder);
			},
			noExecute
		);

		CompileFrameGraph(graph, pool);

		return BuildDebugView(graph);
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
		panel.m_Names.clear();
		const render::FrameGraphDebugView& plan = panel.m_View;
    // socket index of (pass, resource name, output?) for the links
		struct ResourceSocket
		{
			u32 m_Pass;
			std::string m_Name;
			bool m_IsOutput;
			u32 m_Socket;
		};
		std::vector<ResourceSocket> resourceSockets;
		for (u32 passIndex = 0; passIndex < plan.m_Passes.size(); ++passIndex)
		{
			const render::FrameGraphDebugPass& pass = plan.m_Passes[passIndex];
			ui::NodeRow node;
			node.m_Title = StoreName(panel, pass.m_Name);
			// Header colour by kind: render passes shader, compute vector (blue), transfer input, copy utility.
			switch (pass.m_Type)
			{
			case render::FrameGraphPassType::COPY:
				node.m_Category = ui::NodeCategory::UTILITY;
				break;
			case render::FrameGraphPassType::COMPUTE:
				node.m_Category = ui::NodeCategory::VECTOR;
				break;
			case render::FrameGraphPassType::TRANSFER:
				node.m_Category = ui::NodeCategory::INPUT;
				break;
			case render::FrameGraphPassType::RENDER:
				node.m_Category = ui::NodeCategory::SHADER;
				break;
			}

			node.m_Flags = (pass.m_IsCulled ? ui::NODE_BYPASSED : 0u);
			node.m_Position =
			{
				.x = static_cast<f32>(passIndex % PASSES_PER_ROW) * PASS_COLUMN_SPACING,
				.y = PASS_TOP + static_cast<f32>(passIndex / PASSES_PER_ROW) * PASS_ROW_SPACING,
			};

			node.m_FirstSocket = static_cast<u32>(panel.m_Sockets.size());
			node.m_OutputCount = static_cast<u16>(pass.m_Writes.size());
			node.m_InputCount = static_cast<u16>(pass.m_Reads.size());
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

			auto addSocket = [&](const std::string& name, bool output)
			{
				const render::FrameGraphDebugTexture* r = FindDebugResource(plan, name);
				ui::SocketRow row;
				row.m_Name = StoreName(panel, name);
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
											.m_Name = name,
											.m_IsOutput = output,
											.m_Socket = static_cast<u32>(panel.m_Sockets.size()) });

				panel.m_Sockets.push_back(row);
			};

			for (const std::string& writtenName : pass.m_Writes)
			{
				addSocket(writtenName, true);
			}

			for (const std::string& r : pass.m_Reads)
			{
				addSocket(r, false);
			}

			panel.m_Nodes.push_back(node);
		}

		// writer -> later readers of the same texture
		for (const ResourceSocket& writer : resourceSockets)
		{
			if (!writer.m_IsOutput)
			{
				continue;
			}

			for (const ResourceSocket& reader : resourceSockets)
			{
				if (!reader.m_IsOutput && reader.m_Pass > writer.m_Pass &&
					reader.m_Name == writer.m_Name)
				{
					bool hasLaterWriter = false;
					for (const ResourceSocket& candidate : resourceSockets)
					{
						if (candidate.m_IsOutput && candidate.m_Name == writer.m_Name &&
							candidate.m_Pass > writer.m_Pass && candidate.m_Pass < reader.m_Pass)
						{
							hasLaterWriter = true;
							break;
						}
					}

					if (!hasLaterWriter)
					{
						panel.m_Links.push_back({ .m_FromSocket = writer.m_Socket,
												  .m_ToSocket = reader.m_Socket });
					}
				}
			}
		}

		// a frame around the passes of every compiled render pass that holds more than one declared pass
		for (u32 groupIndex = 0; groupIndex < plan.m_CompiledPasses.size(); ++groupIndex)
		{
			const render::FrameGraphDebugCompiledPass& group = plan.m_CompiledPasses[groupIndex];
			if (group.m_PassNames.size() < 2)
			{
				continue;
			}

			f32 minX = 0.0f;
			f32 minY = 0.0f;
			f32 maxX = 0.0f;
			f32 maxY = 0.0f;
			u32 memberCount = 0;
			for (u32 passIndex = 0; passIndex < plan.m_Passes.size(); ++passIndex)
			{
				if (plan.m_Passes[passIndex].m_CompiledPass == static_cast<i32>(groupIndex))
				{
					const ui::NodeRow& node = panel.m_Nodes[passIndex];
					const f32 nodeWidth = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
					if (memberCount == 0)
					{
						minX = node.m_Position.x;
						minY = node.m_Position.y;
						maxX = node.m_Position.x + nodeWidth;
						maxY = node.m_Position.y;
					}
					else
					{
						minX = std::min(minX, node.m_Position.x);
						minY = std::min(minY, node.m_Position.y);
						maxX = std::max(maxX, node.m_Position.x + nodeWidth);
						maxY = std::max(maxY, node.m_Position.y);
					}

					++memberCount;
				}
			}

			if (memberCount == 0)
			{
				continue;
			}

			ui::FrameRow frame;
			frame.m_Title =
				StoreName(panel, "Render pass " + std::to_string(groupIndex) + " (merged)");

			frame.m_Position = { .x = minX - 24.0f, .y = minY - 60.0f };
			frame.m_Size = { .x = (maxX - minX) + 48.0f, .y = (maxY - minY) + 250.0f };
			frame.m_NestingDepth = static_cast<u8>(groupIndex % 3);
			panel.m_Frames.push_back(frame);
		}

		panel.m_Canvas.m_IsFitPending = true;
		panel.m_Canvas.m_InitialMinZoom = 0.6f;
		panel.m_Options.m_ShowMinimap = false;
		panel.m_Options.m_EmptyHint = "No frame graph yet";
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

		SetFrameGraph(panel, render::BuildDebugView(graph), true);
		panel.m_LivePlanHash = planHash;

		return true;
	}

	void DrawFrameGraphPanel(FrameGraphPanel& panel)
	{
		if (!ImGui::Begin("Frame Graph"))
		{
			ImGui::End();

			return;
		}

		ImGui::TextDisabled("%s", panel.m_IsLive ? "live renderer" : "demo frame");
		ImGui::SameLine();
		ImGui::TextUnformatted(panel.m_SummaryText.c_str());
		if (!panel.m_View.m_Diagnostics.empty())
		{
			ImGui::TextColored
			(
				ImVec4(1.0f, 0.42f, 0.42f, 1.0f),
				"Frame graph diagnostics (%zu):",
				panel.m_View.m_Diagnostics.size()
			);

			for (const render::FrameGraphDebugDiagnostic& diagnostic : panel.m_View.m_Diagnostics)
			{
				if (!diagnostic.m_PassName.empty() && !diagnostic.m_TextureName.empty())
				{
					ImGui::BulletText
					(
						"%s (%s): %s",
						diagnostic.m_PassName.c_str(),
						diagnostic.m_TextureName.c_str(),
						diagnostic.m_Message.c_str()
					);
				}
				else if (!diagnostic.m_PassName.empty())
				{
					ImGui::BulletText
					(
						"%s: %s",
						diagnostic.m_PassName.c_str(),
						diagnostic.m_Message.c_str()
					);
				}
				else
				{
					ImGui::BulletText("%s", diagnostic.m_Message.c_str());
				}
			}
		}

		const f32 tableHeight =
			std::max(TABLE_MIN_HEIGHT, ImGui::GetContentRegionAvail().y * 0.38f);

		ImGui::BeginChild
		(
			"##fg_canvas",
			ImVec2(0, ImGui::GetContentRegionAvail().y - tableHeight - 6.0f),
			ImGuiChildFlags_None,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
		);

		const ui::GraphView graph{ .m_Nodes = std::span<const ui::NodeRow>(panel.m_Nodes),
								   .m_Sockets = std::span<const ui::SocketRow>(panel.m_Sockets),
								   .m_Links = std::span<const ui::LinkRow>(panel.m_Links),
								   .m_Frames = std::span<const ui::FrameRow>(panel.m_Frames),
								   .m_TypeCompatibility = {},
								   .m_TypeCount = 0,
								   .m_Revision = 0 };

		// read only: the events are ignored
		ui::DrawCanvas(panel.m_Canvas, graph, panel.m_Options, panel.m_Events);

		ImGui::EndChild();

		if (ImGui::BeginTable
			(
				"##fg_resources",
				7,
				ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
					ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV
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
			const i32 groupCount =
				static_cast<i32>(std::max<std::size_t>(panel.m_View.m_CompiledPasses.size(), 1));

			for (std::size_t i = 0; i < panel.m_View.m_Textures.size(); ++i)
			{
				const render::FrameGraphDebugTexture& r = panel.m_View.m_Textures[i];
				const FrameGraphTextureText& text = panel.m_TextureTexts[i];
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
				const ImVec2 barOrigin = ImGui::GetCursorScreenPos();
				const f32 barHeight = ImGui::GetTextLineHeight();
				ImDrawList* drawList = ImGui::GetWindowDrawList();
				drawList->AddRectFilled
				(
					barOrigin,
					ImVec2(barOrigin.x + LIFETIME_BAR_WIDTH, barOrigin.y + barHeight),
					ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND),
					3.0f
				);

				if (r.m_FirstCompiledPass >= 0)
				{
					const f32 groupWidth = LIFETIME_BAR_WIDTH / static_cast<f32>(groupCount);
					drawList->AddRectFilled
					(
						ImVec2
						(
							barOrigin.x + groupWidth * static_cast<f32>(r.m_FirstCompiledPass),
							barOrigin.y
						),
						ImVec2
						(
							barOrigin.x + groupWidth * static_cast<f32>(r.m_LastCompiledPass + 1),
							barOrigin.y + barHeight
						),
						r.m_IsImported ? ui::ThemeColor(ui::ColorRole::ACCENT)
									   : ui::ThemeColor(ui::ColorRole::STATUS_OK),
						3.0f
					);
				}

				ImGui::Dummy(ImVec2(LIFETIME_BAR_WIDTH, barHeight));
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

			ImGui::EndTable();
		}

		bool areBuffersOpen = false;
		if (!panel.m_View.m_Buffers.empty() || !panel.m_View.m_Barriers.empty())
		{
			areBuffersOpen = ImGui::CollapsingHeader("Buffers and barriers");
			ui::ItemTooltip
			(
				"Show the buffers with the passes that use them, and the barriers between passes."
			);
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

		ImGui::End();
	}
} // namespace editor
