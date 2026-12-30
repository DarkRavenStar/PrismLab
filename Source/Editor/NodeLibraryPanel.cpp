// Source/Editor/NodeLibraryPanel.cpp
// The Library panel: the node types by category, with a search field; a row is clicked or dragged to add its node.

#include <cstdio>
#include <iterator>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/MockNodeTypes.h"
#include "Editor/NodeClipboard.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	constexpr std::size_t LIBRARY_TOOLTIP_CAPACITY = 512;
	// room for every ui::NodeCategory value in the library's per-category counts
	constexpr u32 LIBRARY_CATEGORY_SLOTS = static_cast<u32>(ui::NodeCategory::COUNT);
	constexpr f32 CATEGORY_SWATCH_SIDE = 12.0f; // the library's category header colour square
	constexpr f32 CATEGORY_SWATCH_GAP = 7.0f; // between the arrow and the square, and between the square and the name
	constexpr f32 LIBRARY_ROW_TEXT_X = 12.0f;
	constexpr f32 LIBRARY_DOT_EDGE = 10.0f; // output socket dots: distance of the first from the row's right edge
	constexpr f32 LIBRARY_DOT_STEP = 11.0f;
	constexpr f32 LIBRARY_DOT_RADIUS = 3.5f;
	constexpr f32 LIBRARY_DOT_TEXT_GAP = 6.0f; // space kept between the end of a node name and its leftmost output dot

	// One filter pass over the types counts every category (`filter` null: no filter).
	void CountLibraryCategories
	(
		const std::vector<editor::NodeType>& nodeTypes,
		const char* filter,
		u32 (&counts)[LIBRARY_CATEGORY_SLOTS]
	)
	{
		for (const editor::NodeType& nodeType : nodeTypes)
		{
			const u32 slot = static_cast<u32>(nodeType.m_Category);

			if (slot >= LIBRARY_CATEGORY_SLOTS)
			{
				continue;
			}

			bool isListed = true;

			if (filter != nullptr)
			{
				isListed = editor::TypeMatches(nodeType, filter);
			}

			if (isListed)
			{
				++counts[slot];
			}
		}
	}

	// The tooltip of the library row just drawn; its 512-byte text is formatted only for the row under the pointer.
	void DrawLibraryTooltip(const editor::NodeType& nodeType)
	{
		if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			return;
		}

		char tooltip[LIBRARY_TOOLTIP_CAPACITY];
		std::snprintf
		(
			tooltip,
			sizeof(tooltip),
			"%s\nClick to add it at the centre of the graph view, or drag it onto the graph.",
			nodeType.m_Description
		);

		ui::ItemTooltip(tooltip);
	}

	static bool DrawLibraryCategoryHeader(editor::Workspace& workspace, ui::NodeCategory category, u32 count, bool isFiltering)
	{
		// A search has its own headers, so that the ones the user closed are closed again after it. The header itself has no
		// text: the square and the name are drawn over it, one after the other.
		char header[16];
		std::snprintf(header, sizeof(header), "###%s%d", isFiltering ? "found" : "cat", static_cast<int>(category));

		if (isFiltering)
		{
			ImGui::SetNextItemOpen(true, ImGuiCond_Always);
		}

		const bool isOpen = ImGui::TreeNodeEx
		(
			header,
			ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth
		);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/TreeNodeEx/(dynamic)");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/TreeNodeEx/%s", ui::NodeCategoryName(category));

		const ImGuiStyle& style = ImGui::GetStyle();
		const ImVec2 itemMin = ImGui::GetItemRectMin();
		const ImVec2 itemMax = ImGui::GetItemRectMax();
		const f32 midY = (itemMin.y + itemMax.y) * 0.5f;
		const f32 arrowRight = itemMin.x + style.FramePadding.x + ImGui::GetFontSize(); // the arrow is one letter height wide
		const f32 swatchLeft = arrowRight + ui::Scaled(CATEGORY_SWATCH_GAP);
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		editor::DrawCategorySwatch(drawList, swatchLeft, midY, ui::Scaled(CATEGORY_SWATCH_SIDE), category);

		char title[64];
		std::snprintf(title, sizeof(title), "%s  (%u)", ui::NodeCategoryName(category), count);
		const f32 titleLeft = swatchLeft + ui::Scaled(CATEGORY_SWATCH_SIDE + CATEGORY_SWATCH_GAP);
		const f32 titleRight = itemMax.x - style.FramePadding.x;
		const f32 halfFont = ImGui::GetFontSize() * 0.5f;
		ImGui::RenderTextEllipsis
		(
			drawList,
			ImVec2(titleLeft, midY - halfFont),
			ImVec2(titleRight, midY + halfFont),
			titleRight,
			title,
			nullptr,
			nullptr
		);

		ui::ItemTooltip("Show or hide the nodes of this category; while a search is typed, matching categories stay open.");

		return isOpen;
	}

	static void DrawLibraryRow(editor::Workspace& workspace, const editor::NodeType& nodeType, u32 i)
	{
		ImGui::PushID(static_cast<int>(i));
		const ImVec2 rowMin = ImGui::GetCursorScreenPos();
		const f32 rowWidth = ImGui::GetContentRegionAvail().x;

		if (ImGui::Selectable("##kind", false, ImGuiSelectableFlags_None, ImVec2(0.0f, ui::Scaled(editor::ROW_HEIGHT - 2.0f))))
		{
			const ui::Vec2 position =
				editor::ChooseFreePosition(workspace.m_GraphCenterWorld, workspace.m_Document->View().m_Nodes);

			const u32 node = workspace.m_Document->AddNode(i, position);

			SelectOnly(workspace, node);
			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Added %s", nodeType.m_Name);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Selectable/##kind");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Selectable/##kind/%s", nodeType.m_Name);

		if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
		{
			ImGui::SetDragDropPayload("NODE_TYPE", &i, sizeof(i));
			ImGui::TextUnformatted(nodeType.m_Name);
			ImGui::EndDragDropSource();
		}

		DrawLibraryTooltip(nodeType);
		ImDrawList* rowDrawList = ImGui::GetWindowDrawList();
		const f32 centerY = rowMin.y + ui::Scaled(editor::ROW_HEIGHT - 2.0f) * 0.5f;
		const f32 firstDotX = rowMin.x + rowWidth - ui::Scaled(LIBRARY_DOT_EDGE);
		const std::size_t outputCount = nodeType.m_Outputs.size();
		const f32 dotsLeftX = outputCount == 0
			? firstDotX
			: firstDotX - static_cast<f32>(outputCount - 1) * ui::Scaled(LIBRARY_DOT_STEP) - ui::Scaled(LIBRARY_DOT_RADIUS);

		// The name ends with "..." before the leftmost output dot, so a long name never runs under the dots.
		const f32 nameMaxX = dotsLeftX - ui::Scaled(LIBRARY_DOT_TEXT_GAP);
		const f32 halfFont = ImGui::GetFontSize() * 0.5f;
		ImGui::PushStyleColor(ImGuiCol_Text, ui::ThemeColor(ui::ColorRole::TEXT));
		ImGui::RenderTextEllipsis
		(
			rowDrawList,
			ImVec2(rowMin.x + ui::Scaled(LIBRARY_ROW_TEXT_X), centerY - halfFont),
			ImVec2(nameMaxX, centerY + halfFont),
			nameMaxX,
			nodeType.m_Name,
			nullptr,
			nullptr
		);

		ImGui::PopStyleColor();

		f32 dotX = firstDotX;

		for (std::size_t o = nodeType.m_Outputs.size(); o-- > 0;)
		{
			editor::DrawDot
			(
				rowDrawList,
				ImVec2(dotX, centerY),
				ui::Scaled(LIBRARY_DOT_RADIUS),
				ui::SocketColor(nodeType.m_Outputs[o].m_Type)
			);

			dotX -= ui::Scaled(LIBRARY_DOT_STEP);
		}

		ImGui::PopID();
	}

	// The rows of the node types of `category` that match the filter (when one is typed).
	void DrawLibraryCategoryRows
	(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		ui::NodeCategory category,
		bool isFiltering
	)
	{
		for (u32 i = 0; i < nodeTypes.size(); ++i)
		{
			const editor::NodeType& nodeType = nodeTypes[i];

			if (nodeType.m_Category != category)
			{
				continue;
			}

			bool isListed = true;

			if (isFiltering)
			{
				isListed = editor::TypeMatches(nodeType, workspace.m_LibraryFilter);
			}

			if (!isListed)
			{
				continue;
			}

			DrawLibraryRow(workspace, nodeType, i);
		}
	}
} // namespace

namespace editor
{
	void DrawLibrary(editor::Workspace& workspace)
	{
		if (!ImGui::Begin("Library"))
		{
			ImGui::End();

			return;
		}

		ImGui::SetNextItemWidth(-1.0f);
		ImGui::InputTextWithHint
		(
			"##library_filter",
			"Search nodes...",
			workspace.m_LibraryFilter,
			sizeof(workspace.m_LibraryFilter)
		);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InputTextWithHint/##library_filter");
		ui::ItemTooltip("List only the nodes whose name, category or description contains this text; letter case is ignored.");

		ImGui::Spacing();
		const std::vector<editor::NodeType>& nodeTypes = workspace.m_Document->NodeTypes();
		const bool isFiltering = workspace.m_LibraryFilter[0] != '\0';
		// LAYOUT is left out on purpose: only the Reroute has it, and it is not offered in the Library.
		static constexpr ui::NodeCategory CATEGORY_ORDER[] =
		{
			ui::NodeCategory::INPUT,
			ui::NodeCategory::TEXTURE,
			ui::NodeCategory::COLOR,
			ui::NodeCategory::VECTOR,
			ui::NodeCategory::SHADER,
			ui::NodeCategory::UTILITY,
			ui::NodeCategory::OUTPUT,
		};

		static_assert
		(
			std::size(CATEGORY_ORDER) + 1 == static_cast<std::size_t>(ui::NodeCategory::COUNT),
			"a new node category must be added to CATEGORY_ORDER or be left out on purpose, like LAYOUT"
		);

		ImGui::BeginChild("##library_list", ImVec2(0, 0), ImGuiChildFlags_None);

		u32 categoryCounts[LIBRARY_CATEGORY_SLOTS] = {};
		CountLibraryCategories(nodeTypes, isFiltering ? workspace.m_LibraryFilter : nullptr, categoryCounts);

		for (ui::NodeCategory category : CATEGORY_ORDER)
		{
			const u32 slot = static_cast<u32>(category);
			const u32 count = slot < LIBRARY_CATEGORY_SLOTS ? categoryCounts[slot] : 0u;

			if (count == 0)
			{
				continue;
			}

			const bool isOpen = DrawLibraryCategoryHeader(workspace, category, count, isFiltering);

			if (!isOpen)
			{
				continue;
			}

			DrawLibraryCategoryRows(workspace, nodeTypes, category, isFiltering);
			ImGui::TreePop();
		}

		ImGui::EndChild();
		ImGui::End();
	}
} // namespace editor
