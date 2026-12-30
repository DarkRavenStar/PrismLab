// Source/Editor/ViewportPanel.cpp
// The Viewport panel: the renderer's picture or a placeholder sphere, and the input the renderer reads from it.

#include <algorithm>
#include <cmath>

#include "imgui.h"

#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/Theme.h"

namespace
{
	constexpr f32 VIEWPORT_ROUNDING = 6.0f; // the Viewport's background
	constexpr f32 PLACEHOLDER_FOOTER_X = 12.0f; // the placeholder's footer text, from the Viewport's left edge
	constexpr f32 PLACEHOLDER_FOOTER_Y = 24.0f; // and its top, from the Viewport's bottom edge
	constexpr f32 PLACEHOLDER_TEXT_GAP = 4.0f; // between the placeholder's sphere and the texts above and below it
	constexpr f32 PLACEHOLDER_MIN_RADIUS = 16.0f; // a smaller sphere is only a dot: it overlaps the texts instead
	constexpr f32 PLACEHOLDER_RADIUS_SHARE = 0.36f; // of the Viewport's smaller side, where the texts leave the room
	constexpr f32 VIEWPORT_TITLE_Y = 10.0f; // the title's top, from the Viewport's top edge

	static const char* DrawViewportImage
	(
		editor::Workspace& workspace,
		const editor::ViewportSlot& slot,
		ImDrawList* drawList,
		const ImVec2& origin,
		const ImVec2& available
	)
	{
		// letterbox: keep the aspect ratio, centre the image
		const f32 scale = std::min(available.x / static_cast<f32>(slot.m_Width), available.y / static_cast<f32>(slot.m_Height));

		const ImVec2 size(static_cast<f32>(slot.m_Width) * scale, static_cast<f32>(slot.m_Height) * scale);

		const ImVec2 imageOrigin(origin.x + (available.x - size.x) * 0.5f, origin.y + (available.y - size.y) * 0.5f);

		drawList->AddImage
		(
			ImTextureRef(static_cast<ImTextureID>(slot.m_TextureId)),
			imageOrigin,
			ImVec2(imageOrigin.x + size.x, imageOrigin.y + size.y)
		);

		return editor::ViewportPictureTitle
		(
			workspace.m_Document->Material(),
			slot.m_MaterialProgramState,
			slot.m_HasMaterialPipeline,
			slot.m_IsStressPicture
		);
	}

	static const char* ChoosePlaceholderBaseColor
	(
		editor::Workspace& workspace,
		const editor::ViewportSlot& slot,
		ui::ColorRGBA& baseColor
	)
	{
		const char* title = "no active node";

		const ui::GraphView view = workspace.m_Document->View();
		baseColor =
		{
			.r = 0.502f,
			.g = 0.502f,
			.b = 0.502f,
			.a = 1.0f,
		};

		for (const ui::NodeRow& node : view.m_Nodes)
		{
			if (node.m_Flags & ui::NODE_ACTIVE)
			{
				baseColor = node.m_PreviewColor;
				title = node.m_Title;
				break;
			}
		}

		if (const editor::MaterialResult* material = workspace.m_Document->Material())
		{
			// The material's own surface, evaluated by the CPU interpreter, until the renderer publishes a texture.
			auto encode = [](f32 discCenter)
			{
				return std::pow(std::clamp(discCenter, 0.0f, 1.0f), 1.0f / ui::DISPLAY_GAMMA);
			};

			baseColor =
			{
				.r = encode(material->m_BaseColor[0]),
				.g = encode(material->m_BaseColor[1]),
				.b = encode(material->m_BaseColor[2]),
				.a = 1.0f,
			};

			title = editor::MaterialGPUPreviewTitle(*material, slot.m_MaterialProgramState, slot.m_HasMaterialPipeline);
		}

		return title;
	}

	// The sphere keeps to the room between the title above it and the footer below it, which a low Viewport makes small.
	static void DrawPlaceholderSphere
	(
		const char* title,
		const char* footer,
		ImDrawList* drawList,
		const ImVec2& origin,
		const ImVec2& available,
		const ui::ColorRGBA& baseColor
	)
	{
		// In a narrow Viewport the footer takes more lines, upwards from the place of the first.
		const f32 textWidth = std::max(available.x - 2.0f * ui::Scaled(PLACEHOLDER_FOOTER_X), 1.0f);
		const f32 moreLinesHeight = ImGui::CalcTextSize(footer, nullptr, false, textWidth).y - ImGui::GetFontSize();
		const f32 footerTop = origin.y + available.y - ui::Scaled(PLACEHOLDER_FOOTER_Y) - moreLinesHeight;
		const f32 titleHeight = ImGui::CalcTextSize(title, nullptr, false, textWidth).y;
		const f32 roomTop = origin.y + ui::Scaled(VIEWPORT_TITLE_Y + PLACEHOLDER_TEXT_GAP) + titleHeight;
		const f32 roomBottom = footer[0] == '\0' ? origin.y + available.y : footerTop - ui::Scaled(PLACEHOLDER_TEXT_GAP);
		const f32 roomRadius = (roomBottom - roomTop) * 0.5f;
		const f32 smallestRadius = ui::Scaled(PLACEHOLDER_MIN_RADIUS);
		const f32 fullRadius = std::min(available.x, available.y) * PLACEHOLDER_RADIUS_SHARE;
		const f32 radius = std::max(std::min(fullRadius, std::max(roomRadius, smallestRadius)), 1.0f);
		const f32 middle = origin.y + available.y * 0.5f;
		// The middle of the Viewport, moved only as far as the texts ask for. Without room for a sphere that can be
		// recognised it stays in the middle, behind the texts.
		const bool hasRoom = roomRadius >= smallestRadius;
		const f32 centerY = hasRoom ? std::max(std::min(middle, roomBottom - radius), roomTop + radius) : middle;
		const ImVec2 center(origin.x + available.x * 0.5f, centerY);
		const u32 basePacked = ui::PackColor(baseColor);
		// Lit sphere from stacked discs: dark rim to bright core, drifting toward the light.
		constexpr int SPHERE_DISC_COUNT = 28;

		for (int i = 0; i < SPHERE_DISC_COUNT; ++i)
		{
			const f32 t = static_cast<f32>(i) / static_cast<f32>(SPHERE_DISC_COUNT - 1);
			const f32 discRadius = radius * (1.0f - t * 0.92f);
			const ImVec2 discCenter(center.x - radius * 0.28f * t, center.y - radius * 0.32f * t);

			const u32 color =
				ui::MixColors(ui::ScaleBrightness(basePacked, 0.35f), ui::MixColors(basePacked, ui::PACKED_WHITE, 0.55f), t);

			drawList->AddCircleFilled(discCenter, discRadius, color, 48);
		}

		drawList->AddCircle(center, radius, ui::WithAlpha(ui::PACKED_BLACK, 90), 64, 1.5f);
		drawList->AddText
		(
			ImGui::GetFont(),
			ImGui::GetFontSize(),
			ImVec2(origin.x + ui::Scaled(PLACEHOLDER_FOOTER_X), footerTop),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 150),
			footer,
			nullptr,
			textWidth
		);
	}

	static void DrawViewportOverlayText(const editor::ViewportSlot& slot, ImDrawList* drawList, const ImVec2& origin)
	{
		if (slot.m_OverlayText[0] != '\0')
		{
			const ImVec2 textSize = ImGui::CalcTextSize(slot.m_OverlayText);
			// below the title, whose text follows the UI scale as well
			const ImVec2 overlayOrigin(origin.x + ui::Scaled(10.0f), origin.y + ui::Scaled(30.0f));
			drawList->AddRectFilled
			(
				overlayOrigin,
				ImVec2(overlayOrigin.x + textSize.x + ui::Scaled(14.0f), overlayOrigin.y + textSize.y + ui::Scaled(10.0f)),
				ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
				ui::Scaled(4.0f)
			);

			drawList->AddText
			(
				ImVec2(overlayOrigin.x + ui::Scaled(7.0f), overlayOrigin.y + ui::Scaled(5.0f)),
				ui::ThemeColor(ui::ColorRole::TEXT),
				slot.m_OverlayText
			);
		}
	}

	static void UpdateViewportInput(editor::ViewportSlot& slot, const ImGuiIO& io, const ImVec2& origin)
	{
		editor::ViewportInput& inputs = slot.m_Input;
		const bool isHovered = ImGui::IsItemHovered();
		inputs.m_IsHovered = isHovered;
		inputs.m_IsFocused = ImGui::IsWindowFocused();
		inputs.m_MousePosition = ui::Vec2{ .x = io.MousePos.x - origin.x, .y = io.MousePos.y - origin.y };

		inputs.m_MouseDelta = ui::Vec2{ .x = io.MouseDelta.x, .y = io.MouseDelta.y };
		inputs.m_WheelNotches = isHovered ? io.MouseWheel : 0.0f;
		inputs.m_WasDoubleClicked = isHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

		constexpr int BUTTONS[3] =
		{
			ImGuiMouseButton_Left,
			ImGuiMouseButton_Right,
			ImGuiMouseButton_Middle,
		};

		for (int b = 0; b < 3; ++b)
		{
			inputs.m_WasButtonPressed[b] = isHovered && ImGui::IsMouseClicked(BUTTONS[b]);
			inputs.m_WasButtonReleased[b] = ImGui::IsMouseReleased(BUTTONS[b]);

			if (inputs.m_WasButtonPressed[b])
			{
				inputs.m_IsButtonDown[b] = true;
			}

			if (!ImGui::IsMouseDown(BUTTONS[b]))
			{
				inputs.m_IsButtonDown[b] = false;
			}
		}
	}
} // namespace

namespace editor
{
	void DrawViewport(editor::Workspace& workspace)
	{
		if (!ImGui::Begin("Viewport"))
		{
			ImGui::End();

			return;
		}

		editor::ViewportSlot& slot = workspace.m_Viewport;
		ImGuiIO& io = ImGui::GetIO();
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const ImVec2 available = ImGui::GetContentRegionAvail();
		slot.m_PanelOrigin = ui::Vec2{ .x = origin.x, .y = origin.y };
		slot.m_PanelWidth = static_cast<u32>(std::max(available.x * io.DisplayFramebufferScale.x, 0.0f));

		slot.m_PanelHeight = static_cast<u32>(std::max(available.y * io.DisplayFramebufferScale.y, 0.0f));

		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + available.x, origin.y + available.y),
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
			ui::Scaled(VIEWPORT_ROUNDING)
		);

		const char* title = "no active node";

		if (slot.m_TextureId != 0 && slot.m_Width > 0 && slot.m_Height > 0)
		{
			title = DrawViewportImage(workspace, slot, drawList, origin, available);
		}
		else
		{
			ui::ColorRGBA baseColor = {};
			title = ChoosePlaceholderBaseColor(workspace, slot, baseColor);
			const char* footer =
				editor::MaterialPlaceholderFooter(workspace.m_Document->Material(), slot.m_MaterialProgramState);

			DrawPlaceholderSphere(title, footer, drawList, origin, available, baseColor);
		}

		// wraps: the hint for an empty graph is longer than a narrow Viewport
		drawList->AddText
		(
			ImGui::GetFont(),
			ImGui::GetFontSize(),
			ImVec2(origin.x + ui::Scaled(12.0f), origin.y + ui::Scaled(VIEWPORT_TITLE_Y)),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			title,
			nullptr,
			std::max(available.x - ui::Scaled(24.0f), 1.0f)
		);

		DrawViewportOverlayText(slot, drawList, origin);

		// Input forwarding: one invisible button over the whole panel; button state is kept while a drag leaves the panel.
		ImGui::InvisibleButton
		(
			"##viewport_input",
			ImVec2(std::max(available.x, 1.0f), std::max(available.y, 1.0f)),
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
		);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InvisibleButton/##viewport_input");
		UpdateViewportInput(slot, io, origin);

		ImGui::End();
	}
} // namespace editor
