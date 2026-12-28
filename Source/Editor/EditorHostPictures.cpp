// Source/Editor/EditorHostPictures.cpp
// The pictures of the Model Viewer, the stress scene and the material preview, and the file dialogs.

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "SDL3/SDL.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/DocumentSave.h"
#include "Editor/EditorHostParts.h"
#include "Editor/MaterialXFile.h"
#include "Render/EditorPreview.h"

namespace
{
	// how often the live frame graph is compared with the shown one
	constexpr int FRAME_GRAPH_REFRESH_FRAMES = 30;

	// SDL calls this when the user chooses a file or cancels, possibly on another thread.
	void OnFileChosen(void* userdata, const char* const* fileList, int)
	{
		editor_host::FileDialogResult& result = *static_cast<editor_host::FileDialogResult*>(userdata);
		const std::lock_guard<std::mutex> lock(result.m_Mutex);
		result.m_IsOpen = false;

		if (fileList == nullptr) // an error; an empty list is a cancel
		{
			// SDL keeps the message per thread: it is read on this one
			const char* reason = SDL_GetError();

			result.m_Error = reason[0] != '\0' ? reason : "no reason reported";
		}
		else if (fileList[0] != nullptr)
		{
			result.m_Path = fileList[0];
			result.m_IsReady = true;
		}
	}

	// Shows the dialog for a file request taken from the workspace.
	void ShowFileDialog(editor::FileRequest request, SDL_Window* window, editor_host::FileDialogResult& fileDialog)
	{
		CORE_ASSERT_MESSAGE(request != editor::FileRequest::NONE, "a dialog is shown for a request");

		static const SDL_DialogFileFilter MATERIALX_FILTERS[] =
		{
			{ "MaterialX (*.mtlx)", "mtlx" },
		};

		static const SDL_DialogFileFilter DOCUMENT_FILTERS[] =
		{
			{ "PrismLab document (*.prismdoc)",
				editor::DOCUMENT_FILE_EXTENSION },
		};

		switch (request)
		{
			case editor::FileRequest::IMPORT_MATERIALX:
				SDL_ShowOpenFileDialog(OnFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, nullptr, false);

				break;
			case editor::FileRequest::OPEN_DOCUMENT:
				SDL_ShowOpenFileDialog(OnFileChosen, &fileDialog, window, DOCUMENT_FILTERS, 1, nullptr, false);

				break;
			case editor::FileRequest::SAVE_DOCUMENT:
				SDL_ShowSaveFileDialog(OnFileChosen, &fileDialog, window, DOCUMENT_FILTERS, 1, "material.prismdoc");

				break;
			default: SDL_ShowSaveFileDialog(OnFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, "material.mtlx"); break;
		}
	}

	// Renders the Model Viewer panel's picture, when the panel wants one, and hands the texture to the panel.
	void UpdateModelViewerPicture(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		editor_host::EditorApplication& application = *host.m_Application;
		editor::Workspace& workspace = application.m_Workspace;
		editor::ModelViewerGPU& modelViewerGpu = application.m_ModelViewerGpu;
		editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewerPanel;

		// "Discard edits and show the model" in the Outliner loads the model even while another tab hides the viewer.
		const bool isModelAllowed = workspace.m_OutlinerPanel.m_IsModelChangeAllowed;

		if (!modelViewer.m_WantsPicture && !isModelAllowed)
		{
			return;
		}

		const u64 renderCountBefore = modelViewerGpu.m_RenderCount;
		modelViewer.m_MaterialDocumentSerial = workspace.m_DocumentSerial;
		SDL_Texture* modelPicture = editor::UpdateModelViewerGPU
		(
			modelViewerGpu,
			application.m_EditorGpu,
			host.m_Window.m_Renderer,
			modelViewer,
			workspace.m_Document->Material(),
			&workspace.m_OutlinerPanel,
			loop.m_LoadJobs
		);

		// Read before another picture renders on the shared device and replaces the device's last GPU time.
		if (modelViewerGpu.m_RenderCount != renderCountBefore &&
			modelViewerGpu.m_Viewer.m_Device != nullptr)
		{
			modelViewerGpu.m_GpuMilliseconds = static_cast<f32>(modelViewerGpu.m_Viewer.m_Device->m_LastFrameGpuMilliseconds);
		}

		if (host.m_Window.m_IsNativeVulkan)
		{
			const u64 textureId = modelViewerGpu.m_HasPicture
				? editor::SyncVulkanPanelTexture(
																	application.m_VulkanUi,
																	application.m_ModelViewerVulkanTexture,
																	application.m_EditorGpu.m_Device,
																	modelViewerGpu.m_Viewer.m_ColorTarget
																)
															  : 0;
			modelViewer.m_Texture = textureId;
			modelViewer.m_IsRendererAvailable = modelViewerGpu.m_IsReady;
			modelViewer.m_TextureWidth = textureId != 0 ? modelViewerGpu.m_Width : 0;
			modelViewer.m_TextureHeight = textureId != 0 ? modelViewerGpu.m_Height : 0;
		}
		else
		{
			modelViewer.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(modelPicture));

			modelViewer.m_IsRendererAvailable = modelViewerGpu.m_IsReady;
			modelViewer.m_TextureWidth = modelPicture ? modelViewerGpu.m_Width : 0;
			modelViewer.m_TextureHeight = modelPicture ? modelViewerGpu.m_Height : 0;
		}
	}

	// Renders the stress scene's 3D picture, when the panel wants one.
	void UpdateStressPicture(editor_host::HostRun& host)
	{
		editor_host::EditorApplication& application = *host.m_Application;
		editor::StressPanel& stress = application.m_Workspace.m_StressPanel;

		if (!stress.m_WantsPicture)
		{
			return;
		}

		// The renderer's 3D picture of the stress scene (StressGPU.h), shown in the panel, the Viewport or both. It is
		// rendered at the size it is shown at (the panel's picture area or the Viewport).
		const editor::ViewportSlot& slot = editor::GetViewport(application.m_Workspace);
		SDL_Texture* picture = editor::UpdateStressGPU
		(
			application.m_StressGPU,
			application.m_EditorGpu,
			host.m_Window.m_Renderer,
			stress,
			editor::StressPictureRequest(stress, slot.m_PanelWidth, slot.m_PanelHeight)
		);

		if (host.m_Window.m_IsNativeVulkan)
		{
			const u64 textureId = application.m_StressGPU.m_HasPicture
				? editor::SyncVulkanPanelTexture(
																			 application.m_VulkanUi,
																			 application.m_StressVulkanTexture,
																			 application.m_EditorGpu.m_Device,
																			 application.m_StressGPU.m_Renderer.m_ColorTarget
																		 )
																	   : 0;
			stress.m_TextureId = textureId;
			stress.m_PictureStats = application.m_StressGPU.m_Stats;
			stress.m_TextureWidth = textureId != 0 ? application.m_StressGPU.m_Width : 0;
			stress.m_TextureHeight = textureId != 0 ? application.m_StressGPU.m_Height : 0;
		}
		else
		{
			stress.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(picture));
			stress.m_PictureStats = application.m_StressGPU.m_Stats;
			stress.m_TextureWidth = picture ? application.m_StressGPU.m_Width : 0;
			stress.m_TextureHeight = picture ? application.m_StressGPU.m_Height : 0;
		}
	}

	// Writes a new shader failure to the Log panel (each failure once).
	void LogMaterialShaderFailure(
		editor_host::FrameLoop& loop,
		editor::Workspace& workspace,
		const editor::MaterialResult& material,
		const std::string& programError
	)
	{
		const bool isNewShaderFailure =
			loop.m_LoggedShaderFailureVersion != material.m_Version ||
			loop.m_LoggedShaderError != programError;

		if (!isNewShaderFailure)
		{
			return;
		}

		editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "Material shader failed: %s", programError.c_str());

		loop.m_LoggedShaderFailureVersion = material.m_Version;
		loop.m_LoggedShaderError = programError;
	}

	// Updates the renderer's live picture of the material into the Viewport slot (Source/Render/EditorPreview.h): a
	// new HLSL version recompiles in the background, value edits rewrite the parameter block, no GPU or DXC keeps the CPU
	// placeholder in the panel.
	void UpdateMaterialPreview(
		editor_host::HostRun& host,
		editor_host::FrameLoop& loop,
		editor::ViewportSlot& slot,
		const editor::MaterialResult& material
	)
	{
		CORE_ASSERT_MESSAGE(material.m_Version != 0, "a preview needs a compiled material version");
		editor_host::EditorApplication& application = *host.m_Application;
		editor::Workspace& workspace = application.m_Workspace;
		render::EditorPreview& editorPreview = application.m_EditorPreview;
		slot.m_OverlayText[0] = '\0';
		render::EditorPreviewInput input;
		editor::ControlPreviewView(loop.m_PreviewView, input.m_Shape, slot.m_Input);
		input.m_Version = material.m_Version;
		input.m_Hlsl = &material.m_Hlsl;
		input.m_AlphaMode = material.m_AlphaMode;
		input.m_Parameters = &material.m_Parameters;
		input.m_ParameterPlaces = &material.m_ParameterPlaces;
		input.m_Yaw = loop.m_PreviewView.m_Yaw;
		input.m_Camera = loop.m_PreviewView.m_Camera;
		input.m_TargetWidth = slot.m_PanelWidth;
		input.m_TargetHeight = slot.m_PanelHeight;
		render::MaterialProgramState programState = render::MaterialProgramState::EMPTY;
		const std::string* programError = nullptr;
		SDL_Texture* texture = editor::UpdateEditorPreviewGPU
		(
			application.m_EditorGpu,
			editorPreview,
			host.m_Window.m_Renderer,
			input,
			programState,
			programError
		);

		// The preview keeps its last good shader and picture across documents: another document's are not shown,
		// so a new one starts from the placeholder until a shader of its own is ready.
		if (programState == render::MaterialProgramState::READY)
		{
			loop.m_PreviewDocumentSerial = workspace.m_DocumentSerial;
		}

		const bool isPictureOfThisDocument = loop.m_PreviewDocumentSerial == workspace.m_DocumentSerial;

		if (host.m_Window.m_IsNativeVulkan)
		{
			const u64 textureId = isPictureOfThisDocument && editorPreview.m_RenderCount > 0
				? editor::SyncVulkanPanelTexture(
					  application.m_VulkanUi,
					  application.m_PreviewVulkanTexture,
					  application.m_EditorGpu.m_Device,
					  editorPreview.m_Preview.m_Renderer.m_ColorTarget
				  )
				: 0;
			slot.m_TextureId = textureId;
			slot.m_Width = textureId != 0 ? editorPreview.m_Width : 0;
			slot.m_Height = textureId != 0 ? editorPreview.m_Height : 0;
		}
		else
		{
			if (!isPictureOfThisDocument)
			{
				texture = nullptr;
			}

			slot.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(texture));
			slot.m_Width = texture ? editorPreview.m_Width : 0;
			slot.m_Height = texture ? editorPreview.m_Height : 0;
		}

		const bool isProgramFailed = programState == render::MaterialProgramState::FAILED;
		bool hasProgramError = false;

		if (isProgramFailed)
		{
			hasProgramError = !programError->empty();
		}

		if (hasProgramError)
		{
			std::snprintf(slot.m_OverlayText, sizeof slot.m_OverlayText, "%s", programError->c_str());
		}

		slot.m_MaterialProgramState = programState;
		slot.m_HasMaterialPipeline =
			isPictureOfThisDocument &&
			!core::IsNullHandle(editorPreview.m_Program.m_Pipelines.m_LitPipeline);

		if (programState == render::MaterialProgramState::FAILED)
		{
			LogMaterialShaderFailure(loop, workspace, material, *programError);
		}

		if (editorPreview.m_IsReady && loop.m_FrameCount % FRAME_GRAPH_REFRESH_FRAMES == 0)
		{
			// the renderer's own plan of its last frame replaces the demo graph in the Frame Graph panel
			editor::RefreshLiveFrameGraph(workspace.m_FrameGraphPanel, editorPreview.m_Preview.m_Renderer.m_FrameGraph);
		}
	}
} // namespace

namespace editor_host
{
	// Takes the workspace's file request, if any, and shows its dialog when none is open.
	void StartFileDialog(HostRun& host, FileDialogResult& fileDialog)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (workspace.m_FileRequest == editor::FileRequest::NONE)
		{
			return;
		}

		editor::FileRequest request = editor::FileRequest::NONE;
		{
			const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
			// One dialog at a time; an unread answer still needs the fields a new dialog would write over.
			request = editor::TakeFileRequest(workspace, fileDialog.m_IsOpen || fileDialog.m_IsReady);

			if (request != editor::FileRequest::NONE)
			{
				fileDialog.m_IsOpen = true;
				fileDialog.m_Request = request;
				fileDialog.m_DocumentSerial = workspace.m_DocumentSerial;
			}
		}
		// Shown without the lock: SDL calls the callback from inside the call when it cannot show a dialog.
		if (request != editor::FileRequest::NONE)
		{
			ShowFileDialog(request, host.m_Window.m_Window, fileDialog);
		}
	}

	// Acts on the answer of a file dialog, if one came: logs its failure, or imports, exports, opens or saves the file.
	void HandleFileDialogAnswer(editor::Workspace& workspace, FileDialogResult& fileDialog)
	{
		std::string chosenPath;
		editor::FileRequest chosenRequest = editor::FileRequest::NONE;
		u32 chosenDocumentSerial = 0;
		std::string dialogError;
		{
			const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
			dialogError.swap(fileDialog.m_Error);

			if (fileDialog.m_IsReady)
			{
				chosenPath = fileDialog.m_Path;
				chosenRequest = fileDialog.m_Request;
				chosenDocumentSerial = fileDialog.m_DocumentSerial;
				fileDialog.m_IsReady = false;
			}
		}

		if (!dialogError.empty())
		{
			CORE_LOG_ERROR("file dialog failed: %s", dialogError.c_str());
			editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "File dialog failed: %s", dialogError.c_str());
		}

		if (chosenRequest == editor::FileRequest::IMPORT_MATERIALX)
		{
			if (editor::IsReplacementStillAllowed(workspace, editor::DiscardAction::IMPORT_MATERIALX))
			{
				editor::ImportMaterialXFile(workspace, chosenPath.c_str());
			}
		}
		else if (chosenRequest == editor::FileRequest::EXPORT_MATERIALX)
		{
			if (editor::IsSaveStillAllowed(workspace, chosenDocumentSerial))
			{
				editor::ExportMaterialXFile(workspace, editor::AddMissingExtension(chosenPath, ".mtlx").c_str());
			}
		}
		else if (chosenRequest == editor::FileRequest::OPEN_DOCUMENT)
		{
			if (editor::IsReplacementStillAllowed(workspace, editor::DiscardAction::OPEN_DOCUMENT))
			{
				editor::OpenDocumentFromPath(workspace, chosenPath.c_str());
			}
		}
		else if (chosenRequest == editor::FileRequest::SAVE_DOCUMENT)
		{
			if (editor::IsSaveStillAllowed(workspace, chosenDocumentSerial))
			{
				editor::SaveDocumentToPath(workspace, editor::AddMissingExtension(chosenPath, ".prismdoc").c_str());
			}
		}
	}

	// Updates the panels' GPU pictures and what the Viewport shows: the stress scene, the material preview, or nothing.
	void UpdatePanelPictures(HostRun& host, FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		editor::ViewportSlot& slot = editor::GetViewport(workspace);
		UpdateModelViewerPicture(host, loop);
		UpdateStressPicture(host);
		const editor::StressPanel& stress = workspace.m_StressPanel;
		// A hidden Stress panel does not step or render (m_WantsPicture is false): its last picture would stay frozen in the
		// Viewport.
		const bool isStressPictureLive = stress.m_ShowsInViewport && stress.m_WantsPicture;
		const bool stressInViewport = isStressPictureLive && stress.m_TextureId != 0;
		// Only a material preview below says anything about a shader.
		slot.m_MaterialProgramState = render::MaterialProgramState::EMPTY;
		slot.m_HasMaterialPipeline = false;
		slot.m_IsStressPicture = stressInViewport;

		if (stressInViewport)
		{
			slot.m_TextureId = stress.m_TextureId;
			slot.m_Width = stress.m_TextureWidth;
			slot.m_Height = stress.m_TextureHeight;
			std::memcpy(slot.m_OverlayText, stress.m_OverlayText, sizeof(slot.m_OverlayText));
		}
		else if (const editor::MaterialResult* material = workspace.m_Document->Material();
				 material != nullptr && material->m_Version != 0)
		{
			UpdateMaterialPreview(host, loop, slot, *material);
		}
		else
		{
			// Nothing to render, such as in an empty scene: the picture of an earlier frame must not stay.
			slot.m_TextureId = 0;
			slot.m_Width = 0;
			slot.m_Height = 0;
			slot.m_OverlayText[0] = '\0';
		}
	}
} // namespace editor_host
