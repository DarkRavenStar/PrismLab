// Source/UI/Theme.cpp
// Palette, semantic colour lookup, fonts and ImGui style. Neutral greys, data-type colours and node category
// header colours.

#include "UI/Theme.h"

#include <algorithm>
#include <cstdio>
#include <iterator>

#include "imgui.h"

namespace
{
	// Dear ImGui's own distances (ImGuiIO), in pixels at UI scale 1
	constexpr f32 DRAG_DISTANCE = 6.0f;
	constexpr f32 DOUBLE_CLICK_DISTANCE = 6.0f;
	// A second tap lands less exactly than a second mouse click. Less than a list row, so a tap on the next row is no double
	// click.
	constexpr f32 TOUCH_DOUBLE_CLICK_DISTANCE = 16.0f;

	// One entry per ColorRole, in enum order; the unsized array lets the static_assert below count them.
	constexpr ui::ColorRGBA PALETTE[] =
	{
		{
			.r = 0.078f,
			.g = 0.078f,
			.b = 0.09f,
			.a = 1.0f,
		}, // CANVAS_BACKGROUND
		{
			.r = 0.18f,
			.g = 0.18f,
			.b = 0.208f,
			.a = 1.0f,
		}, // CANVAS_DOT
		{
			.r = 0.231f,
			.g = 0.231f,
			.b = 0.267f,
			.a = 1.0f,
		}, // CANVAS_DOT_MAJOR
		{
			.r = 0.11f,
			.g = 0.11f,
			.b = 0.125f,
			.a = 1.0f,
		}, // PANEL_BACKGROUND
		{
			.r = 0.094f,
			.g = 0.094f,
			.b = 0.106f,
			.a = 1.0f,
		}, // TITLE_BACKGROUND
		{
			.r = 0.137f,
			.g = 0.137f,
			.b = 0.157f,
			.a = 0.98f,
		}, // POPUP_BACKGROUND
		{
			.r = 0.165f,
			.g = 0.165f,
			.b = 0.188f,
			.a = 1.0f,
		}, // WIDGET_BACKGROUND
		{
			.r = 0.2f,
			.g = 0.2f,
			.b = 0.227f,
			.a = 1.0f,
		}, // WIDGET_BACKGROUND_HOVERED
		{
			.r = 0.231f,
			.g = 0.231f,
			.b = 0.267f,
			.a = 1.0f,
		}, // WIDGET_BACKGROUND_ACTIVE
		{
			.r = 0.173f,
			.g = 0.173f,
			.b = 0.2f,
			.a = 1.0f,
		}, // BUTTON
		{
			.r = 0.216f,
			.g = 0.216f,
			.b = 0.247f,
			.a = 1.0f,
		}, // BUTTON_HOVERED
		{
			.r = 0.204f,
			.g = 0.204f,
			.b = 0.231f,
			.a = 1.0f,
		}, // BORDER
		{
			.r = 0.149f,
			.g = 0.149f,
			.b = 0.169f,
			.a = 0.961f,
		}, // NODE_BODY
		{
			.r = 0.122f,
			.g = 0.122f,
			.b = 0.137f,
			.a = 0.784f,
		}, // NODE_BODY_DISABLED
		{
			.r = 0.227f,
			.g = 0.227f,
			.b = 0.259f,
			.a = 1.0f,
		}, // NODE_BORDER
		{
			.r = 0.0f,
			.g = 0.0f,
			.b = 0.0f,
			.a = 0.353f,
		}, // NODE_SHADOW
		{
			.r = 0.102f,
			.g = 0.102f,
			.b = 0.118f,
			.a = 1.0f,
		}, // NODE_FIELD
		{
			.r = 0.902f,
			.g = 0.902f,
			.b = 0.918f,
			.a = 1.0f,
		}, // TEXT
		{
			.r = 0.604f,
			.g = 0.604f,
			.b = 0.643f,
			.a = 1.0f,
		}, // TEXT_DIMMED
		{
			.r = 0.239f,
			.g = 0.545f,
			.b = 0.992f,
			.a = 1.0f,
		}, // ACCENT
		{
			.r = 0.353f,
			.g = 0.616f,
			.b = 1.0f,
			.a = 1.0f,
		}, // ACCENT_HOVERED
		{
			.r = 1.0f,
			.g = 1.0f,
			.b = 1.0f,
			.a = 1.0f,
		}, // SELECTION
		{
			.r = 0.929f,
			.g = 0.62f,
			.b = 0.361f,
			.a = 1.0f,
		}, // ACTIVE_NODE
		{
			.r = 1.0f,
			.g = 0.42f,
			.b = 0.42f,
			.a = 1.0f,
		}, // STATUS_ERROR
		{
			.r = 1.0f,
			.g = 0.761f,
			.b = 0.278f,
			.a = 1.0f,
		}, // STATUS_WARNING
		{
			.r = 0.22f,
			.g = 0.851f,
			.b = 0.663f,
			.a = 1.0f,
		}, // STATUS_OK
		{
			.r = 0.125f,
			.g = 0.125f,
			.b = 0.141f,
			.a = 0.922f,
		}, // OVERLAY_BACKGROUND
		{
			.r = 0.29f,
			.g = 0.29f,
			.b = 0.33f,
			.a = 1.0f,
		}, // SCROLLBAR_HOVERED
		{
			.r = 0.35f,
			.g = 0.35f,
			.b = 0.40f,
			.a = 1.0f,
		}, // SCROLLBAR_ACTIVE
		{
			.r = 1.0f,
			.g = 1.0f,
			.b = 1.0f,
			.a = 0.025f,
		}, // TABLE_ROW_ALTERNATE
	};

	// A role without an entry would read as transparent black, so the count is checked where the table ends.
	static_assert(std::size(PALETTE) == static_cast<size_t>(ui::ColorRole::COUNT), "PALETTE needs one entry per ColorRole");

	constexpr ui::ColorRGBA SOCKET_COLORS[static_cast<u32>(ui::SocketType::COUNT)] =
	{
		{
			.r = 0.631f,
			.g = 0.631f,
			.b = 0.631f,
			.a = 1.0f,
		}, // FLOAT
		{
			.r = 0.388f,
			.g = 0.388f,
			.b = 0.78f,
			.a = 1.0f,
		}, // VECTOR
		{
			.r = 0.78f,
			.g = 0.78f,
			.b = 0.161f,
			.a = 1.0f,
		}, // COLOR
		{
			.r = 0.349f,
			.g = 0.549f,
			.b = 0.361f,
			.a = 1.0f,
		}, // INT
		{
			.r = 0.8f,
			.g = 0.651f,
			.b = 0.839f,
			.a = 1.0f,
		}, // BOOL
		{
			.r = 0.388f,
			.g = 0.78f,
			.b = 0.388f,
			.a = 1.0f,
		}, // SHADER
		{
			.r = 0.392f,
			.g = 0.71f,
			.b = 0.965f,
			.a = 1.0f,
		}, // TEXTURE
		{
			.r = 0.506f,
			.g = 0.78f,
			.b = 0.518f,
			.a = 1.0f,
		}, // MASK
		{
			.r = 0.439f,
			.g = 0.698f,
			.b = 1.0f,
			.a = 1.0f,
		}, // STRING
		{
			.r = 1.0f,
			.g = 0.42f,
			.b = 0.42f,
			.a = 1.0f,
		}, // UNKNOWN
	};

	constexpr ui::ColorRGBA CATEGORY_COLORS[static_cast<u32>(ui::NodeCategory::COUNT)] =
	{
		{
			.r = 0.541f,
			.g = 0.184f,
			.b = 0.271f,
			.a = 1.0f,
		}, // OUTPUT
		{
			.r = 0.184f,
			.g = 0.373f,
			.b = 0.561f,
			.a = 1.0f,
		}, // INPUT
		{
			.r = 0.702f,
			.g = 0.329f,
			.b = 0.102f,
			.a = 1.0f,
		}, // TEXTURE
		{
			.r = 0.431f,
			.g = 0.29f,
			.b = 0.651f,
			.a = 1.0f,
		}, // COLOR
		{
			.r = 0.247f,
			.g = 0.247f,
			.b = 0.659f,
			.a = 1.0f,
		}, // VECTOR
		{
			.r = 0.18f,
			.g = 0.541f,
			.b = 0.243f,
			.a = 1.0f,
		}, // SHADER
		{
			.r = 0.373f,
			.g = 0.478f,
			.b = 0.165f,
			.a = 1.0f,
		}, // UTILITY
		{
			.r = 0.424f,
			.g = 0.412f,
			.b = 0.435f,
			.a = 1.0f,
		}, // LAYOUT
	};

	constexpr u32 FRAME_COLOR_COUNT = 3;
	constexpr ui::ColorRGBA FRAME_COLORS[FRAME_COLOR_COUNT] =
	{
		{
			.r = 0.561f,
			.g = 0.42f,
			.b = 0.839f,
			.a = 1.0f,
		},
		{
			.r = 0.184f,
			.g = 0.71f,
			.b = 0.627f,
			.a = 1.0f,
		},
		{
			.r = 0.878f,
			.g = 0.647f,
			.b = 0.227f,
			.a = 1.0f,
		},
	};

	constexpr const char* SOCKET_TYPE_NAMES[static_cast<u32>(ui::SocketType::COUNT)] =
	{
		"Float",
		"Vector",
		"Color",
		"Int",
		"Bool",
		"Shader",
		"Texture",
		"Mask",
		"String",
		"Unknown",
	};

	constexpr const char* CATEGORY_NAMES[static_cast<u32>(ui::NodeCategory::COUNT)] =
	{
		"Output",
		"Input",
		"Texture",
		"Color",
		"Vector",
		"Shader",
		"Utility",
		"Layout",
	};

	// The calls that take no ui::Context use the current one, as Dear ImGui's calls use ImGui's: draw code deep inside a
	// panel has no context to pass on. An application owns its context and makes it current (SetCurrentContext); the
	// built-in one serves tools and tests that never do. UI thread only.
	ui::Context g_BuiltInContext;
	ui::Context* g_CurrentContext = nullptr; // nullptr: g_BuiltInContext

	ImVec4 ToImVec4(ui::ColorRole role)
	{
		return ImGui::ColorConvertU32ToFloat4(ui::ThemeColor(role));
	}

	ImVec4 ToImVec4(ui::ColorRole role, f32 alpha)
	{
		ImVec4 color = ToImVec4(role);
		color.w = alpha;

		return color;
	}

	// Font from memory owned by the caller, or nullptr when `data` is empty.
	ImFont* AddFontFromMemory(const void* data, i32 size)
	{
		if (!data || size <= 0)
		{
			return nullptr;
		}

		ImFontConfig config;
		config.FontDataOwnedByAtlas = false;

		return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<void*>(data), size, 0.0f, &config);
	}
} // namespace

namespace ui
{
	u32 ThemeColor(ColorRole role)
	{
		return PackColor(PALETTE[static_cast<u32>(role)]);
	}

	u32 SocketColor(SocketType type)
	{
		return PackColor(SOCKET_COLORS[static_cast<u32>(type)]);
	}

	u32 NodeCategoryColor(NodeCategory category)
	{
		return PackColor(CATEGORY_COLORS[static_cast<u32>(category)]);
	}

	u32 FrameColor(u8 level)
	{
		return PackColor(FRAME_COLORS[level % FRAME_COLOR_COUNT]);
	}

	const char* SocketTypeName(SocketType type)
	{
		return SOCKET_TYPE_NAMES[static_cast<u32>(type)];
	}

	const char* NodeCategoryName(NodeCategory category)
	{
		return CATEGORY_NAMES[static_cast<u32>(category)];
	}

	void LoadFonts()
	{
		LoadFonts(FontSources{});
	}

	Context& GetCurrentContext()
	{
		return g_CurrentContext ? *g_CurrentContext : g_BuiltInContext;
	}

	void SetCurrentContext(Context* context)
	{
		g_CurrentContext = context;
	}

	void LoadFonts(const FontSources& sources)
	{
		LoadFonts(GetCurrentContext(), sources);
	}

	void LoadFonts(Context& context, const FontSources& sources)
	{
		ImGuiIO& io = ImGui::GetIO();
		ImFont* regular = AddFontFromMemory(sources.m_RegularData, sources.m_RegularSize);

		if (!regular)
		{
			regular = io.Fonts->AddFontDefault();
		}

		ImFont* bold = AddFontFromMemory(sources.m_BoldData, sources.m_BoldSize);
		ImFont* monospace = AddFontFromMemory(sources.m_MonospaceData, sources.m_MonospaceSize);
		io.FontDefault = regular;
		context.m_Fonts.m_Regular = regular;
		context.m_Fonts.m_Bold = bold ? bold : regular;
		context.m_Fonts.m_Monospace = monospace ? monospace : regular;
	}

	const Fonts& GetFonts()
	{
		return GetFonts(GetCurrentContext());
	}

	const Fonts& GetFonts(Context& context)
	{
		if (!context.m_Fonts.m_Regular)
		{
			ImFont* font = ImGui::GetFont();
			context.m_Fonts.m_Regular = font;
			context.m_Fonts.m_Bold = font;
			context.m_Fonts.m_Monospace = font;
		}

		return context.m_Fonts;
	}

	void SetMSDFText(const MSDFTextBackend* regular, const MSDFTextBackend* bold, const MSDFTextBackend* monospace)
	{
		SetMSDFText(GetCurrentContext(), regular, bold, monospace);
	}

	void SetMSDFText
	(
		Context& context,
		const MSDFTextBackend* regular,
		const MSDFTextBackend* bold,
		const MSDFTextBackend* monospace
	)
	{
		context.m_Fonts.m_MSDFRegular = regular;
		context.m_Fonts.m_MSDFBold = bold;
		context.m_Fonts.m_MSDFMonospace = monospace;
	}

	void ApplyScaledStyle(Context& context, ImGuiStyle& style, f32 scale)
	{
		style = ImGuiStyle();
		ApplyStyle(style);
		style.ScaleAllSizes(scale);
		style.FontScaleDpi = scale;
		context.m_Scale = scale;
	}

	void ApplyScaledPointerDistances(ImGuiIO& io)
	{
		io.MouseDragThreshold = Scaled(DRAG_DISTANCE);
		const bool isFinger = io.MouseSource == ImGuiMouseSource_TouchScreen;
		// still the travel of the last press here: after a swipe, a press nearby stays a single click
		const f32 dragged = io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left];
		const bool wasTap = dragged < io.MouseDragThreshold * io.MouseDragThreshold;
		io.MouseDoubleClickMaxDist = Scaled(isFinger && wasTap ? TOUCH_DOUBLE_CLICK_DISTANCE : DOUBLE_CLICK_DISTANCE);
	}

	f32 UIScale()
	{
		return GetCurrentContext().m_Scale;
	}

	f32 UIScale(const Context& context)
	{
		return context.m_Scale;
	}

	void ApplyStyle(ImGuiStyle& style)
	{
		style.FontSizeBase = UI_FONT_SIZE;
		style.WindowRounding = 6.0f;
		style.ChildRounding = 6.0f;
		style.FrameRounding = 5.0f;
		style.PopupRounding = 8.0f;
		style.ScrollbarRounding = 8.0f;
		style.GrabRounding = 5.0f;
		style.TabRounding = 5.0f;
		style.WindowPadding = ImVec2(10.0f, 10.0f);
		style.FramePadding = ImVec2(8.0f, 5.0f);
		style.ItemSpacing = ImVec2(8.0f, 6.0f);
		style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
		style.IndentSpacing = 14.0f;
		style.ScrollbarSize = 11.0f;
		style.GrabMinSize = 10.0f;
		style.WindowBorderSize = 1.0f;
		style.ChildBorderSize = 1.0f;
		style.PopupBorderSize = 1.0f;
		style.FrameBorderSize = 0.0f;
		style.TabBorderSize = 0.0f;
		style.TabBarBorderSize = 1.0f;
		style.TabMinWidthShrink = 60.0f; // the tabs of the Log's dock fit into the default layout without scroll arrows
		style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
		style.SeparatorTextBorderSize = 1.0f;
		style.DockingSeparatorSize = 2.0f;

		ImVec4* colors = style.Colors;
		colors[ImGuiCol_Text] = ToImVec4(ColorRole::TEXT);
		colors[ImGuiCol_TextDisabled] = ToImVec4(ColorRole::TEXT_DIMMED);
		colors[ImGuiCol_WindowBg] = ToImVec4(ColorRole::PANEL_BACKGROUND);
		colors[ImGuiCol_ChildBg] = ToImVec4(ColorRole::PANEL_BACKGROUND, 0.0f);
		colors[ImGuiCol_PopupBg] = ToImVec4(ColorRole::POPUP_BACKGROUND);
		colors[ImGuiCol_Border] = ToImVec4(ColorRole::BORDER);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		colors[ImGuiCol_FrameBg] = ToImVec4(ColorRole::WIDGET_BACKGROUND);
		colors[ImGuiCol_FrameBgHovered] = ToImVec4(ColorRole::WIDGET_BACKGROUND_HOVERED);
		colors[ImGuiCol_FrameBgActive] = ToImVec4(ColorRole::WIDGET_BACKGROUND_ACTIVE);
		colors[ImGuiCol_TitleBg] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_TitleBgActive] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_TitleBgCollapsed] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_MenuBarBg] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_ScrollbarBg] = ToImVec4(ColorRole::PANEL_BACKGROUND, 0.0f);
		colors[ImGuiCol_ScrollbarGrab] = ToImVec4(ColorRole::NODE_BORDER);
		colors[ImGuiCol_ScrollbarGrabHovered] = ToImVec4(ColorRole::SCROLLBAR_HOVERED);
		colors[ImGuiCol_ScrollbarGrabActive] = ToImVec4(ColorRole::SCROLLBAR_ACTIVE);
		colors[ImGuiCol_CheckMark] = ToImVec4(ColorRole::ACCENT);
		colors[ImGuiCol_SliderGrab] = ToImVec4(ColorRole::ACCENT);
		colors[ImGuiCol_SliderGrabActive] = ToImVec4(ColorRole::ACCENT_HOVERED);
		colors[ImGuiCol_Button] = ToImVec4(ColorRole::BUTTON);
		colors[ImGuiCol_ButtonHovered] = ToImVec4(ColorRole::BUTTON_HOVERED);
		colors[ImGuiCol_ButtonActive] = ToImVec4(ColorRole::ACCENT, 0.85f);
		colors[ImGuiCol_Header] = ToImVec4(ColorRole::BUTTON);
		colors[ImGuiCol_HeaderHovered] = ToImVec4(ColorRole::BUTTON_HOVERED);
		colors[ImGuiCol_HeaderActive] = ToImVec4(ColorRole::ACCENT, 0.55f);
		colors[ImGuiCol_Separator] = ToImVec4(ColorRole::BORDER);
		colors[ImGuiCol_SeparatorHovered] = ToImVec4(ColorRole::ACCENT, 0.7f);
		colors[ImGuiCol_SeparatorActive] = ToImVec4(ColorRole::ACCENT);
		colors[ImGuiCol_ResizeGrip] = ToImVec4(ColorRole::ACCENT, 0.0f);
		colors[ImGuiCol_ResizeGripHovered] = ToImVec4(ColorRole::ACCENT, 0.5f);
		colors[ImGuiCol_ResizeGripActive] = ToImVec4(ColorRole::ACCENT, 0.8f);
		colors[ImGuiCol_Tab] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_TabHovered] = ToImVec4(ColorRole::WIDGET_BACKGROUND_HOVERED);
		colors[ImGuiCol_TabSelected] = ToImVec4(ColorRole::PANEL_BACKGROUND);
		colors[ImGuiCol_TabSelectedOverline] = ToImVec4(ColorRole::ACCENT);
		colors[ImGuiCol_TabDimmed] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_TabDimmedSelected] = ToImVec4(ColorRole::PANEL_BACKGROUND);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ToImVec4(ColorRole::TEXT_DIMMED, 0.5f);
		colors[ImGuiCol_DockingPreview] = ToImVec4(ColorRole::ACCENT, 0.45f);
		colors[ImGuiCol_DockingEmptyBg] = ToImVec4(ColorRole::CANVAS_BACKGROUND);
		colors[ImGuiCol_PlotLines] = ToImVec4(ColorRole::STATUS_OK);
		colors[ImGuiCol_PlotHistogram] = ToImVec4(ColorRole::ACCENT);
		colors[ImGuiCol_TableHeaderBg] = ToImVec4(ColorRole::TITLE_BACKGROUND);
		colors[ImGuiCol_TableBorderStrong] = ToImVec4(ColorRole::BORDER);
		colors[ImGuiCol_TableBorderLight] = ToImVec4(ColorRole::WIDGET_BACKGROUND);
		colors[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		colors[ImGuiCol_TableRowBgAlt] = ToImVec4(ColorRole::TABLE_ROW_ALTERNATE);
		colors[ImGuiCol_TextSelectedBg] = ToImVec4(ColorRole::ACCENT, 0.35f);
		colors[ImGuiCol_NavCursor] = ToImVec4(ColorRole::ACCENT);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.5f);
	}
} // namespace ui
