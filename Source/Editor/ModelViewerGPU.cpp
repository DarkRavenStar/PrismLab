// Source/Editor/ModelViewerGPU.cpp
// Viewer created on first use on the shared device; the model and environment are re-uploaded only when the request's choice
// changes.

#include "Editor/ModelViewerGPU.h"

#include <algorithm>
#include <cmath>

#include "SDL3/SDL.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/BundledModel.h"
#include "Editor/Document.h"
#include "Editor/EditorGPU.h"
#include "Editor/ModelViewerPanel.h"
#include "Editor/OutlinerPanel.h"
#include "Editor/ViewerLighting.h"
#include "Render/GLTFImport.h"
#include "Render/IBL.h"
#include "Render/ImageDecode.h"
#include "Render/TextureUpload.h"
#include "Render/UI/SDLTextureUpload.h"

namespace
{
	constexpr f32 ORBIT_RADIANS_PER_SECOND = 0.5f;
	constexpr f32 DEGREES_TO_RADIANS = 3.14159265f / 180.0f;
	constexpr const char* NO_MODEL_PATH = "\x01"; // as m_LoadedModelPath: matches no requested path
	constexpr const char* MODEL_WAITING_STATUS = "model: the Outliner has unsaved edits, save or discard them there";
	constexpr const char* MODEL_LOADING_STATUS = "Loading model...";
	constexpr const char* MODEL_DROPPED_STATUS = "model: the loaded scene is kept; choose the other model again to show it";
	constexpr const char* MODEL_ERROR_PREFIX = "model: "; // starts a status about the model that was chosen
	constexpr const char* MATERIAL_ERROR_PREFIX = "material graph: "; // starts a status about the graph material
	// The viewer's one graph material in the shader service. One key for every version of it: a new request then replaces the one
	// before it in the compile queue, and its result takes the same slot.
	constexpr u64 GRAPH_MATERIAL_SHADER_KEY = 1;
	// A model loaded inside the frame (tours, demos, captures, headless runs) holds that frame until its textures are encoded, so
	// it takes the fastest encoder preset; a model loaded in the background keeps the viewer's default quality.
	constexpr render::CompressionQuality IN_FRAME_LOAD_QUALITY = render::CompressionQuality::FAST;

	bool CreateModelViewerGPU(editor::ModelViewerGPU& gpu, editor::EditorGPU& editorGpu)
	{
		gpu.m_HasTriedCreate = true;

		if (!editor::EnsureEditorGPU(editorGpu))
		{
			CORE_LOG_INFO("model viewer: no GPU device");

			return false;
		}

		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);

		if (!render::CreateModelViewer
		(
			gpu.m_Viewer,
			editorGpu.m_Device,
			gpu.m_SizeTracker.m_CurrentWidth,
			gpu.m_SizeTracker.m_CurrentHeight,
			shaderDirectory,
			editorGpu.m_Context.m_Allocator
		))
		{
			CORE_LOG_INFO("model viewer: shaders not found in %s", shaderDirectory);

			return false;
		}

		gpu.m_Allocator = editorGpu.m_Context.m_Allocator;
		gpu.m_IsReady = true;

		return true;
	}

	// Uploads the image of graph slot `slot` to the viewer. False when the model has no image there or the upload failed
	// (logged).
	bool BindModelImageToGraphSlot
	(
		editor::ModelViewerGPU& gpu,
		const render::ModelAsset& model,
		u32 slot,
		jobs::JobSystem* jobs,
		const std::vector<render::PreparedModelImage>* prepared
	)
	{
		const std::size_t imageCount = model.m_Images.size();

		if (slot >= imageCount)
		{
			return false;
		}

		const render::ModelImage& image = model.m_Images[slot];
		const bool hasPixels = !image.m_Rgba.empty();

		if (!hasPixels)
		{
			return false;
		}

		const bool isPrepared = prepared != nullptr && slot < prepared->size();
		const render::PreparedModelImage* const levels = isPrepared ? &(*prepared)[slot] : nullptr;
		const bool isUploaded = render::ViewerSetGraphTexture(gpu.m_Viewer, slot, image, jobs, levels);

		if (!isUploaded)
		{
			CORE_LOG_INFO("model viewer: graph texture %u was not uploaded", slot);
		}

		return isUploaded;
	}

	// The graph's ImageTexture nodes name a slot, and the document holds no image of its own: slot k samples the k-th image of the
	// loaded model (a slot without one reads white). Called once per model, after ViewerSetModel; every slot the model does not
	// fill is cleared, so no texture of the previous model stays bound. `prepared` (may be null): ModelLoad::m_GraphPrepared, the
	// mip levels made off this thread.
	void BindModelImagesToGraph
	(
		editor::ModelViewerGPU& gpu,
		const render::ModelAsset& model,
		jobs::JobSystem* jobs,
		const std::vector<render::PreparedModelImage>* prepared
	)
	{
		for (u32 slot = 0; slot < render::MATERIAL_TEXTURE_SLOT_COUNT; ++slot)
		{
			const bool isBound = BindModelImageToGraphSlot(gpu, model, slot, jobs, prepared);

			if (!isBound)
			{
				render::ViewerClearGraphTexture(gpu.m_Viewer, slot);
			}
		}
	}

	// Loads the glTF at `path`, or the material grid when the path is empty; false (with panel.m_Status set) on failure.
	// The load returns when it is done. `jobs` (may be null) is where the model's texture blocks encode in parallel; without it
	// they encode one after the other on this thread (minutes for a model of 4K textures on a phone).
	bool LoadModel
	(
		editor::ModelViewerGPU& gpu,
		editor::ModelViewerPanel& panel,
		editor::OutlinerPanel* outliner,
		const char* path,
		jobs::JobSystem* jobs
	)
	{
		panel.m_Status.clear();
		render::ModelAsset model;

		if (path[0] == '\0')
		{
			model = render::MakeMaterialGridModel(editor::MATERIAL_GRID_COLUMNS, editor::MATERIAL_GRID_ROWS);
		}
		else
		{
			render::GLTFReport report;

			if (!editor::ImportBundledGLTF(path, model, report))
			{
				panel.m_Status = "model: " + report.m_Error;

				return false;
			}

			editor::ReportModelWarnings(panel, report.m_Warnings);
		}

		if (!render::ViewerSetModel(gpu.m_Viewer, model, jobs, nullptr, gpu.m_Allocator))
		{
			panel.m_Status = "model: viewer rejected the model";

			return false;
		}

		BindModelImagesToGraph(gpu, model, jobs, nullptr);

		if (outliner != nullptr)
		{
			// The outliner shows (and edits) the model's node hierarchy; its world matrices are sent to the viewer every frame they change.
			editor::SetOutlinerModel(*outliner, model, path);
			outliner->m_TransformVersionSent = 0;
		}

		return true;
	}

	// A viewer made again after a lost device holds no model. When the chosen model is not the one the Outliner scene was
	// filled from (the choice waits over unsaved edits, or did not load), nothing else brings the scene's model back: it is
	// loaded here, inside this frame, and the scene stays as it is.
	void RestoreShownModel
	(
		editor::ModelViewerGPU& gpu,
		editor::ModelViewerPanel& panel,
		editor::OutlinerPanel& outliner,
		jobs::JobSystem* jobs
	)
	{
		const bool hasSceneModel = outliner.m_ModelKey != editor::OUTLINER_MODEL_KEY_NONE;
		const bool isChosen = outliner.m_ModelKey == panel.m_Request.m_ModelPath;
		const bool isRestoreDue = !gpu.m_IsLoaded && hasSceneModel && !isChosen;

		if (isRestoreDue)
		{
			// SetOutlinerModel keeps a scene filled from this key: LoadModel only uploads the model and has the matrices sent again
			LoadModel(gpu, panel, &outliner, outliner.m_ModelKey.c_str(), jobs);
		}
	}

	// A scene loaded from a file after a model was chosen stays: the choice goes back to the model on screen, so choosing
	// the other one again is a new choice.
	void DropOutdatedModelChoice(editor::ModelViewerGPU& gpu, editor::ModelViewerPanel& panel, editor::OutlinerPanel& outliner)
	{
		editor::ModelViewerRequest& request = panel.m_Request;

		if (gpu.m_ChosenModelPath != request.m_ModelPath)
		{
			gpu.m_ChosenModelPath = request.m_ModelPath;
			outliner.m_IsModelChoiceOutdated = false;

			return;
		}

		const bool hasSceneModel = outliner.m_ModelKey != editor::OUTLINER_MODEL_KEY_NONE;
		const bool isOtherModel = outliner.m_ModelKey != request.m_ModelPath;
		const bool isDropDue = outliner.m_IsModelChoiceOutdated && hasSceneModel && isOtherModel;

		if (!isDropDue)
		{
			return;
		}

		editor::ChooseModel(panel, outliner.m_ModelKey);
		gpu.m_ChosenModelPath = outliner.m_ModelKey;
		gpu.m_LoadedModelPath = outliner.m_ModelKey; // it is on screen: nothing to load
		gpu.m_HasModelLoadFailed = false;
		panel.m_Status = MODEL_DROPPED_STATUS;
	}

	// A model that failed to load is due again when it is picked again; without a new pick it stays as it is.
	void RetryFailedModelOnNewPick(editor::ModelViewerGPU& gpu, const editor::ModelViewerRequest& request)
	{
		const bool isNewPick = gpu.m_SeenModelPickCount != request.m_ModelPickCount;
		gpu.m_SeenModelPickCount = request.m_ModelPickCount;
		const bool isFailedOne = gpu.m_HasModelLoadFailed && gpu.m_LoadedModelPath == request.m_ModelPath;
		const bool isRetryDue = isNewPick && isFailedOne;

		if (isRetryDue)
		{
			gpu.m_LoadedModelPath = NO_MODEL_PATH;
			gpu.m_HasModelLoadFailed = false;
		}
	}

	// Starts (or replaces) the background load of the request's model file.
	void StartModelLoad(editor::ModelViewerGPU& gpu, editor::ModelViewerPanel& panel)
	{
		if (gpu.m_ModelLoad == nullptr)
		{
			gpu.m_ModelLoad = std::make_unique<editor::ModelLoad>();
		}

		editor::ModelLoadSettings settings;
		settings.m_CacheDirectory = gpu.m_Viewer.m_TextureCacheDirectory;
		settings.m_Quality = gpu.m_Viewer.m_TextureQuality;

		if (gpu.m_Viewer.m_IsTextureCompressionEnabled)
		{
			settings.m_Support = render::QueryTextureCodecSupport(gpu.m_Viewer.m_Device->m_Capabilities);
		}

		editor::RequestModelLoad(*gpu.m_ModelLoad, panel.m_Request.m_ModelPath, settings);
		panel.m_Status = MODEL_LOADING_STATUS;
	}

	// The background load of a file that is no longer chosen (the built-in model is, or the choice went back to the Outliner
	// scene's model) is told to stop: its result would only be dropped.
	void CancelUnchosenModelLoad(editor::ModelViewerGPU& gpu, const editor::ModelViewerRequest& request)
	{
		if (gpu.m_ModelLoad == nullptr)
		{
			return;
		}

		editor::ModelLoad& load = *gpu.m_ModelLoad;
		const std::string& loadingPath = load.m_HasPending ? load.m_PendingPath : load.m_Path;
		const bool isChosen = loadingPath == request.m_ModelPath;
		const bool isInFlight = editor::IsModelLoadInFlight(load);
		const bool isUnwanted = isInFlight && !isChosen;

		if (!isUnwanted)
		{
			return;
		}

		// Forget that this path was loaded, so that choosing the model again loads it. Nothing else resets the path when the
		// Outliner holds the new choice back (OutlinerMayTakeModel).
		if (gpu.m_LoadedModelPath == loadingPath)
		{
			gpu.m_LoadedModelPath = NO_MODEL_PATH;
		}

		editor::CancelModelLoad(load);
	}

	// Once per frame: advances the load and, when it is ready and still wanted, uploads it on this thread. Never waits.
	void UpdateBackgroundLoad
	(
		editor::ModelViewerGPU& gpu,
		editor::ModelViewerPanel& panel,
		editor::OutlinerPanel* outliner,
		jobs::JobSystem& jobSystem
	)
	{
		if (gpu.m_ModelLoad == nullptr)
		{
			return;
		}

		editor::ModelLoad& load = *gpu.m_ModelLoad;
		editor::UpdateModelLoad(load, jobSystem);

		if (load.m_Stage != editor::ModelLoadStage::READY && load.m_Stage != editor::ModelLoadStage::FAILED)
		{
			return;
		}

		if (load.m_Path != panel.m_Request.m_ModelPath)
		{
			// Forget that the dropped model was loaded, so that choosing it again loads it. Nothing else resets the path when
			// the Outliner holds the other choice back (OutlinerMayTakeModel).
			if (gpu.m_LoadedModelPath == load.m_Path)
			{
				gpu.m_LoadedModelPath = NO_MODEL_PATH;
			}

			editor::TakeModelLoadResult(load); // another model was chosen meanwhile

			return;
		}

		if (load.m_Stage == editor::ModelLoadStage::FAILED)
		{
			panel.m_Status = "model: " + load.m_Report.m_Error;
			gpu.m_HasModelLoadFailed = true;
			editor::TakeModelLoadResult(load);

			// The failed model no longer waits over unsaved edits: withdraw the question and a permission already given.
			if (outliner != nullptr)
			{
				outliner->m_IsModelChangeWaiting = false;
				outliner->m_IsModelChangeAllowed = false;
			}

			return;
		}

		// Ask the Outliner now and not when the load started: edits made while loading must not be lost.
		if (outliner != nullptr)
		{
			const bool mayTakeModel = editor::OutlinerMayTakeModel(*outliner, panel.m_Request.m_ModelPath, true);

			if (!mayTakeModel)
			{
				return;
			}
		}

		editor::ReportModelWarnings(panel, load.m_Report.m_Warnings);

		if (!render::ViewerSetModel(gpu.m_Viewer, load.m_Model, nullptr, &load.m_Prepared, gpu.m_Allocator))
		{
			panel.m_Status = "model: viewer rejected the model";
			gpu.m_HasModelLoadFailed = true;
		}
		else
		{
			BindModelImagesToGraph(gpu, load.m_Model, &jobSystem, &load.m_GraphPrepared);

			if (outliner != nullptr)
			{
				editor::SetOutlinerModel(*outliner, load.m_Model, load.m_Path.c_str());
				outliner->m_TransformVersionSent = 0;
			}
		}

		editor::TakeModelLoadResult(load);
	}

	// A Radiance .hdr or an OpenEXR image, told apart by its bytes.
	bool DecodeEnvironmentImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		render::ImageDecodeBuffers& pixels,
		core::Allocator allocator
	)
	{
		if (render::DecodeHDRImage(data, size, width, height, pixels, allocator))
		{
			return true;
		}

		return render::DecodeEXRImage(data, size, width, height, pixels, allocator);
	}

	// An environment image file as a cube map. false when it cannot be read.
	bool ReadEnvironmentCube(const char* path, core::Allocator allocator, render::EnvironmentCube& cube)
	{
		constexpr u32 HDR_CUBE_SIZE = 128;
		// The largest image as uncompressed half-float RGBA (OpenEXR) takes 8 bytes a pixel, a flat Radiance file 4.
		constexpr u64 MAX_ENVIRONMENT_FILE_BYTES = render::MAX_DECODED_IMAGE_PIXELS * 8;
		SDL_PathInfo pathInfo{};
		const bool hasInfo = SDL_GetPathInfo(path, &pathInfo);
		const bool isTooLarge = hasInfo && pathInfo.size > MAX_ENVIRONMENT_FILE_BYTES;
		size_t byteCount = 0;
		void* bytes = isTooLarge ? nullptr : SDL_LoadFile(path, &byteCount);
		render::ImageDecodeBuffers pixels;
		u32 width = 0;
		u32 height = 0;
		bool decoded = false;

		if (bytes != nullptr)
		{
			const u8* const encoded = static_cast<const u8*>(bytes);
			decoded = DecodeEnvironmentImage(encoded, byteCount, width, height, pixels, allocator);
		}

		SDL_free(bytes);

		if (!decoded)
		{
			return false;
		}

		render::ConvertEquirectangularToCube(pixels.m_Rgb.data(), width, height, 0.0f, HDR_CUBE_SIZE, cube);
		render::DestroyImageDecodeBuffers(allocator, pixels);

		return true;
	}

	// The environment the request names: a Radiance .hdr or OpenEXR file, or the procedural sky when the path is empty. false
	// (with panel.m_EnvironmentError set) when the file cannot be read; the previous environment then stays, and a viewer
	// that has none yet gets the sky. The lighting is baked on `jobs` when it is not nullptr, else on the calling thread.
	bool LoadEnvironment(editor::ModelViewerGPU& gpu, editor::ModelViewerPanel& panel, jobs::JobSystem* jobs)
	{
		constexpr u32 SKY_CUBE_SIZE = 256;
		render::EnvironmentCube cube;
		const char* path = panel.m_Request.m_EnvironmentPath;
		const bool isSky = path[0] == '\0';
		const bool isRead = isSky || ReadEnvironmentCube(path, gpu.m_Allocator, cube);

		if (isRead)
		{
			panel.m_EnvironmentError.clear(); // this one was read
		}
		else
		{
			panel.m_EnvironmentError = std::string("environment: cannot read ") + path + " (.hdr or .exr, at most " +
				std::to_string(render::MAX_DECODED_IMAGE_PIXELS) + " pixels)";

			if (gpu.m_IsLoaded)
			{
				return false;
			}
		}

		if (isSky || !isRead)
		{
			render::RenderSkyToCube(render::SkyDesc{}, SKY_CUBE_SIZE, cube);
		}

		render::BakedIBL ibl;
		editor::BakeViewerLighting(cube, jobs, ibl);
		const bool isSet = render::ViewerSetEnvironment(gpu.m_Viewer, ibl);

		return isRead && isSet;
	}

	// Takes the panel's lights out before a model may change, so that the model's own lights get the first slots of the table
	// and the picture does not depend on what was switched on first. UpdateLights puts them back.
	// Newest first: the light table reuses the slot freed last, so each light gets its slot back and the packed order (and with
	// it the shadow caster and the picture hash) stays the same from frame to frame.
	void RemovePanelLights(editor::ModelViewerGPU& gpu)
	{
		for (size_t i = gpu.m_PanelLights.size(); i-- > 0;)
		{
			render::ViewerRemoveLight(gpu.m_Viewer, gpu.m_PanelLights[i]);
		}

		gpu.m_PanelLights.clear();
	}

	// The panel's lights as renderer lights: rebuilt every frame (a handful of records), so an edit takes effect at once.
	void UpdateLights(editor::ModelViewerGPU& gpu, const editor::ModelViewerRequest& request)
	{
		constexpr f32 SPOT_INNER_FRACTION = 0.7f; // inner cone as a fraction of the outer cone

		CORE_ASSERT_MESSAGE(gpu.m_PanelLights.empty(), "RemovePanelLights comes first in the frame");
		render::ViewerSetModelLightsEnabled(gpu.m_Viewer, request.m_UsesModelLights);
		const core::Sphere bounds = gpu.m_Viewer.m_BoundingSphere;
		const f32 radius = std::fmax(bounds.m_Radius, 1e-3f);

		for (const editor::PanelLight& light : request.m_Lights)
		{
			if (!light.m_IsEnabled)
			{
				continue;
			}

			const f32 azimuth = light.m_AzimuthDegrees * DEGREES_TO_RADIANS;
			const f32 elevation = light.m_ElevationDegrees * DEGREES_TO_RADIANS;
			const core::Vec3 towardsLight =
			{
				.x = std::cos(elevation) * std::sin(azimuth),
				.y = std::sin(elevation),
				.z = std::cos(elevation) * std::cos(azimuth),
			};

			const core::Vec3 position = bounds.m_Center + towardsLight * (radius * light.m_DistanceRadii);

			const f32 candela = light.m_Intensity * radius * radius;
			render::LightRecord record;

			switch (light.m_Type)
			{
				case editor::PanelLightType::DIRECTIONAL:
					record = render::MakeDirectionalLight(towardsLight * -1.0f, light.m_Intensity, light.m_CastsShadow);

					break;
				case editor::PanelLightType::POINT: record = render::MakePointLight(position, candela); break;
				case editor::PanelLightType::SPOT:
					record = render::MakeSpotLight
					(
						position,
						towardsLight * -1.0f,
						candela,
						light.m_OuterConeDegrees * DEGREES_TO_RADIANS * SPOT_INNER_FRACTION,
						light.m_OuterConeDegrees * DEGREES_TO_RADIANS
					);

					break;
			}

			std::copy(light.m_Color, light.m_Color + 4, record.m_Color);
			const render::LightHandle handle = render::ViewerAddLight(gpu.m_Viewer, record);

			if (!core::IsNullHandle(handle))
			{
				gpu.m_PanelLights.push_back(handle);
			}
		}

		render::ShadowSettings shadow = gpu.m_Viewer.m_Shadow;
		shadow.m_IsEnabled = request.m_IsShadowEnabled;
		shadow.m_DepthBiasTexels = request.m_ShadowDepthBiasTexels;
		shadow.m_NormalBiasTexels = request.m_ShadowNormalBiasTexels;
		shadow.m_PcfRadius = static_cast<u32>(std::max(request.m_ShadowPcfRadius, 0));
		render::ViewerSetShadowSettings(gpu.m_Viewer, shadow);
	}

	// Hands the open document's compiled material to the viewer: a recompile for new HLSL, a plain value update for edits.
	void UpdateGraphMaterial
	(
		editor::ModelViewerGPU& gpu,
		editor::EditorGPU& editorGpu,
		editor::ModelViewerPanel& panel,
		const editor::MaterialResult* material
	)
	{
		const bool usesGraphMaterial = panel.m_Request.m_UsesGraphMaterial && material != nullptr && material->m_Version != 0;

		// The viewer keeps the last good material while an edit compiles or fails; another document's is not one of those.
		if (usesGraphMaterial && panel.m_MaterialDocumentSerial != gpu.m_GraphDocumentSerial)
		{
			render::ViewerForgetGraphMaterial(gpu.m_Viewer);
			gpu.m_GraphVersion = 0;
			gpu.m_GraphDocumentSerial = panel.m_MaterialDocumentSerial;
		}

		if (usesGraphMaterial && material->m_Version != gpu.m_GraphVersion)
		{
			std::vector<material::Vec4> parameters(material->m_Parameters.size() / 4);

			for (size_t slot = 0; slot < parameters.size(); ++slot)
			{
				const f32* value = &material->m_Parameters[slot * 4];
				parameters[slot] =
				{
					.x = value[0],
					.y = value[1],
					.z = value[2],
					.w = value[3],
				};
			}

			render::ViewerSetGraphMaterial
			(
				gpu.m_Viewer,
				editor::EnsureEditorShaderService(editorGpu),
				GRAPH_MATERIAL_SHADER_KEY,
				material->m_Hlsl,
				parameters,
				material->m_ParameterPlaces,
				material->m_AlphaMode
			);

			gpu.m_GraphVersion = material->m_Version;
			gpu.m_GraphParameters = material->m_Parameters;
		}
		else if (usesGraphMaterial && material->m_Parameters != gpu.m_GraphParameters)
		{
			for (u32 slot = 0; slot < material->m_Parameters.size() / 4; ++slot)
			{
				const f32* value = &material->m_Parameters[slot * 4];
				render::SetMaterialCompileParameter
				(
					gpu.m_Viewer.m_GraphCompile,
					slot,
					{
						.x = value[0],
						.y = value[1],
						.z = value[2],
						.w = value[3],
					}
				);
			}

			gpu.m_GraphParameters = material->m_Parameters;
		}

		render::ViewerUseGraphMaterial(gpu.m_Viewer, usesGraphMaterial);

		if (usesGraphMaterial &&
			gpu.m_Viewer.m_GraphCompile.m_State == render::MaterialProgramState::FAILED)
		{
			// Set every frame, so it would hide why a chosen model does not appear.
			const bool isModelError = panel.m_Status.starts_with(MODEL_ERROR_PREFIX) && panel.m_Status != MODEL_DROPPED_STATUS;

			if (!isModelError)
			{
				panel.m_Status = MATERIAL_ERROR_PREFIX + gpu.m_Viewer.m_GraphCompile.m_Error;
			}
		}
		else if (panel.m_Status.starts_with(MATERIAL_ERROR_PREFIX))
		{
			panel.m_Status.clear(); // the material was repaired, or the viewer shows the model's own again
		}
	}
} // namespace

namespace editor
{
	// Picks and starts this frame's model load, then the background load's progress, the waiting status and the environment.
	static void UpdateModelAndEnvironment
	(
		ModelViewerGPU& gpu,
		ModelViewerPanel& panel,
		OutlinerPanel* outliner,
		jobs::JobSystem* loadJobs,
		jobs::JobSystem* workerJobs
	)
	{
		if (outliner != nullptr)
		{
			DropOutdatedModelChoice(gpu, panel, *outliner);
			RestoreShownModel(gpu, panel, *outliner, workerJobs);
		}

		const ModelViewerRequest& request = panel.m_Request;
		RetryFailedModelOnNewPick(gpu, request);
		const bool isLoadDue = !gpu.m_IsLoaded || gpu.m_LoadedModelPath != request.m_ModelPath;
		// A model file loads in the background; the built-in grid is cheap and is made here.
		const bool isBackgroundLoad = loadJobs != nullptr && request.m_ModelPath[0] != '\0';

		if (isBackgroundLoad)
		{
			const bool isShownModel = outliner != nullptr && outliner->m_ModelKey == request.m_ModelPath;
			const bool isNewChoice = isLoadDue || isShownModel;

			if (isLoadDue)
			{
				gpu.m_LoadedModelPath = request.m_ModelPath;
				gpu.m_HasModelLoadFailed = false;
				StartModelLoad(gpu, panel);
			}

			if (outliner != nullptr && isNewChoice)
			{
				// Withdraw the question about another model that waits over unsaved edits, and a permission for it. The new
				// model asks when it is ready.
				OutlinerMayTakeModel(*outliner, request.m_ModelPath, false);
			}
		}

		// A new model replaces the Outliner scene: over unsaved edits it waits until the user saves or discards them.
		else if (outliner == nullptr
			? isLoadDue
			: OutlinerMayTakeModel(*outliner, request.m_ModelPath, isLoadDue))
		{
			// set before loading: a bad file is not retried every frame
			gpu.m_LoadedModelPath = request.m_ModelPath;
			gpu.m_HasModelLoadFailed = !LoadModel(gpu, panel, outliner, request.m_ModelPath, workerJobs);
		}
		else if (!gpu.m_IsLoaded)
		{
			gpu.m_LoadedModelPath = NO_MODEL_PATH; // every choice stays due, the built-in model too
		}

		if (loadJobs != nullptr)
		{
			CancelUnchosenModelLoad(gpu, request);
			UpdateBackgroundLoad(gpu, panel, outliner, *loadJobs);
		}

		if (outliner != nullptr && outliner->m_IsModelChangeWaiting)
		{
			panel.m_Status = MODEL_WAITING_STATUS;
		}
		else if (panel.m_Status == MODEL_WAITING_STATUS)
		{
			panel.m_Status.clear(); // the old model was chosen again
		}

		const bool isNewEnvironmentPick = gpu.m_SeenEnvironmentPickCount != request.m_EnvironmentPickCount;
		gpu.m_SeenEnvironmentPickCount = request.m_EnvironmentPickCount;
		const bool isEnvironmentRetryDue = isNewEnvironmentPick && gpu.m_HasEnvironmentLoadFailed;
		const bool isEnvironmentDue = !gpu.m_IsLoaded || gpu.m_LoadedEnvironmentPath != request.m_EnvironmentPath;

		if (isEnvironmentDue || isEnvironmentRetryDue)
		{
			gpu.m_LoadedEnvironmentPath = request.m_EnvironmentPath;
			gpu.m_HasEnvironmentLoadFailed = !LoadEnvironment(gpu, panel, workerJobs);
		}

		gpu.m_IsLoaded = true;
	}

	// Pushes the Outliner scene's draw matrices and visibility to the viewer when they changed.
	static void SendSceneTransforms(ModelViewerGPU& gpu, OutlinerPanel* outliner)
	{
		if (outliner == nullptr)
		{
			return;
		}

		// The panel moved the scene on before it drew: a model taken or an edit made since then has no matrices yet.
		editor::UpdateOutliner(*outliner);
		const scene::SceneRuntime& runtime = outliner->m_Scene.m_Runtime;

		if (outliner->m_TransformVersionSent == runtime.m_TransformVersion)
		{
			return;
		}

		// The scene is the source of the draw matrices and visibility.
		scene::ExportInstanceWorlds(outliner->m_Scene, outliner->m_ModelInstanceCount, gpu.m_SceneWorlds, gpu.m_SceneShown);

		render::ViewerSetInstanceTransforms(gpu.m_Viewer, gpu.m_SceneWorlds, gpu.m_SceneShown);
		outliner->m_TransformVersionSent = runtime.m_TransformVersion;
	}

	// Resizes the viewer to the tracked panel size and drops the picture the resize made stale. False when the resize waits
	// one frame: this frame's already-recorded UI draw data samples the wrapper over the colour target the resize releases.
	static bool ResizeViewerToPanel(ModelViewerGPU& gpu)
	{
		const u32 width = gpu.m_SizeTracker.m_CurrentWidth;
		const u32 height = gpu.m_SizeTracker.m_CurrentHeight;
		render::AgeRefusedRenderSize(gpu.m_RefusedSize, width, height);
		const bool shouldTrySize = render::ShouldTryRenderSize(gpu.m_RefusedSize, width, height);
		const bool isResizeDue = (width != gpu.m_Viewer.m_Width || height != gpu.m_Viewer.m_Height) && shouldTrySize;

		if (!isResizeDue)
		{
			return true;
		}

		if (gpu.m_UsesZeroReadback && gpu.m_Texture != nullptr)
		{
			// The wrapper is retired and the target kept: the next update destroys the wrapper, then resizes.
			render::RetireSDLTexture(gpu.m_Texture, gpu.m_RetiredTexture);
			gpu.m_HasPicture = false;

			return false;
		}

		if (!render::ResizeModelViewer(gpu.m_Viewer, width, height))
		{
			gpu.m_RefusedSize = { .m_Width = width, .m_Height = height }; // the old size is kept

			return true;
		}

		gpu.m_RefusedSize = {};
		gpu.m_HasPicture = false;

		return true;
	}

	// Advances the orbit and builds this frame's camera.
	static render::ViewerCamera BuildViewerCamera(ModelViewerGPU& gpu, ModelViewerPanel& panel)
	{
		const ModelViewerRequest& request = panel.m_Request;
		const u64 now = SDL_GetTicks();
		const f32 seconds = gpu.m_LastTicks == 0 ? 0.0f : static_cast<f32>(now - gpu.m_LastTicks) * 0.001f;
		gpu.m_LastTicks = now;

		if (request.m_IsOrbiting && !panel.m_IsPictureHeld)
		{
			panel.m_Orbit.m_Yaw = render::TurnAngle(panel.m_Orbit.m_Yaw, seconds * ORBIT_RADIANS_PER_SECOND);
		}

		render::ViewerCamera view;
		view.m_Yaw = panel.m_Orbit.m_Yaw;
		view.m_Pitch = panel.m_Orbit.m_Pitch;
		view.m_DistanceScale = panel.m_Orbit.m_DistanceScale;
		view.m_Exposure = request.m_Exposure;
		render::ViewerSetBloom(gpu.m_Viewer, request.m_Bloom);
		view.m_EnvironmentRotation = request.m_EnvironmentRotation * DEGREES_TO_RADIANS;

		return view;
	}

	// Renders the viewer into gpu.m_Texture, by wrapping its colour target or by readback and upload.
	static void RenderViewerPicture
	(
		ModelViewerGPU& gpu,
		EditorGPU& editorGpu,
		SDL_Renderer* renderer,
		const render::ViewerCamera& view,
		bool canZeroReadback
	)
	{
		// Unified native Vulkan UI (renderer == nullptr): render straight into m_ColorTarget with zero readback.
		if (renderer == nullptr)
		{
			gpu.m_HasPicture = render::ViewerRender(gpu.m_Viewer, view, nullptr);
			gpu.m_UsesZeroReadback = true;

			return;
		}

		// A failed render, wrap or upload leaves m_HasPicture false: the next frame tries again.
		if (canZeroReadback)
		{
			if (!gpu.m_UsesZeroReadback && gpu.m_Texture != nullptr)
			{
				// a copy from the readback path: replaced by the wrapper
				render::RetireSDLTexture(gpu.m_Texture, gpu.m_RetiredTexture);
			}

			const bool isRendered = render::ViewerRender(gpu.m_Viewer, view, nullptr);
			SDL_GPUTexture* const colorTarget = render::GetNativeSDLGPUTexture(editorGpu.m_Device, gpu.m_Viewer.m_ColorTarget);
			SDL_Texture*& texture = gpu.m_Texture;
			SDL_Texture*& retiredTexture = gpu.m_RetiredTexture;
			const u32 width = gpu.m_Viewer.m_Width;
			const u32 height = gpu.m_Viewer.m_Height;
			gpu.m_HasPicture = isRendered &&
				render::WrapSDLGPUTextureDeferringOld(renderer, texture, retiredTexture, colorTarget, width, height);

			// Whatever m_Texture holds now is a wrapper (or nothing), also after a failed render that kept the old one.
			gpu.m_UsesZeroReadback = true;

			return;
		}

		if (gpu.m_UsesZeroReadback && gpu.m_Texture != nullptr)
		{
			// a wrapper: the readback path needs a texture of its own to upload into
			render::RetireSDLTexture(gpu.m_Texture, gpu.m_RetiredTexture);
		}

		const bool isRendered = render::ViewerRender(gpu.m_Viewer, view, &gpu.m_Pixels);
		gpu.m_HasPicture = false;

		if (isRendered)
		{
			gpu.m_HasPicture = render::UploadRGBAToSDLTextureDeferringOld
			(
				renderer,
				gpu.m_Texture,
				gpu.m_RetiredTexture,
				gpu.m_Pixels.data(),
				gpu.m_Viewer.m_Width,
				gpu.m_Viewer.m_Height
			);
		}

		gpu.m_UsesZeroReadback = false;
	}

	static void ChooseTextureSettings(ModelViewerGPU& gpu, bool isLoadingInBackground)
	{
		// Both kinds of run keep the compressed textures in the cache folder, so a later load reads them instead of encoding.
		// The key holds the pixels, the format and the quality, so a file made by one preset never stands in for another.
		gpu.m_Viewer.m_TextureCacheDirectory = gpu.m_TextureCacheDirectory;

		if (!isLoadingInBackground)
		{
			gpu.m_Viewer.m_TextureQuality = IN_FRAME_LOAD_QUALITY;
		}
	}

	SDL_Texture* UpdateModelViewerGPU
	(
		ModelViewerGPU& gpu,
		EditorGPU& editorGpu,
		SDL_Renderer* renderer,
		ModelViewerPanel& panel,
		const MaterialResult* material,
		OutlinerPanel* outliner,
		jobs::JobSystem* loadJobs
	)
	{
		// Once per call, before the viewer is created, so that it starts at the panel's size.
		render::UpdatePanelRenderSize
		(
			gpu.m_SizeTracker,
			panel.m_PanelWidth,
			panel.m_PanelHeight,
			MODEL_VIEWER_PICTURE_SIZE,
			MODEL_VIEWER_PICTURE_SIZE
		);

		// The texture the last resize replaced was drawn by the last frame's ImGui render, which is done by now.
		render::ReleaseRetiredSDLTexture(gpu.m_RetiredTexture);

		if (!gpu.m_HasTriedCreate)
		{
			CreateModelViewerGPU(gpu, editorGpu);

			if (gpu.m_IsReady)
			{
				ChooseTextureSettings(gpu, loadJobs != nullptr);
			}
		}

		if (!gpu.m_IsReady)
		{
			return gpu.m_Texture;
		}

		// `loadJobs` is null in headless runs, demos and tours, which load inside the frame. The lighting bake and the texture
		// encode of a model return only when they are done and give the same bytes on any thread count, so both use the
		// workers in those runs too.
		RemovePanelLights(gpu);
		UpdateModelAndEnvironment(gpu, panel, outliner, loadJobs, editorGpu.m_Context.m_Jobs);
		SendSceneTransforms(gpu, outliner);

		// The window renderer can draw the viewer's colour target itself (same SDL_GPUDevice): no readback, no upload.
		SDL_GPUDevice* const rendererDevice = render::GetSDLRendererGPUDevice(renderer);
		SDL_GPUDevice* const nativeDevice = render::GetNativeSDLGPUDevice(editorGpu.m_Device);
		const bool canZeroReadback = rendererDevice != nullptr && nativeDevice == rendererDevice;

		if (!ResizeViewerToPanel(gpu))
		{
			return nullptr; // no picture for the frame between
		}

		UpdateLights(gpu, panel.m_Request);
		UpdateGraphMaterial(gpu, editorGpu, panel, material);
		const render::ViewerCamera view = BuildViewerCamera(gpu, panel);
		// A compile that finished since the last frame swaps the pipelines here, so that the hash sees it.
		render::ViewerPollGraphMaterial(gpu.m_Viewer);
		const u64 pictureHash = render::HashViewerPicture(gpu.m_Viewer, view);

		if (gpu.m_HasPicture && gpu.m_PictureHash == pictureHash)
		{
			return gpu.m_Texture; // the same picture again: no render, readback or upload
		}

		RenderViewerPicture(gpu, editorGpu, renderer, view, canZeroReadback);

		if (gpu.m_HasPicture)
		{
			gpu.m_Width = gpu.m_Viewer.m_Width;
			gpu.m_Height = gpu.m_Viewer.m_Height;
			gpu.m_PictureHash = pictureHash;
			++gpu.m_RenderCount;
		}

		return gpu.m_Texture;
	}

	void InvalidateModelViewerPicture(ModelViewerGPU& gpu)
	{
		render::RetireSDLTexture(gpu.m_Texture, gpu.m_RetiredTexture);
		gpu.m_HasPicture = false;
	}

	void DestroyModelViewerGPU(ModelViewerGPU& gpu, EditorGPU& editorGpu, jobs::JobSystem* loadJobs)
	{
		MARK_UNUSED(editorGpu); // only asserted: unused without asserts

		// Always waits for the load's jobs, also when the caller passes no job system: they point at the load.
		if (gpu.m_ModelLoad != nullptr)
		{
			if (loadJobs != nullptr)
			{
				ShutdownModelLoad(*gpu.m_ModelLoad, *loadJobs);
			}
			else
			{
				ShutdownModelLoad(*gpu.m_ModelLoad);
			}
		}

		if (gpu.m_Texture != nullptr)
		{
			// first: under zero readback it wraps the viewer's colour target
			SDL_DestroyTexture(gpu.m_Texture);
		}

		render::ReleaseRetiredSDLTexture(gpu.m_RetiredTexture);

		if (gpu.m_IsReady)
		{
			CORE_ASSERT(editorGpu.m_IsReady); // the viewer's objects live on the shared device
			render::DestroyModelViewer(gpu.m_Viewer);
		}

		gpu = ModelViewerGPU{};
	}
} // namespace editor
