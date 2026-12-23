// Source/UI/Theme.h
// Palette with semantic roles (panels ask for a meaning, never raw RGB), socket and category colours, fonts, ImGui style.

#pragma once

#include "Core/BasicTypes.h"
#include "UI/Color.h"
#include "UI/GraphView.h"

struct ImFont;
struct ImGuiIO;
struct ImGuiStyle;

namespace ui
{
	// Role of a colour in the interface: panels ask for a meaning, never for raw RGB.
	enum class ColorRole : u8
	{
		CANVAS_BACKGROUND,
		CANVAS_DOT,
		CANVAS_DOT_MAJOR,
		PANEL_BACKGROUND,
		TITLE_BACKGROUND,
		POPUP_BACKGROUND,
		WIDGET_BACKGROUND,
		WIDGET_BACKGROUND_HOVERED,
		WIDGET_BACKGROUND_ACTIVE,
		BUTTON,
		BUTTON_HOVERED,
		BORDER,
		NODE_BODY,
		NODE_BODY_DISABLED,
		NODE_BORDER,
		NODE_SHADOW,
		NODE_FIELD, // inline value field inside a card
		TEXT,
		TEXT_DIMMED,
		ACCENT,
		ACCENT_HOVERED,
		SELECTION,
		ACTIVE_NODE,
		STATUS_ERROR,
		STATUS_WARNING,
		STATUS_OK,
		OVERLAY_BACKGROUND, // minimap, zoom buttons, status pill
		SCROLLBAR_HOVERED,
		SCROLLBAR_ACTIVE,
		TABLE_ROW_ALTERNATE,
		COUNT,
	};

	// `role` must be a palette entry, not COUNT; the packed colour uses ImGui byte order.
	u32 ThemeColor(ColorRole role);

	// `type` must index the socket palette; the packed colour uses ImGui byte order.
	u32 SocketColor(SocketType type);

	// `category` must index the category palette; the packed colour uses ImGui byte order.
	u32 NodeCategoryColor(NodeCategory category);

	// Frame hue by nesting level: violet, teal, amber.
	u32 FrameColor(u8 level);

	// `type` must index the socket name table; the returned string has static storage.
	const char* SocketTypeName(SocketType type);

	// `category` must index the category name table; the returned string has static storage.
	const char* NodeCategoryName(NodeCategory category);

	struct MSDFTextBackend;

	struct Fonts
	{
		ImFont* m_Regular = nullptr;
		ImFont* m_Bold = nullptr;
		ImFont* m_Monospace = nullptr;
		// Optional crisp-at-any-zoom text for the node canvas (UI/MSDFCanvasText.h): one backend per font above, set by the host when its
		// renderer can run the MSDF shader. Null = the canvas draws that font with ImGui's bitmap glyphs.
		const MSDFTextBackend* m_MSDFRegular = nullptr;
		const MSDFTextBackend* m_MSDFBold = nullptr;
		const MSDFTextBackend* m_MSDFMonospace = nullptr;
	};

	// What one UI instance owns beyond Dear ImGui's own context: its fonts. Plain data, so a test or a second window holds its own;
	// the application creates one next to its ImGui context and makes it current (SetCurrentContext), as ImGui does with its context.
	struct Context
	{
		Fonts m_Fonts;
		// UI scale (1 = the sizes written in the code): fonts, style sizes, canvas geometry and fixed panel sizes are
		// multiplied by it. Set with ApplyScaledStyle; read with UIScale and Scaled.
		f32 m_Scale = 1.0f;
	};

	// The context the calls without a `Context&` parameter use; never null. Until SetCurrentContext is called it is a built-in one.
	Context& GetCurrentContext();

	// Makes `context` current; nullptr goes back to the built-in one. The caller keeps `context` alive while it is current.
	void SetCurrentContext(Context* context);

	inline constexpr f32 UI_FONT_SIZE = 16.0f;

	// Loads ImGui's default font for all three roles.
	// Call after ImGui::CreateContext and before the first frame.
	void LoadFonts();

	// Font file contents held by the caller (the memory must outlive the ImGui context). Empty entries use the fallback above.
	struct FontSources
	{
		const void* m_RegularData = nullptr;
		i32 m_RegularSize = 0;
		const void* m_BoldData = nullptr;
		i32 m_BoldSize = 0;
		const void* m_MonospaceData = nullptr;
		i32 m_MonospaceSize = 0;
	};

	// Same, with bundled fonts (ThirdParty/fonts) read by the host, so every platform renders the same.
	void LoadFonts(const FontSources& sources); // into the current context

	// Uses the current ImGui font atlas; source memory must outlive its ImGui context.
	void LoadFonts(Context& context, const FontSources& sources);

	const Fonts& GetFonts(); // of the current context

	// If no regular font is set, initializes all three roles from the current ImGui font.
	const Fonts& GetFonts(Context& context);

	// Gives the canvas MSDF text backends (UI/MSDFCanvasText.h) for the regular, bold and monospace font; nullptr keeps ImGui's bitmap glyphs for that font.
	// current context
	void SetMSDFText(const MSDFTextBackend* regular, const MSDFTextBackend* bold, const MSDFTextBackend* monospace);

	// Stores borrowed backend pointers in `context`; keep them alive while the canvas uses them.
	void SetMSDFText
	(
		Context& context,
		const MSDFTextBackend* regular,
		const MSDFTextBackend* bold,
		const MSDFTextBackend* monospace
	);

	// Fills an ImGuiStyle (geometry and colours) from the palette.
	void ApplyStyle(ImGuiStyle& style);

	// Rebuilds `style` from an unscaled ImGuiStyle and the palette, then scales every size by `scale` (ImGuiStyle::ScaleAllSizes)
	// and the fonts through style.FontScaleDpi: Dear ImGui 1.93 rasterizes each glyph at its final pixel size, so text stays
	// sharp. Starting from the unscaled style every time means a second call never compounds the first. Also stores `scale`
	// in `context` (UIScale). Call between frames.
	void ApplyScaledStyle(Context& context, ImGuiStyle& style, f32 scale);

	// Scales the distances with which Dear ImGui tells a click from a drag and a second click from a new one: it has them in
	// raw pixels, and 6 of those are a fraction of a millimetre on a phone. At the current context's scale.
	void ApplyScaledPointerDistances(ImGuiIO& io);

	// The UI scale of the current context, and of `context`.
	f32 UIScale();

	f32 UIScale(const Context& context);

	// A size written in the code for scale 1 (pixels), at the current context's scale.
	inline f32 Scaled(f32 pixels)
	{
		return pixels * UIScale();
	}
} // namespace ui
