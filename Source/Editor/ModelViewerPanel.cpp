// Source/Editor/ModelViewerPanel.cpp

#include "Editor/ModelViewerPanel.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string_view>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Core/Log.h"
#include "Editor/BundledFile.h"
#include "Editor/FileHandling.h"
#include "Render/IBL.h"
#include "UI/ColorSwatch.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr f32 CONTROLS_WIDTH = 340.0f;
	constexpr f32 CONTROLS_ITEM_WIDTH = 170.0f;
	constexpr f32 CONTROLS_MIN_ITEM_WIDTH = 80.0f; // a narrower field shows too little of its value
	// The longest names beside the fields; which one is widest depends on the font.
	constexpr const char* LONGEST_CONTROL_LABELS[] =
	{
		"Environment rotation",
		"Filter radius (texels)",
		"Normal bias (texels)",
	};
	// narrower than the controls plus this (pixels at UI scale 1), a tall dock stacks the picture above them
	constexpr f32 MIN_PICTURE_WIDTH = 300.0f;
	constexpr f32 NARROWEST_PICTURE = 120.0f; // the names of the controls push the picture no narrower than this
	// a value typed into a field is held to the field's range, as a dragged one is
	constexpr ImGuiSliderFlags CLAMP_TYPED = ImGuiSliderFlags_AlwaysClamp;

	const std::vector<std::string> MODEL_EXTENSIONS = { ".gltf", ".glb" };
	const std::vector<std::string> ENVIRONMENT_EXTENSIONS = { ".hdr", ".exr" };

	// The entries of the light type dropdown, in the order of editor::PanelLightType.
	constexpr const char* LIGHT_TYPE_LABELS[] =
	{
		"Directional (lux)",
		"Point (candela)",
		"Spot (candela)",
	};
	constexpr const char* LIGHT_TYPE_TOOLTIP =
		"Directional light is measured in lux; point and spot lights in candela per squared radius of the model.";

	// Names go to ImGui and to the platform file functions, which both take UTF-8; path::string() would use the Windows
	// code page and throws on a name that does not fit it.
	std::string ToUTF8(const std::filesystem::path& path)
	{
#if defined(_WIN32)
		// u8string() throws on half of a surrogate pair, which Windows allows in a file name; SDL writes a replacement character
		char* const converted = SDL_iconv_wchar_utf8(path.c_str());
		const std::string text = converted != nullptr ? converted : "";
		SDL_free(converted);

		return text;
#else
		const std::u8string text = path.u8string();

		return { reinterpret_cast<const char*>(text.data()), text.size() };
#endif
	}

	// in a folder that cannot be listed: the names of its files, one a line, `#` starts a comment line
	constexpr const char* ASSET_MANIFEST_NAME = "Bundled.txt";

	std::string LowercaseExtension(const std::filesystem::path& path)
	{
		std::string extension = ToUTF8(path.extension());
		std::transform
		(
			extension.begin(),
			extension.end(),
			extension.begin(),
			[](u8 letter)
			{
				return static_cast<char>(std::tolower(letter));
			}
		);

		return extension;
	}

	// The top two bits of every byte of a UTF-8 character after its first are 10.
	bool IsInsideUTF8Character(char byte)
	{
		constexpr u8 TOP_BITS = 0xc0;
		constexpr u8 CONTINUATION_BITS = 0x80;

		return (static_cast<u8>(byte) & TOP_BITS) == CONTINUATION_BITS;
	}

	// Copies what fits and cuts between characters: converting a path of broken UTF-8 throws.
	void CopyText(char* destination, u32 capacity, const char* source)
	{
		const char* const text = source != nullptr ? source : "";
		size_t length = std::strlen(text);

		if (length >= capacity)
		{
			length = capacity - 1;

			bool isInside = IsInsideUTF8Character(text[length]);

			while (isInside && length > 0)
			{
				--length;
				isInside = IsInsideUTF8Character(text[length]);
			}
		}

		std::memcpy(destination, text, length);
		destination[length] = '\0';
	}

	// The bundled Assets folder (a clone has it at its root, the release package ships it beside the program): searched from
	// the program's folder and then from the current directory, each with their parents. Relative when it lies below the
	// current directory, so the panel does not show where the repository sits, else absolute. Empty when there is none.
	std::string FindBundledAssetFolder()
	{
#if defined(__ANDROID__) || defined(__OHOS__)
		return "Models"; // the folder of the package, listed by its Bundled.txt
#else
		std::string environmentPath;
		const char* programFolder = SDL_GetBasePath();
		const bool isAboveProgram = programFolder != nullptr && render::FindStudioEnvironment(environmentPath, programFolder);
		const bool isFound = isAboveProgram || render::FindStudioEnvironment(environmentPath);

		if (!isFound)
		{
			return {};
		}

		const std::filesystem::path found(reinterpret_cast<const char8_t*>(environmentPath.c_str()));
		const std::filesystem::path folder = found.parent_path();
		std::error_code error;
		const std::filesystem::path relative = folder.lexically_relative(std::filesystem::current_path(error));
		const bool isBelowCurrent = !relative.empty() && *relative.begin() != "..";

		return ToUTF8(isBelowCurrent ? relative : folder);
#endif
	}

	// The start folder of an asset list: the environment variable's when it is set, else the bundled one.
	void SetStartFolder(char* folder, const char* variable, const std::string& bundledFolder)
	{
		const char* value = SDL_getenv(variable);
		const bool isSet = value != nullptr && value[0] != '\0';

		CopyText(folder, editor::ASSET_PATH_CAPACITY, isSet ? value : bundledFolder.c_str());
	}

	// A folder pasted from a file manager may keep its quotes (Windows "Copy as path").
	std::string_view UnquotedPath(std::string_view path)
	{
		const bool startsWithQuote = path.starts_with('"');
		const bool endsWithQuote = path.ends_with('"');
		const size_t length = path.size();

		if (length >= 2 && startsWithQuote && endsWithQuote)
		{
			path.remove_prefix(1);
			path.remove_suffix(1);
		}

		return path;
	}

	void RescanAssetFolders(editor::ModelViewerPanel& panel)
	{
		panel.m_IsModelFolderUnlisted = !editor::ScanAssetFolder(panel.m_ModelFolder, MODEL_EXTENSIONS, panel.m_ModelFileNames);
		panel.m_IsEnvironmentFolderUnlisted =
			!editor::ScanAssetFolder(panel.m_EnvironmentFolder, ENVIRONMENT_EXTENSIONS, panel.m_EnvironmentFileNames);

		panel.m_ModelIndex = -1;
		panel.m_EnvironmentIndex = -1;
		panel.m_Request.m_ModelPath[0] = '\0';
		panel.m_Request.m_EnvironmentPath[0] = '\0';
		panel.m_IsScanned = true;
	}

	// The entry of `names`, the files of `folder`, that names `path`, or -1.
	i32 FindFileIndex(const char* folder, const std::vector<std::string>& names, const std::string& path)
	{
		// the folder may be relative to the working folder, and `path` may not
		const std::string wanted = editor::MakeAbsolutePathText(path);
		char candidate[editor::ASSET_PATH_CAPACITY];

		for (std::size_t entry = 0; entry < names.size(); ++entry)
		{
			const char* const name = names[entry].c_str();
			const bool isJoined = editor::JoinAssetPath(folder, name, candidate, sizeof candidate);
			const bool isSame = isJoined && editor::IsSamePathText(wanted, editor::MakeAbsolutePathText(candidate));

			if (isSame)
			{
				return static_cast<i32>(entry);
			}
		}

		return -1;
	}

	i32 FindModelIndex(const editor::ModelViewerPanel& panel, const std::string& path)
	{
		return FindFileIndex(panel.m_ModelFolder, panel.m_ModelFileNames, path);
	}

	// A click on entry `entry` of a file combo: it becomes the selection when its full path fits in `path`; else the
	// selection stays and a warning says why.
	void SelectFileEntry(const char* folder, const std::string& name, size_t entry, i32& index, char* path)
	{
		const bool isSelected =
			editor::SelectAssetFile(folder, name.c_str(), static_cast<i32>(entry), index, path, editor::ASSET_PATH_CAPACITY);

		if (!isSelected)
		{
			// the selection stays as it was; say why the click did nothing
			CORE_LOG_WARNING("editor: %s/%s is too long for an asset path", folder, name.c_str());
		}
	}

	// What the closed combo shows: the file of the list, one of another folder by its name, or `noneLabel`.
	const char* ChosenFileLabel(const std::vector<std::string>& names, i32 index, const char* path, const char* noneLabel)
	{
		if (index >= 0)
		{
			return names[static_cast<size_t>(index)].c_str();
		}

		const std::string_view text = path;
		const size_t separator = text.find_last_of("/\\");
		const char* const name = separator == std::string_view::npos ? path : path + separator + 1;

		return name[0] == '\0' ? noneLabel : name;
	}

	// ImGui shows a label only up to its first "##", which a file name may hold: draws the rest of `label` behind the shown part,
	// whose text starts at `position`, not further than `right`.
	void DrawHiddenEndOfLabel(const char* label, ImVec2 position, f32 right)
	{
		const char* const hidden = std::strstr(label, "##");

		if (hidden == nullptr)
		{
			return;
		}

		ImGui::PushClipRect(position, ImVec2(right, position.y + ImGui::GetTextLineHeight()), true);
		ImGui::RenderText(ImVec2(position.x + ImGui::CalcTextSize(label, hidden).x, position.y), hidden, nullptr, false);
		ImGui::PopClipRect();
	}

	bool DrawFileRow(const char* name, bool isSelected)
	{
		const ImVec2 position = ImGui::GetCursorScreenPos();
		const f32 width = ImGui::CalcTextSize(name).x;
		// as wide as the whole name
		const bool isChosen = ImGui::Selectable(name, isSelected, ImGuiSelectableFlags_SpanAvailWidth, ImVec2(width, 0.0f));

		DrawHiddenEndOfLabel(name, position, ImGui::GetItemRectMax().x);

		return isChosen;
	}

	// Lists `folder` again. A folder that cannot be listed now keeps the files it showed, under the warning.
	void RefreshFileList
	(
		const char* folder,
		const std::vector<std::string>& extensions,
		std::vector<std::string>& names,
		bool& isUnlisted,
		i32& index,
		const char* path
	)
	{
		std::vector<std::string> listed;
		isUnlisted = !editor::ScanAssetFolder(folder, extensions, listed);

		if (isUnlisted)
		{
			return;
		}

		names = std::move(listed);
		index = path[0] == '\0' ? -1 : FindFileIndex(folder, names, path);
	}

	// A combo over `names` that writes the chosen file's full path into `path`; the first entry means "none". The combo is
	// recorded in `widgets` as `widgetName`. True when an entry was picked this frame, also the one already chosen.
	bool DrawFileCombo
	(
		const char* label,
		const char* noneLabel,
		const char* folder,
		const std::vector<std::string>& extensions,
		std::vector<std::string>& names,
		bool& isUnlisted,
		i32& index,
		char* path,
		const char* tooltip,
		ui::WidgetTable* widgets,
		const char* widgetName
	)
	{
		const char* preview = ChosenFileLabel(names, index, path, noneLabel);
		const ImVec2 frameStart = ImGui::GetCursorScreenPos();
		const ImVec2 padding = ImGui::GetStyle().FramePadding;
		const ImVec2 textStart(frameStart.x + padding.x, frameStart.y + padding.y);
		const f32 textRight = frameStart.x + ImGui::CalcItemWidth() - ImGui::GetFrameHeight(); // the arrow button follows
		const bool isOpen = ImGui::BeginCombo(label, preview);
		ui::RecordWidget(widgets, widgetName);

		if (!isOpen)
		{
			DrawHiddenEndOfLabel(preview, textStart, textRight);
			ui::ItemTooltip(tooltip);

			return false;
		}

		// Files and folders come and go while the editor runs.
		if (ImGui::IsWindowAppearing())
		{
			RefreshFileList(folder, extensions, names, isUnlisted, index, path);
		}

		bool isPicked = false;

		if (ImGui::Selectable(noneLabel, path[0] == '\0'))
		{
			index = -1;
			path[0] = '\0';
			isPicked = true;
		}

		ui::RecordWidgetFormat(widgets, "ModelViewerPanel/Selectable/%s", noneLabel);
		ui::ItemTooltip(tooltip);

		for (size_t entry = 0; entry < names.size(); ++entry)
		{
			const bool selected = index == static_cast<i32>(entry);

			if (DrawFileRow(names[entry].c_str(), selected))
			{
				SelectFileEntry(folder, names[entry], entry, index, path);
				isPicked = true;
			}

			ui::RecordWidget(widgets, "ModelViewerPanel/Selectable/(dynamic)");
			ui::RecordWidgetFormat(widgets, "ModelViewerPanel/Selectable/%s", names[entry].c_str());
			ui::ItemTooltip(tooltip);
		}

		ImGui::EndCombo();
		DrawHiddenEndOfLabel(ChosenFileLabel(names, index, path, noneLabel), textStart, textRight);

		return isPicked;
	}

	// Mouse control of the camera over the picture just drawn at `origin`. An invisible button on top of it keeps a drag from
	// moving the window, and owning the wheel keeps the window from scrolling.
	void ControlViewerCamera(editor::ModelViewerPanel& panel, ImVec2 origin, ImVec2 size)
	{
		ImGui::SetCursorScreenPos(origin);
		ImGui::InvisibleButton("##picture_camera", size);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/InvisibleButton/##picture_camera");
		ui::ItemTooltip("Drag to orbit the camera, wheel to zoom, double-click for the first view.");

		ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
		const ImGuiIO& io = ImGui::GetIO();
		panel.m_IsPictureHeld = ImGui::IsItemActive();

		const bool isHovered = ImGui::IsItemHovered();

		const bool isResetRequested = isHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

		if (isResetRequested)
		{
			panel.m_Orbit = {}; // a double click goes back to the first view
		}

		// The frame of the press is left out: its pointer movement happened before the button went down.
		const bool isActivated = ImGui::IsItemActivated();

		if (panel.m_IsPictureHeld && !isActivated)
		{
			render::DragViewerOrbit(panel.m_Orbit, io.MouseDelta.x, io.MouseDelta.y);
		}

		if (panel.m_IsPictureHeld || isHovered)
		{
			render::ZoomViewerOrbit(panel.m_Orbit, io.MouseWheel);
		}
	}

	// The entries of the light type dropdown; `type` follows a click.
	void DrawLightTypeChoices(int& type, ui::WidgetTable* widgets)
	{
		for (int choice = 0; choice < static_cast<int>(std::size(LIGHT_TYPE_LABELS)); ++choice)
		{
			if (ImGui::Selectable(LIGHT_TYPE_LABELS[choice], type == choice))
			{
				type = choice;
			}

			ui::RecordWidgetFormat(widgets, "ModelViewerPanel/Selectable/%s", LIGHT_TYPE_LABELS[choice]);
			ui::ItemTooltip(LIGHT_TYPE_TOOLTIP);
		}
	}

	// The light type dropdown; writes the choice back to the light.
	void DrawLightTypeCombo(editor::PanelLight& light, ui::WidgetTable* widgets)
	{
		int type = static_cast<int>(light.m_Type);
		const bool isOpen = ImGui::BeginCombo("Type", LIGHT_TYPE_LABELS[type]);
		ui::RecordWidget(widgets, "ModelViewerPanel/BeginCombo/Type");

		if (isOpen)
		{
			DrawLightTypeChoices(type, widgets);

			ImGui::EndCombo();
		}
		else
		{
			ui::ItemTooltip(LIGHT_TYPE_TOOLTIP);
		}

		light.m_Type = static_cast<editor::PanelLightType>(type);
	}

	// The settings of one open light.
	void DrawLightSettings(editor::PanelLight& light, ui::WidgetTable* widgets)
	{
		DrawLightTypeCombo(light, widgets);
		const ui::ValueDragInput colorDragInput = ui::BeginValueDragWidget();
		ImGui::ColorEdit4("Colour", light.m_Color, ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_Float);
		ui::RecordWidget(widgets, "ModelViewerPanel/ColorEdit4/Colour");

		ui::EndValueDragWidget(colorDragInput);
		ui::ValueDragTooltip("Colour of the light as linear RGB.");

		// A typed number is not held to the range a drag has, and a light below zero takes light away.
		for (u32 component = 0; component < 3; ++component)
		{
			light.m_Color[component] = std::clamp(light.m_Color[component], 0.0f, 1.0f);
		}

		const ui::ColorRGBA shownColor =
		{
			.r = light.m_Color[0],
			.g = light.m_Color[1],
			.b = light.m_Color[2],
		};

		ui::DrawDisplaySwatch(shownColor, ui::ColorEditLayout::NUMBERS_THEN_BUTTON);

		const ui::ValueDragInput intensityDragInput = ui::BeginValueDragWidget();
		ImGui::DragFloat("Intensity", &light.m_Intensity, 0.05f, 0.0f, 1000.0f, "%.2f", CLAMP_TYPED);
		ui::RecordWidget(widgets, "ModelViewerPanel/DragFloat/Intensity");
		ui::EndValueDragWidget(intensityDragInput);
		ui::ValueDragTooltip("0 to 1000: lux for a directional light, otherwise candela per squared radius of the model.");

		ImGui::SliderFloat("Azimuth", &light.m_AzimuthDegrees, 0.0f, 360.0f, "%.0f deg", CLAMP_TYPED);
		ui::RecordWidget(widgets, "ModelViewerPanel/SliderFloat/Azimuth");
		ui::ItemTooltip("Direction of the light around the up axis, 0 to 360 degrees: 0 is +Z, 90 is +X.");

		ImGui::SliderFloat("Elevation", &light.m_ElevationDegrees, -89.0f, 89.0f, "%.0f deg", CLAMP_TYPED);
		ui::RecordWidget(widgets, "ModelViewerPanel/SliderFloat/Elevation");

		ui::ItemTooltip("Height of the light, -89 to 89 degrees; positive is above the model.");

		if (light.m_Type != editor::PanelLightType::DIRECTIONAL)
		{
			ImGui::SliderFloat("Distance", &light.m_DistanceRadii, 0.5f, 8.0f, "%.1f radii", CLAMP_TYPED);
			ui::RecordWidget(widgets, "ModelViewerPanel/SliderFloat/Distance");

			ui::ItemTooltip("Distance from the model, 0.5 to 8 radii of its bounding sphere.");
		}

		if (light.m_Type == editor::PanelLightType::SPOT)
		{
			ImGui::SliderFloat("Cone", &light.m_OuterConeDegrees, 5.0f, 80.0f, "%.0f deg", CLAMP_TYPED);
			ui::RecordWidget(widgets, "ModelViewerPanel/SliderFloat/Cone");
			ui::ItemTooltip("Outer half-angle of the spot cone, 5 to 80 degrees; the inner cone is 0.7 of it.");
		}

		if (light.m_Type == editor::PanelLightType::DIRECTIONAL)
		{
			ImGui::Checkbox("Casts shadows", &light.m_CastsShadow);
			ui::RecordWidget(widgets, "ModelViewerPanel/Checkbox/Casts shadows");
			ui::ItemTooltip("Let this light cast the shadow; the first directional light that asks for it gets it.");
		}
	}

	// The shadow section under the lights.
	void DrawShadowControls(editor::ModelViewerRequest& request, ui::WidgetTable* widgets)
	{
		ImGui::Checkbox("Shadows", &request.m_IsShadowEnabled);
		ui::RecordWidget(widgets, "ModelViewerPanel/Checkbox/Shadows");
		ui::ItemTooltip("Draw shadows; the settings below apply to them.");
		ImGui::BeginDisabled(!request.m_IsShadowEnabled);
		ImGui::SliderFloat("Depth bias (texels)", &request.m_ShadowDepthBiasTexels, 0.0f, 8.0f, "%.1f", CLAMP_TYPED);
		ui::RecordWidget(widgets, "ModelViewerPanel/SliderFloat/Depth bias (texels)");

		ui::ItemTooltip("Move the shadow test toward the light, 0 to 8 shadow map texels, against self-shadowing.");

		ImGui::SliderFloat("Normal bias (texels)", &request.m_ShadowNormalBiasTexels, 0.0f, 8.0f, "%.1f", CLAMP_TYPED);
		ui::RecordWidget(widgets, "ModelViewerPanel/SliderFloat/Normal bias (texels)");

		ui::ItemTooltip("Move the shadow test along the surface normal, 0 to 8 shadow map texels, against self-shadowing.");

		ImGui::SliderInt("Filter radius (texels)", &request.m_ShadowPcfRadius, 0, 3, "%d", CLAMP_TYPED);
		ui::RecordWidget(widgets, "ModelViewerPanel/SliderInt/Filter radius (texels)");
		ui::ItemTooltip("Soften shadow edges: radius 0 to 3 texels, with (2 x radius + 1) squared samples.");

		ImGui::EndDisabled();
	}

	// The light list: the model's own lights on/off, and a few editable lights with a shadow section.
	void DrawLightControls(editor::ModelViewerRequest& request, ui::WidgetTable* widgets)
	{
		const bool isLightsSectionOpen = ImGui::CollapsingHeader("Lights");
		ui::RecordWidget(widgets, "ModelViewerPanel/CollapsingHeader/Lights");
		ui::ItemTooltip("Show or hide the lights and the shadow settings.");

		if (!isLightsSectionOpen)
		{
			return;
		}

		ImGui::Checkbox("Use the model's lights", &request.m_UsesModelLights);
		ui::RecordWidget(widgets, "ModelViewerPanel/Checkbox/Use the model's lights");
		ui::ItemTooltip("Light the model with the lights stored in its glTF file (KHR_lights_punctual).");

		for (u32 index = 0; index < editor::PANEL_LIGHT_COUNT; ++index)
		{
			editor::PanelLight& light = request.m_Lights[index];
			ImGui::PushID(static_cast<int>(index));
			char title[32];
			std::snprintf(title, sizeof title, "Light %u", index + 1);
			ImGui::Checkbox("##enabled", &light.m_IsEnabled);
			ui::RecordWidget(widgets, "ModelViewerPanel/Checkbox/##enabled");
			ui::ItemTooltip("Switch this light on or off.");
			ImGui::SameLine();
			const bool isLightOpen = ImGui::TreeNode(title);
			ui::RecordWidget(widgets, "ModelViewerPanel/TreeNode/(dynamic)");
			ui::ItemTooltip("Show or hide the settings of this light.");

			if (isLightOpen)
			{
				DrawLightSettings(light, widgets);

				ImGui::TreePop();
			}

			ImGui::PopID();
		}

		DrawShadowControls(request, widgets);
	}
} // namespace

namespace editor
{
	bool ScanAssetFolder(const char* folder, const std::vector<std::string>& extensions, std::vector<std::string>& names)
	{
		names.clear();

		if (folder == nullptr || folder[0] == '\0')
		{
			return true;
		}

		std::error_code error;
		const std::string plain(UnquotedPath(folder));
		const std::filesystem::path folderPath(reinterpret_cast<const char8_t*>(plain.c_str()));

		std::filesystem::directory_iterator entry(folderPath, error);

		if (error)
		{
			// not a folder the file system knows: a package folder, listed by its manifest
			std::string manifest;

			if (!editor::ReadBundledText((plain + "/" + ASSET_MANIFEST_NAME).c_str(), manifest))
			{
				return false;
			}

			AppendManifestNames(manifest, extensions, names);

			return true;
		}

		for (; entry != std::filesystem::directory_iterator(); entry.increment(error))
		{
			// a failed construction leaves the end iterator; a failed increment sets the error: stop on either
			if (error)
			{
				break;
			}

			std::error_code statusError;

			if (!entry->is_regular_file(statusError))
			{
				continue;
			}

			const std::string extension = LowercaseExtension(entry->path());

			if (std::find(extensions.begin(), extensions.end(), extension) != extensions.end())
			{
				names.push_back(ToUTF8(entry->path().filename()));
			}
		}

		std::sort(names.begin(), names.end());

		// a listing that broke off, a share that went away, is not the folder's content
		return !error;
	}

	void AppendManifestNames
	(
		std::string_view manifest,
		const std::vector<std::string>& extensions,
		std::vector<std::string>& names
	)
	{
		while (!manifest.empty())
		{
			const size_t lineEnd = manifest.find('\n');
			std::string_view line = manifest.substr(0, lineEnd);
			manifest.remove_prefix(lineEnd == std::string_view::npos ? manifest.size() : lineEnd + 1);

			const bool hasCarriageReturn = line.ends_with('\r');

			if (hasCarriageReturn)
			{
				line.remove_suffix(1);
			}

			const bool isSkipped = line.empty() ? true : line.starts_with('#');

			if (isSkipped)
			{
				continue;
			}

			const std::filesystem::path path(reinterpret_cast<const char8_t*>(std::string(line).c_str()));
			const std::string extension = LowercaseExtension(path);

			if (std::find(extensions.begin(), extensions.end(), extension) != extensions.end())
			{
				names.emplace_back(line);
			}
		}

		std::sort(names.begin(), names.end());
	}

	bool JoinAssetPath(const char* folder, const char* name, char* out, u32 capacity)
	{
		const std::string_view plain = UnquotedPath(folder);
		const int written = std::snprintf(out, capacity, "%.*s/%s", static_cast<int>(plain.size()), plain.data(), name);

		return written > 0 && static_cast<u32>(written) < capacity;
	}

	std::string DescribeModelWarnings(const std::vector<std::string>& warnings)
	{
		constexpr size_t SHOWN_WARNING_COUNT = 4; // the picture keeps its room
		const size_t shownCount = std::min(warnings.size(), SHOWN_WARNING_COUNT);
		std::string text;

		for (size_t i = 0; i < shownCount; ++i)
		{
			text += (i == 0 ? "" : "\n") + warnings[i];
		}

		if (warnings.size() > shownCount)
		{
			text += "\n(and " + std::to_string(warnings.size() - shownCount) + " more)";
		}

		return text;
	}

	void ReportModelWarnings(ModelViewerPanel& panel, const std::vector<std::string>& warnings)
	{
		panel.m_Status = DescribeModelWarnings(warnings);
		panel.m_NewWarnings = warnings;
	}

	bool SelectAssetFile(const char* folder, const char* name, i32 selectedIndex, i32& index, char* path, u32 capacity)
	{
		char candidate[ASSET_PATH_CAPACITY];
		const u32 candidateCapacity = std::min(capacity, ASSET_PATH_CAPACITY);

		if (!JoinAssetPath(folder, name, candidate, candidateCapacity))
		{
			return false;
		}

		CopyText(path, capacity, candidate);
		index = selectedIndex;

		return true;
	}

	// The width the names beside the fields need.
	static f32 ControlLabelRoom()
	{
		f32 widest = 0.0f;

		for (const char* const label : LONGEST_CONTROL_LABELS)
		{
			widest = std::max(widest, ImGui::CalcTextSize(label).x);
		}

		return widest + ImGui::GetStyle().ItemInnerSpacing.x;
	}

	static bool DrawPicturePane(ModelViewerPanel& panel)
	{
		// A narrow dock stacks the picture above the scrollable controls.
		const ImVec2 available = ImGui::GetContentRegionAvail();
		// Stacked only in a tall, narrow dock; otherwise the picture is at the left, as wide as the dock is high where the names
		// beside the narrowest fields leave the room.
		const f32 minimumWidth = ui::Scaled(CONTROLS_WIDTH + MIN_PICTURE_WIDTH);
		const bool stackControls = available.x < minimumWidth && available.y > available.x;

		if (stackControls)
		{
			ImGui::BeginChild("picture", ImVec2(0.0f, available.y * 0.6f));
		}
		else
		{
			const ImGuiStyle& style = ImGui::GetStyle();
			const f32 besideControls = available.x - ui::Scaled(CONTROLS_WIDTH) - style.ItemSpacing.x;
			const f32 narrowestControls = ControlLabelRoom() + ui::Scaled(CONTROLS_MIN_ITEM_WIDTH) + style.ScrollbarSize;
			const f32 besideNarrowest =
				std::max(available.x - narrowestControls - style.ItemSpacing.x, ui::Scaled(NARROWEST_PICTURE));

			const f32 square = std::min(std::min(available.y, available.x * 0.45f), besideNarrowest);
			ImGui::BeginChild("picture", ImVec2(std::max(besideControls, square), 0.0f));
		}

		const ImVec2 pictureAvailable = ImGui::GetContentRegionAvail();
		const ImVec2 framebufferScale = ImGui::GetIO().DisplayFramebufferScale;
		panel.m_PanelWidth = static_cast<u32>(std::max(pictureAvailable.x * framebufferScale.x, 0.0f));

		panel.m_PanelHeight = static_cast<u32>(std::max(pictureAvailable.y * framebufferScale.y, 0.0f));

		if (panel.m_Texture != 0 && panel.m_TextureWidth != 0 && panel.m_TextureHeight != 0)
		{
			const f32 aspect = static_cast<f32>(panel.m_TextureWidth) / static_cast<f32>(panel.m_TextureHeight);

			const f32 width = std::max(std::min(pictureAvailable.x, pictureAvailable.y * aspect), 1.0f);

			const ImVec2 size(width, width / aspect);
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			ImGui::Image(ImTextureRef(static_cast<ImTextureID>(panel.m_Texture)), size);
			ControlViewerCamera(panel, origin, size);
		}
		else
		{
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextDisabled
			(
				"%s",
				panel.m_IsRendererAvailable
					? "waiting for the first picture"
					: "no 3D picture: GPU or shaders unavailable"
			);

			ImGui::PopTextWrapPos();
		}

		ImGui::EndChild();

		return stackControls;
	}

	static void DrawFolderInputs(ModelViewerPanel& panel)
	{
		bool folderEdited = ImGui::InputText("Model folder", panel.m_ModelFolder, ASSET_PATH_CAPACITY);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/InputText/Model folder");

		if (panel.m_ModelFolderRect != nullptr)
		{
			const ImVec2 min = ImGui::GetItemRectMin();
			const ImVec2 max = ImGui::GetItemRectMax();
			*panel.m_ModelFolderRect =
			{
				.min = { .x = min.x, .y = min.y },
				.max = { .x = max.x, .y = max.y },
			};
		}

		ui::ItemTooltip("Folder searched for .gltf and .glb files. It starts as PRISMLAB_MODELS when that is set, else as the "
						"bundled Assets folder, if any. Editing it goes back to the built-in model and sky.");

		folderEdited |= ImGui::InputText("Environment folder", panel.m_EnvironmentFolder, ASSET_PATH_CAPACITY);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/InputText/Environment folder");

		ui::ItemTooltip
		(
			"Folder searched for .hdr and .exr files. It starts as PRISMLAB_ENVIRONMENTS when that is set, else as the "
			"bundled Assets folder, if any. Editing it goes back to the built-in model and sky."
		);

		if (folderEdited)
		{
			RescanAssetFolders(panel);
		}
	}

	static void DrawAssetCombos(ModelViewerPanel& panel, ModelViewerRequest& request)
	{
		const bool isModelPicked = DrawFileCombo
		(
			"Model",
			"(built-in sphere)",
			panel.m_ModelFolder,
			MODEL_EXTENSIONS,
			panel.m_ModelFileNames,
			panel.m_IsModelFolderUnlisted,
			panel.m_ModelIndex,
			request.m_ModelPath,
			"Model to show: the built-in spheres or a file from the model folder. "
			"A change waits while the Outliner scene has unsaved edits.",
			panel.m_Widgets,
			"ModelViewerPanel/BeginCombo/Model"
		);

		if (isModelPicked)
		{
			++request.m_ModelPickCount;
		}

		const bool isEnvironmentPicked = DrawFileCombo
		(
			"Environment",
			"(procedural sky)",
			panel.m_EnvironmentFolder,
			ENVIRONMENT_EXTENSIONS,
			panel.m_EnvironmentFileNames,
			panel.m_IsEnvironmentFolderUnlisted,
			panel.m_EnvironmentIndex,
			request.m_EnvironmentPath,
			"Surroundings that light the model: the procedural sky or a .hdr or .exr file from the environment folder.",
			panel.m_Widgets,
			"ModelViewerPanel/BeginCombo/Environment"
		);

		if (isEnvironmentPicked)
		{
			++request.m_EnvironmentPickCount;
		}

		// below both lists: opening one reads its folder again, and a line above them would move them then
		if (panel.m_IsModelFolderUnlisted)
		{
			ImGui::TextDisabled("Cannot list the model folder.");
		}

		if (panel.m_IsEnvironmentFolderUnlisted)
		{
			ImGui::TextDisabled("Cannot list the environment folder.");
		}
	}

	// A typed "nan" passes the range of a field, because no comparison with it is true: the value before it stays.
	static void KeepNumber(f32& value, f32 before)
	{
		if (std::isnan(value))
		{
			value = before;
		}
	}

	// KeepNumber for every value of the request that a field writes.
	static void KeepNumbers(ModelViewerRequest& request, const ModelViewerRequest& before)
	{
		KeepNumber(request.m_Exposure, before.m_Exposure);
		KeepNumber(request.m_Bloom.m_Intensity, before.m_Bloom.m_Intensity);
		KeepNumber(request.m_EnvironmentRotation, before.m_EnvironmentRotation);
		KeepNumber(request.m_ShadowDepthBiasTexels, before.m_ShadowDepthBiasTexels);
		KeepNumber(request.m_ShadowNormalBiasTexels, before.m_ShadowNormalBiasTexels);

		for (u32 index = 0; index < PANEL_LIGHT_COUNT; ++index)
		{
			PanelLight& light = request.m_Lights[index];
			const PanelLight& lightBefore = before.m_Lights[index];
			KeepNumber(light.m_Color[0], lightBefore.m_Color[0]);
			KeepNumber(light.m_Color[1], lightBefore.m_Color[1]);
			KeepNumber(light.m_Color[2], lightBefore.m_Color[2]);
			KeepNumber(light.m_Intensity, lightBefore.m_Intensity);
			KeepNumber(light.m_AzimuthDegrees, lightBefore.m_AzimuthDegrees);
			KeepNumber(light.m_ElevationDegrees, lightBefore.m_ElevationDegrees);
			KeepNumber(light.m_DistanceRadii, lightBefore.m_DistanceRadii);
			KeepNumber(light.m_OuterConeDegrees, lightBefore.m_OuterConeDegrees);
		}
	}

	static void DrawMaterialAndLookControls(ModelViewerPanel& panel, ModelViewerRequest& request)
	{
		ImGui::BeginDisabled(!panel.m_HasGraphMaterial);
		int materialSource = request.m_UsesGraphMaterial && panel.m_HasGraphMaterial ? 1 : 0;
		ImGui::RadioButton("Model materials", &materialSource, 0);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/RadioButton/Model materials");
		ui::ItemTooltip("Shade the model with its own materials.");
		ImGui::SameLine();
		ImGui::RadioButton("Open material graph", &materialSource, 1);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/RadioButton/Open material graph");
		ui::ItemTooltip("Shade the model with the open material graph; needs a compiled material graph.");

		// Without a compiled material the choice waits for the next one.
		if (panel.m_HasGraphMaterial)
		{
			request.m_UsesGraphMaterial = materialSource == 1;
		}

		ImGui::EndDisabled();
		ImGui::SliderFloat("Exposure", &request.m_Exposure, 0.1f, 8.0f, "%.2f", ImGuiSliderFlags_Logarithmic | CLAMP_TYPED);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/SliderFloat/Exposure");

		ui::ItemTooltip("Brightness factor applied before the tone curve, 0.1 to 8 on a logarithmic scale; 1 is the default.");

		ImGui::Checkbox("Bloom", &request.m_Bloom.m_IsEnabled);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/Checkbox/Bloom");
		ui::ItemTooltip("Let bright parts of the picture glow.");

		ImGui::BeginDisabled(!request.m_Bloom.m_IsEnabled);
		ImGui::SliderFloat("Bloom strength", &request.m_Bloom.m_Intensity, 0.0f, 1.0f, "%.3f", CLAMP_TYPED);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/SliderFloat/Bloom strength");
		ui::ItemTooltip("Share of the blurred light added to the picture, 0 to 1; 0.08 is the default.");
		ImGui::EndDisabled();

		ImGui::SliderFloat("Environment rotation", &request.m_EnvironmentRotation, 0.0f, 360.0f, "%.0f deg", CLAMP_TYPED);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/SliderFloat/Environment rotation");

		ui::ItemTooltip("Rotate the background and image-based lighting around the model, 0 to 360 degrees.");

		ImGui::Checkbox("Orbit", &request.m_IsOrbiting);
		ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/Checkbox/Orbit");
		ui::ItemTooltip
		(
			"Turn the camera around the model by itself, about 29 degrees per second; it waits while the picture is "
			"dragged."
		);

		DrawLightControls(request, panel.m_Widgets);
	}

	std::string ListedModelPath(const ModelViewerPanel& panel, const std::string& path)
	{
		const i32 index = FindModelIndex(panel, path);

		if (index < 0)
		{
			return path;
		}

		char listed[ASSET_PATH_CAPACITY] = {};
		const char* const name = panel.m_ModelFileNames[static_cast<size_t>(index)].c_str();
		const bool isJoined = JoinAssetPath(panel.m_ModelFolder, name, listed, sizeof listed);

		return isJoined ? std::string(listed) : path;
	}

	void ChooseModel(ModelViewerPanel& panel, const std::string& path)
	{
		if (path.size() >= sizeof panel.m_Request.m_ModelPath)
		{
			CORE_LOG_WARNING("editor: %s is too long for an asset path", path.c_str());

			return;
		}

		CopyText(panel.m_Request.m_ModelPath, sizeof panel.m_Request.m_ModelPath, path.c_str());
		panel.m_ModelIndex = FindModelIndex(panel, path);
		++panel.m_Request.m_ModelPickCount;
	}

	void DrawModelViewerPanel(ModelViewerPanel& panel)
	{
		panel.m_IsPictureHeld = false; // set again below while the picture is drawn and held

		if (!ImGui::Begin("Model Viewer"))
		{
			panel.m_WantsPicture = false;
			ImGui::End();

			return;
		}

		panel.m_WantsPicture = true;

		if (!panel.m_IsScanned)
		{
			const std::string bundledFolder = FindBundledAssetFolder();
			SetStartFolder(panel.m_ModelFolder, "PRISMLAB_MODELS", bundledFolder);
			SetStartFolder(panel.m_EnvironmentFolder, "PRISMLAB_ENVIRONMENTS", bundledFolder);

			RescanAssetFolders(panel);
		}

		ModelViewerRequest& request = panel.m_Request;
		const bool stackControls = DrawPicturePane(panel);

		if (!stackControls)
		{
			ImGui::SameLine();
		}

		ImGui::BeginChild("controls", ImVec2(0.0f, 0.0f)); // the rest of the dock
		// In a narrow dock the fields give way, so that the names beside them are not cut.
		const f32 fieldRoom = ImGui::GetContentRegionAvail().x - ControlLabelRoom();
		ImGui::PushItemWidth(std::clamp(fieldRoom, ui::Scaled(CONTROLS_MIN_ITEM_WIDTH), ui::Scaled(CONTROLS_ITEM_WIDTH)));
		DrawFolderInputs(panel);

		DrawAssetCombos(panel, request);

		const ModelViewerRequest before = request;
		DrawMaterialAndLookControls(panel, request);
		KeepNumbers(request, before);

		const bool hasModelFiles = !panel.m_ModelFileNames.empty();
		const bool hasEnvironmentFiles = !panel.m_EnvironmentFileNames.empty();

		if (!hasModelFiles && !hasEnvironmentFiles)
		{
			ImGui::TextDisabled("No files: set PRISMLAB_MODELS / PRISMLAB_ENVIRONMENTS or type a folder above.");
		}

		if (!panel.m_Status.empty())
		{
			ImGui::TextWrapped("%s", panel.m_Status.c_str());
		}

		if (!panel.m_EnvironmentError.empty())
		{
			ImGui::TextWrapped("%s", panel.m_EnvironmentError.c_str());
		}

		ImGui::PopItemWidth();
		ImGui::EndChild();
		ImGui::End();
	}
} // namespace editor
