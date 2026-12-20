// Source/Render/MaterialPreview.h
// Material preview: one shaded shape (sphere, plane, cube, torus, cylinder) rendered offscreen with the forward
// renderer. The editor's Viewport / Preview panel calls RenderPreview when the material changes and uploads the RGBA8 pixels
// into whatever texture its UI uses; nothing here needs a window.

#pragma once

#include <vector>

#include "CameraControls.h"
#include "MaterialProgram.h"
#include "RenderTables.h"
#include "Renderer.h"

#include "Core/BasicTypes.h"

namespace render
{
	struct MaterialPreview
	{
		Renderer m_Renderer;
		MeshTable m_Meshes;
		MaterialTable m_Materials;
		InstanceTable m_Instances;
		MeshHandle m_Shapes[MESH_SHAPE_COUNT];
		MaterialHandle m_Material;
		MeshShape m_Shape = MeshShape::SPHERE;
		u32 m_InstanceRow = INVALID_ROW;
		f32 m_Yaw = 0.0f;
		PreviewCamera m_Camera;
		ViewParameters m_View;
		CullView m_CullView;
		FrameStats m_Stats;
		// compiled material graph; null = the fixed shader with m_Material
		const MaterialProgram* m_Program = nullptr;
	};

	// The preview shows `shape` with `material`; the camera frames the shape (planes are seen at an angle).
	// `requestedSampleCount` is passed to CreateRenderer (the device may give fewer); a MaterialProgram drawn here must be
	// built with its m_SampleCount set to m_Renderer.m_SampleCount, or the preview draws with the fixed shader.
	bool CreateMaterialPreview
	(
		MaterialPreview& preview,
		Device& device,
		const ShaderBlobs& blobs,
		u32 size,
		const RenderContext& context,
		u32 requestedSampleCount = SINGLE_SAMPLE
	);

	void DestroyMaterialPreview(MaterialPreview& preview);

	// ResizeRenderer, and the camera takes the new aspect ratio. False leaves the old size.
	bool ResizeMaterialPreview(MaterialPreview& preview, u32 width, u32 height);

	void SetPreviewShape(MaterialPreview& preview, MeshShape shape);

	// Yaw is in radians.
	void SetPreviewYaw(MaterialPreview& preview, f32 yaw);

	// Tilt, zoom and pan from the shape's resting view (CameraControls.h).
	void SetPreviewCamera(MaterialPreview& preview, const PreviewCamera& camera);

	// Draws the shape with a compiled material graph (MaterialProgram.h) instead of the fixed shader; nullptr switches back. The
	// program is not owned. While it compiles, the last good pipeline keeps drawing (or the fixed shader if there is none yet).
	void SetPreviewProgram(MaterialPreview& preview, const MaterialProgram* program);

	// Renders one frame into m_Renderer.m_ColorTarget; `rgba` (optional) receives width x height x 4 bytes (m_Renderer's size),
	// top row first. Without it nothing is read back: the picture stays on the GPU (zero readback, UI/SDLTextureUpload.h).
	bool RenderPreview(MaterialPreview& preview, std::vector<u8>* rgba);

	// The same, always read back into `rgba`.
	bool RenderPreview(MaterialPreview& preview, std::vector<u8>& rgba);
} // namespace render
