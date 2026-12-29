// Source/Editor/ModelViewerPanel.h
// "Model Viewer" dock panel: the editor side of the renderer's PBR model viewer.
//
// The viewer has a glTF model, image based lighting and a material graph assigned to the model.
//
// How it works:
//   - The panel only holds the user's choices (ModelViewerRequest, the camera) and the picture the host got back.
//   - EditorHostPictures.cpp hands them to the renderer (ModelViewerGPU.h) and stores the texture here.
//   - This is the same split as the Renderer Stress panel and StressGPU.h.
//   - Without a picture the panel says what it needs.
//
// Mouse on the picture:
//   - A left drag that starts on it orbits the camera (the Orbit turn waits meanwhile).
//   - The wheel zooms.
//   - A double click goes back to the first view.
//
// Asset folders:
//   - They hold models (.gltf/.glb) and environments (Radiance .hdr or OpenEXR .exr).
//   - They start from the environment variables PRISMLAB_MODELS and PRISMLAB_ENVIRONMENTS.
//   - Each unset one starts from the bundled Assets folder.
//   - The panel's folder fields change them.

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Render/CameraControls.h"
#include "Render/ViewerBloom.h"
#include "UI/CanvasMath.h"

namespace ui
{
	struct WidgetTable;
} // namespace ui

namespace editor
{

	inline constexpr u32 ASSET_PATH_CAPACITY = 260;

	// the built-in model (empty model path): spheres, metallic down the rows, roughness along the columns
	inline constexpr u32 MATERIAL_GRID_COLUMNS = 5;
	inline constexpr u32 MATERIAL_GRID_ROWS = 5;

	// lights the panel can edit (the renderer's table holds more: the model's own come on top)
	inline constexpr u32 PANEL_LIGHT_COUNT = 4;

	enum class PanelLightType : i32
	{
		DIRECTIONAL,
		POINT,
		SPOT,
	};

	// One light the user edits. Directions are angles around the model so nothing depends on the model's size: the light sits
	// (point, spot) or comes from (directional) the direction given by azimuth and elevation, spots aim at the model's centre.
	struct PanelLight
	{
		bool m_IsEnabled = false;
		PanelLightType m_Type = PanelLightType::DIRECTIONAL;
		bool m_CastsShadow = true; // directional lights only
		f32 m_Color[4] = { 1.0f, 0.96f, 0.9f, 1.0f }; // linear RGBA, alpha unused
		// lux (directional) or candela per squared model radius (point, spot)
		f32 m_Intensity = 3.0f;
		f32 m_AzimuthDegrees = 45.0f; // around the up axis, 0 = towards +Z
		f32 m_ElevationDegrees = 45.0f; // above the horizon
		f32 m_DistanceRadii = 2.0f; // point, spot: distance from the model centre in bounding radii
		f32 m_OuterConeDegrees = 30.0f; // spot
	};

	// What the renderer is asked to draw. Plain data, no ImGui, so the renderer side can take it as it is.
	struct ModelViewerRequest
	{
		char m_ModelPath[ASSET_PATH_CAPACITY] = {}; // empty = the built-in material grid
		// Goes up with every pick of a model (a Model list entry, ChooseModel), also of the one already chosen: a model that
		// failed to load is read again.
		u32 m_ModelPickCount = 0;
		char m_EnvironmentPath[ASSET_PATH_CAPACITY] = {}; // empty = the procedural sky
		// Goes up with every pick in the Environment list, also of the one already chosen: an environment that failed to load is
		// read again.
		u32 m_EnvironmentPickCount = 0;
		// false = the model's own materials, true = the open material graph
		bool m_UsesGraphMaterial = false;
		f32 m_Exposure = 1.0f;
		render::ViewerBloomSettings m_Bloom;
		f32 m_EnvironmentRotation = 0.0f; // degrees around the up axis
		bool m_IsOrbiting = true;
		// Direct lights (they add to the image based lighting) and the shadow map of the first shadow-casting directional light.
		bool m_UsesModelLights = true; // the glTF file's own KHR_lights_punctual lights
		PanelLight m_Lights[PANEL_LIGHT_COUNT];
		bool m_IsShadowEnabled = true;
		f32 m_ShadowDepthBiasTexels = 2.0f;
		f32 m_ShadowNormalBiasTexels = 2.0f;
		i32 m_ShadowPcfRadius = 1; // 0 = hard, 1 = 3 x 3 taps, 2 = 5 x 5, 3 = 7 x 7
	};

	struct ModelViewerPanel
	{
		ModelViewerRequest m_Request;
		// The camera: the mouse on the picture changes it, and the host turns its yaw while Orbit is on.
		render::ViewerOrbit m_Orbit;
		bool m_IsPictureHeld = false; // the left button holds the picture: the Orbit turn waits
		char m_ModelFolder[ASSET_PATH_CAPACITY] = {};
		char m_EnvironmentFolder[ASSET_PATH_CAPACITY] = {};
		std::vector<std::string> m_ModelFileNames; // file names found in m_ModelFolder
		std::vector<std::string> m_EnvironmentFileNames;
		i32 m_ModelIndex = -1;
		i32 m_EnvironmentIndex = -1;
		bool m_IsScanned = false;
		// a folder that could not be listed, said below its field
		bool m_IsModelFolderUnlisted = false;
		bool m_IsEnvironmentFolderUnlisted = false;
		bool m_WantsPicture = false; // the panel is visible: the host should render
		u64 m_Texture = 0; // ImTextureID written by the host, 0 = none
		u32 m_TextureWidth = 0;
		u32 m_TextureHeight = 0;
		// room for the picture in framebuffer pixels, written by the panel; 0 = not drawn yet
		u32 m_PanelWidth = 0;
		u32 m_PanelHeight = 0;
		bool m_IsRendererAvailable = false; // written by the host once the renderer's viewer exists
		std::string m_Status; // last problem or warning of the model or its material, written by the host
		// all warnings of the last import, until the workspace has put them into the Log
		std::vector<std::string> m_NewWarnings;
		std::string m_EnvironmentError; // why the chosen environment is not shown, written by the host
		// written by the workspace: the open document has a compiled material
		bool m_HasGraphMaterial = false;
		// written by the host: Workspace::m_DocumentSerial of the document whose material is given to the viewer
		u32 m_MaterialDocumentSerial = 0;
		ui::Rect* m_ModelFolderRect = nullptr; // optional location of the folder field
		// not owned; set by the workspace: where the panel records its named controls for the tour pointer (UI/WidgetTable.h)
		ui::WidgetTable* m_Widgets = nullptr;
	};

	// Lists `folder` into `names`: files whose extension is one of `extensions` (lower case, with the dot), sorted by name.
	// False when the folder could not be listed. Quotes around the folder are taken off.
	bool ScanAssetFolder(const char* folder, const std::vector<std::string>& extensions, std::vector<std::string>& names);

	// Adds the manifest's names with one of `extensions` to `names` and sorts them: the listing of a package folder.
	void AppendManifestNames
	(
		std::string_view manifest,
		const std::vector<std::string>& extensions,
		std::vector<std::string>& names
	);

	// Joins a folder and a file name with one forward slash into `path`; returns false when it does not fit.
	bool JoinAssetPath(const char* folder, const char* name, char* path, u32 capacity);

	// Changes the selection only when its complete path fits in the destination.
	bool SelectAssetFile(const char* folder, const char* name, i32 selectedIndex, i32& index, char* path, u32 capacity);

	// The warnings of a model's import as the lines of a status: the first ones, then how many more there are.
	std::string DescribeModelWarnings(const std::vector<std::string>& warnings);

	// Shows the warnings of the import that just ended (none: clears the status) and keeps all of them for the Log.
	void ReportModelWarnings(ModelViewerPanel& panel, const std::vector<std::string>& warnings);

	// `path` as the Model list spells it when the list holds that file, else unchanged: the folder of the list may be relative
	// to the working folder. A model is known by its text, so another spelling of the shown one counts as another model.
	std::string ListedModelPath(const ModelViewerPanel& panel, const std::string& path);

	// Makes the model at `path` the chosen one, "" for the built-in model, as a click in the Model list does.
	// A path that does not fit leaves the choice as it is.
	void ChooseModel(ModelViewerPanel& panel, const std::string& path);

	void DrawModelViewerPanel(ModelViewerPanel& panel);
} // namespace editor
