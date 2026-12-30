// Source/Editor/NodeSearch.cpp
// The add-node search popup, and the query field and result list it shares with the command palette.

#include <algorithm>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/MockNodeTypes.h"
#include "Editor/NodeClipboard.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/FingerScroll.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	constexpr f32 SEARCH_MOUSE_OFFSET = 8.0f; // the add-node search opens this far right of and below the pointer
	constexpr f32 SEARCH_CATEGORY_MARGIN = 6.0f; // right of a search row's category name
	constexpr f32 SEARCH_WIDTH = 340.0f; // the add-node search popup, pixels at UI scale 1
	constexpr u32 SEARCH_VISIBLE_ROWS = 10;
	constexpr f32 SEARCH_SWATCH_LEFT = 6.0f; // the add-node search row's colour square
	constexpr f32 SEARCH_SWATCH_SIDE = 10.0f;
	constexpr f32 SEARCH_ROW_TEXT_X = 26.0f;

	// ---------------------------------------------------------------------------------------------------------------------
	// The add-node search popup

	static void ResolveSearchLink
	(
		const editor::Workspace& workspace,
		const ui::GraphView& view,
		bool filterByLink,
		u32& linkType,
		ui::SocketType& linkDisplayType,
		bool& fromOutput
	)
	{
		if (!filterByLink)
		{
			return;
		}

		linkType = ui::SocketTypeIDOf(view.m_Sockets[workspace.m_SearchFromSocket]);
		linkDisplayType = view.m_Sockets[workspace.m_SearchFromSocket].m_Type;

		for (const ui::NodeRow& node : view.m_Nodes)
		{
			if (workspace.m_SearchFromSocket >= node.m_FirstSocket &&
				workspace.m_SearchFromSocket < node.m_FirstSocket + node.m_OutputCount + node.m_InputCount)
			{
				fromOutput = (workspace.m_SearchFromSocket - node.m_FirstSocket) < node.m_OutputCount;
			}
		}
	}

	static void CollectSearchHits
	(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		bool filterByLink,
		u32 linkType,
		bool fromOutput,
		const std::vector<editor::NodeType>& nodeTypes,
		std::vector<u32>& hits
	)
	{
		for (u32 i = 0; i < nodeTypes.size(); ++i)
		{
			const bool matchesQuery = editor::TypeMatches(nodeTypes[i], workspace.m_SearchQuery);

			if (!matchesQuery)
			{
				continue;
			}

			bool acceptsLink = !filterByLink;

			if (!acceptsLink)
			{
				acceptsLink = TypeAcceptsLink(nodeTypes[i], linkType, fromOutput, view);
			}

			if (acceptsLink)
			{
				hits.push_back(i);
			}
		}

		workspace.m_SearchIndex = hits.empty()
			? 0
			: std::clamp(workspace.m_SearchIndex, 0, static_cast<i32>(hits.size()) - 1);
	}

	static void PlaceSearchWindow(const editor::Workspace& workspace, const ImVec2& mouse)
	{
		if (workspace.m_WasSearchJustOpened)
		{
			const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
			const bool mouseKnown = ImGui::IsMousePosValid(&mouse); // headless runs have no mouse position
			ImVec2 position = mainViewport->WorkPos;

			if (mouseKnown)
			{
				position = ImVec2(mouse.x + ui::Scaled(SEARCH_MOUSE_OFFSET), mouse.y + ui::Scaled(SEARCH_MOUSE_OFFSET));
			}
			else
			{
				position.x += mainViewport->WorkSize.x * 0.42f;
				position.y += mainViewport->WorkSize.y * 0.25f;
			}

			ImGui::SetNextWindowPos(position);
		}
	}

	static void DrawSearchHeading(bool filterByLink, ui::SocketType linkDisplayType, bool fromOutput)
	{
		ImGui::PushFont(ui::GetFonts().m_Bold, editor::HEADING_FONT_SIZE);

		if (filterByLink)
		{
			ImGui::TextColored
			(
				editor::ToImVec4(ui::SocketColor(linkDisplayType)),
				"Add node  (%s %s)",
				ui::SocketTypeName(linkDisplayType),
				fromOutput ? "output" : "input"
			);
		}
		else
		{
			ImGui::TextUnformatted("Add node");
		}

		ImGui::PopFont();
	}

	static int KeepQueryText(ImGuiInputTextCallbackData*)
	{
		return 0;
	}

	// True when the selected result may have moved out of the list: just opened or a new query.
	static bool DrawSearchInput(editor::Workspace& workspace)
	{
		bool isSelectionMoved = workspace.m_WasSearchJustOpened;

		const bool isFieldLeft = editor::IsQueryFieldLeft();

		if (workspace.m_WasSearchJustOpened || isFieldLeft)
		{
			ImGui::SetKeyboardFocusHere();
		}

		ImGui::SetNextItemWidth(-1.0f);

		if (editor::DrawQueryInput("##q", "Type to search...", workspace.m_SearchQuery, sizeof(workspace.m_SearchQuery)))
		{
			workspace.m_SearchIndex = 0;
			isSelectionMoved = true;
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InputTextWithHint/##q");
		ui::ItemTooltip("Type part of a node's name, category or description. Up and Down choose, Enter adds, Escape "
						"closes.");

		return isSelectionMoved;
	}

	static void DrawSearchRow
	(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		const std::vector<u32>& hits,
		u32 row,
		i32& chosen
	)
	{
		const editor::NodeType& nodeType = nodeTypes[hits[row]];
		ImGui::PushID(static_cast<int>(row));
		const ImVec2 origin = ImGui::GetCursorScreenPos();

		if (ImGui::Selectable
		(
			"##hit",
			static_cast<i32>(row) == workspace.m_SearchIndex,
			ImGuiSelectableFlags_None,
			ImVec2(0.0f, ui::Scaled(editor::ROW_HEIGHT - 2.0f))
		))
		{
			chosen = static_cast<i32>(row);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Selectable/##hit");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Selectable/##hit/%s", nodeType.m_Name);
		ui::ItemTooltip(nodeType.m_Description);
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const f32 centerY = origin.y + ui::Scaled(editor::ROW_HEIGHT - 2.0f) * 0.5f;
		const f32 swatchLeft = origin.x + ui::Scaled(SEARCH_SWATCH_LEFT);
		editor::DrawCategorySwatch(drawList, swatchLeft, centerY, ui::Scaled(SEARCH_SWATCH_SIDE), nodeType.m_Category);

		drawList->AddText
		(
			ImVec2(origin.x + ui::Scaled(SEARCH_ROW_TEXT_X), centerY - ImGui::GetFontSize() * 0.5f),
			ui::ThemeColor(ui::ColorRole::TEXT),
			nodeType.m_Name
		);

		const char* cat = ui::NodeCategoryName(nodeType.m_Category);
		drawList->AddText
		(
			ImVec2
			(
				origin.x + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(cat).x - ui::Scaled(SEARCH_CATEGORY_MARGIN),
				centerY - ImGui::GetFontSize() * 0.5f
			),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			cat
		);

		ImGui::PopID();
	}

	static void DrawSearchResults
	(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		const std::vector<u32>& hits,
		bool isSelectionMoved,
		i32& chosen
	)
	{
		if (hits.empty())
		{
			ImGui::TextDisabled("No matching node");

			return;
		}

		editor::BeginResultList("##search_results", ui::Scaled(editor::ROW_HEIGHT - 2.0f), hits.size(), SEARCH_VISIBLE_ROWS);

		for (u32 row = 0; row < hits.size(); ++row)
		{
			DrawSearchRow(workspace, nodeTypes, hits, row, chosen);

			if (isSelectionMoved && static_cast<i32>(row) == workspace.m_SearchIndex)
			{
				ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
			}
		}

		if (ui::IsFingerSwipeOverWindow())
		{
			chosen = -1;
		}

		ImGui::EndChild();
	}

	static void AddSearchedNode
	(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		const std::vector<u32>& hits,
		i32 chosen,
		bool filterByLink,
		bool fromOutput
	)
	{
		const u32 nodeTypeIndex = hits[static_cast<u32>(chosen)];
		ui::Vec2 position = workspace.m_SearchWorldPosition;
		position.y -= 20.0f;

		if (filterByLink && !fromOutput)
		{
			position.x -= ui::NODE_WIDTH;
		}

		position = editor::ChooseFreePosition(position, workspace.m_Document->View().m_Nodes);

		const u32 node = workspace.m_Document->AddLinkedNode(nodeTypeIndex, position, workspace.m_SearchFromSocket);

		SelectOnly(workspace, node);
		editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Added %s", nodeTypes[nodeTypeIndex].m_Name);
	}
} // namespace

namespace editor
{
	void OpenSearch(editor::Workspace& workspace, ui::Vec2 worldPosition, u32 fromSocket)
	{
		workspace.m_IsSearchOpen = true;
		workspace.m_WasSearchJustOpened = true;
		workspace.m_SearchQuery[0] = '\0';
		workspace.m_SearchIndex = 0;
		workspace.m_SearchWorldPosition = worldPosition;
		workspace.m_SearchFromSocket = fromSocket;
		workspace.m_SearchRevision = workspace.m_Document->Revision();
	}

	// Moves the current window back inside the display's usable area. Call right after Begin.
	void KeepWindowInWorkArea()
	{
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 size = ImGui::GetWindowSize();
		const ImVec2 position = ImGui::GetWindowPos();
		const f32 lastX = viewport->WorkPos.x + std::max(viewport->WorkSize.x - size.x, 0.0f);
		const f32 lastY = viewport->WorkPos.y + std::max(viewport->WorkSize.y - size.y, 0.0f);
		const ImVec2 inside
		(
			std::clamp(position.x, viewport->WorkPos.x, lastX),
			std::clamp(position.y, viewport->WorkPos.y, lastY)
		);

		const bool isOutside = inside.x != position.x || inside.y != position.y;

		if (isOutside)
		{
			ImGui::SetWindowPos(inside);
		}
	}

	// The text field above a list of results; true when the text changed. It keeps the keyboard after Enter, Tab and an arrow
	// key: an Enter that chooses nothing, or a Down that chooses a result, would otherwise leave the next letters to the
	// canvas under the pointer, where X deletes the selection.
	bool DrawQueryInput(const char* label, const char* hint, char* query, std::size_t capacity)
	{
		ImGuiIO& io = ImGui::GetIO();
		const bool wasKeptActive = io.ConfigInputTextEnterKeepActive;
		io.ConfigInputTextEnterKeepActive = true;
		// The history flag claims Up and Down and the completion flag claims Tab: these keys would otherwise move the
		// keyboard to the list. The caller reads the arrows.
		const ImGuiInputTextFlags claimedKeys = ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackCompletion;
		const bool isChanged = ImGui::InputTextWithHint(label, hint, query, capacity, claimedKeys, KeepQueryText);

		// the completion claims Tab without Shift only
		if (ImGui::IsItemActive())
		{
			ImGui::Shortcut(ImGuiMod_Shift | ImGuiKey_Tab, ImGuiInputFlags_Repeat, ImGui::GetItemID());
		}

		io.ConfigInputTextEnterKeepActive = wasKeptActive;

		return isChanged;
	}

	// A click on another part of the popup lets go of its field, and the canvas under the pointer would take the next
	// letters: X would delete the selection.
	bool IsQueryFieldLeft()
	{
		const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
		const bool isItemActive = ImGui::IsAnyItemActive();
		const bool isMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);

		return isFocused && !isItemActive && !isMouseDown;
	}

	// The Enter of the main keys or of the number pad, without its repeats.
	bool IsEnterKeyPressed()
	{
		const bool isMainPressed = ImGui::IsKeyPressed(ImGuiKey_Enter, false);
		const bool isKeypadPressed = ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);

		return isMainPressed || isKeypadPressed;
	}

	// Moves the chosen row of a result list with Up and Down; true when a key was pressed.
	bool MoveChoiceWithArrowKeys(i32& choice, size_t hitCount)
	{
		const bool isDownPressed = ImGui::IsKeyPressed(ImGuiKey_DownArrow);
		const bool isUpPressed = ImGui::IsKeyPressed(ImGuiKey_UpArrow);

		if (isDownPressed)
		{
			choice = std::min(choice + 1, static_cast<i32>(hitCount) - 1);
		}

		if (isUpPressed)
		{
			choice = std::max(choice - 1, 0);
		}

		return isDownPressed || isUpPressed;
	}

	// Opens the scrolling result list of the node search and the command palette, at most `visibleRows` rows high.
	// End it with ImGui::EndChild.
	void BeginResultList(const char* id, f32 rowHeight, size_t rowCount, u32 visibleRows)
	{
		const u32 shownRows = static_cast<u32>(std::min(rowCount, static_cast<size_t>(visibleRows)));
		const f32 spacing = ImGui::GetStyle().ItemSpacing.y;
		ImGui::BeginChild(id, ImVec2(0.0f, static_cast<f32>(shownRows) * (rowHeight + spacing) - spacing));
	}

	void DrawSearchPopup(editor::Workspace& workspace)
	{
		if (!workspace.m_IsSearchOpen)
		{
			return;
		}

		// A socket is named by its place in the view: after another change it can be a different socket.
		const bool isSocketStale =
			workspace.m_SearchFromSocket != ui::INVALID_INDEX && workspace.m_SearchRevision != workspace.m_Document->Revision();

		if (isSocketStale)
		{
			workspace.m_IsSearchOpen = false;

			return;
		}

		const ui::GraphView view = workspace.m_Document->View();
		bool fromOutput = true;
		u32 linkType = static_cast<u32>(ui::SocketType::FLOAT); // the document's type id
		ui::SocketType linkDisplayType = ui::SocketType::FLOAT; // its colour and name
		const std::size_t viewSocketCount = view.m_Sockets.size();
		const bool filterByLink =
			workspace.m_SearchFromSocket != ui::INVALID_INDEX && workspace.m_SearchFromSocket < viewSocketCount;

		ResolveSearchLink(workspace, view, filterByLink, linkType, linkDisplayType, fromOutput);

		const std::vector<editor::NodeType>& nodeTypes = workspace.m_Document->NodeTypes();
		std::vector<u32>& hits = workspace.m_SearchHits;
		hits.clear();

		const ImVec2 mouse = ImGui::GetIO().MousePos;

		PlaceSearchWindow(workspace, mouse);

		ImGui::SetNextWindowSize(ImVec2(std::min(ui::Scaled(SEARCH_WIDTH), ImGui::GetMainViewport()->WorkSize.x), 0.0f));
		ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImGui::GetMainViewport()->WorkSize);
		PushScaledWindowPadding(8.0f, 8.0f);
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
		bool keepOpen = true;

		if (ImGui::Begin("##add_node_search", &keepOpen, flags))
		{
			KeepWindowInWorkArea();
			DrawSearchHeading(filterByLink, linkDisplayType, fromOutput);

			const bool isQueryNew = DrawSearchInput(workspace);
			// after the field: Enter may come in the frame of the last typed letters
			CollectSearchHits(workspace, view, filterByLink, linkType, fromOutput, nodeTypes, hits);
			const bool isChoiceMoved = MoveChoiceWithArrowKeys(workspace.m_SearchIndex, hits.size());
			const bool isSelectionMoved = isQueryNew || isChoiceMoved;

			i32 chosen = -1;
			DrawSearchResults(workspace, nodeTypes, hits, isSelectionMoved, chosen);

			// the Enter that chose the menu item which opened the popup is still down in this frame, and may repeat after it
			const bool isEnterPressed = !workspace.m_WasSearchJustOpened && IsEnterKeyPressed();
			const bool hasHits = !hits.empty();

			if (isEnterPressed && hasHits)
			{
				chosen = workspace.m_SearchIndex;
			}

			if (chosen >= 0)
			{
				AddSearchedNode(workspace, nodeTypes, hits, chosen, filterByLink, fromOutput);
				keepOpen = false;
			}

			if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			{
				keepOpen = false;
			}

			const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

			if (!workspace.m_WasSearchJustOpened && !isFocused)
			{
				keepOpen = false;
			}
		}

		ImGui::End();
		ImGui::PopStyleVar();
		workspace.m_WasSearchJustOpened = false;
		workspace.m_IsSearchOpen = keepOpen;
	}
} // namespace editor
