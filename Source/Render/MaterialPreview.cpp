// Source/Render/MaterialPreview.cpp
// Material preview scene: one instance in the DOD tables, drawn by the forward renderer.

#include "MaterialPreview.h"

#include <cmath>

#include "Core/Log.h"

namespace
{

	constexpr f32 PREVIEW_FIELD_OF_VIEW_Y = 32.0f * core::PI / 180.0f;
	constexpr f32 PREVIEW_NEAR = 0.1f;
	constexpr f32 PREVIEW_FAR = 20.0f;

	// the scale that fits a shape in the preview frame: the torus is wider than the plane and the others
	constexpr f32 PREVIEW_DEFAULT_SCALE = 1.3f;
	constexpr f32 PREVIEW_TORUS_SCALE = 1.5f;

	core::Affine ShapeTransform(render::MeshShape shape, f32 yaw)
	{
		// the plane and the solids share the default scale
		const f32 scale = shape == render::MeshShape::TORUS ? PREVIEW_TORUS_SCALE : PREVIEW_DEFAULT_SCALE;

		return core::MakeAffine
		(
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = 0.0f,
			},
			yaw,
			scale
		);
	}

	void UpdateCamera(render::MaterialPreview& preview)
	{
		const render::CameraPlacement camera = PlacePreviewCamera(PreviewRestingEye(preview.m_Shape), preview.m_Camera);

		// a zero height (a renderer that was not made) keeps a square aspect instead of dividing by zero
		const f32 aspect = preview.m_Renderer.m_Height == 0
			? 1.0f
			: static_cast<f32>(preview.m_Renderer.m_Width) / static_cast<f32>(preview.m_Renderer.m_Height);

		// A picture that is higher than wide keeps the angle across its width, so that the shape is not cut at the sides.
		const f32 fieldOfViewY =
			aspect < 1.0f ? 2.0f * std::atan(std::tan(PREVIEW_FIELD_OF_VIEW_Y * 0.5f) / aspect) : PREVIEW_FIELD_OF_VIEW_Y;

		const core::Mat4 viewProjection = Multiply
		(
			core::Perspective(fieldOfViewY, aspect, PREVIEW_NEAR, PREVIEW_FAR),
			LookAt
			(
				camera.m_Eye,
				camera.m_Target,
				{
					.x = 0.0f,
					.y = 1.0f,
					.z = 0.0f,
				}
			)
		);

		preview.m_View.m_ViewProjection = viewProjection;
		preview.m_View.m_CameraPosition = camera.m_Eye;
		preview.m_CullView = render::MakeCullView(viewProjection, camera.m_Eye, PREVIEW_FAR, render::PassType::FORWARD);
	}

	void PlaceShape(render::MaterialPreview& preview)
	{
		if (preview.m_InstanceRow != render::INVALID_ROW)
		{
			RemoveInstance(preview.m_Instances, preview.m_InstanceRow);
		}

		preview.m_InstanceRow = AddInstance
		(
			preview.m_Instances,
			preview.m_Meshes,
			{ .m_Mesh = preview.m_Shapes[static_cast<u32>(preview.m_Shape)],
			  .m_Material = preview.m_Material,
			  .m_WorldFromLocal = ShapeTransform(preview.m_Shape, preview.m_Yaw) }
		);

		UpdateCamera(preview);
	}
}  // namespace

namespace render
{
	bool CreateMaterialPreview(
		render::MaterialPreview& preview,
		Device& device,
		const ShaderBlobs& blobs,
		u32 size,
		const RenderContext& context,
		u32 requestedSampleCount
	)
	{
		preview = render::MaterialPreview{};

		if (!CreateRenderer(preview.m_Renderer, device, size, size, blobs, context, requestedSampleCount))
		{
			return false;
		}

		preview.m_Meshes = CreateMeshTable(MAX_MESHES, context.m_Allocator);
		preview.m_Materials = CreateMaterialTable(MAX_MATERIALS, context.m_Allocator);
		bool isSceneBuilt = true; // every shape, the material and the instance must exist

		for (u32 shape = 0; shape < MESH_SHAPE_COUNT; ++shape)
		{
			preview.m_Shapes[shape] = AddMesh(preview.m_Meshes, MakeMesh(static_cast<render::MeshShape>(shape), 2));
			isSceneBuilt = isSceneBuilt && !core::IsNullHandle(preview.m_Shapes[shape]);
		}

		preview.m_Material = AddMaterial(preview.m_Materials, MaterialRecord{});
		isSceneBuilt = isSceneBuilt && !core::IsNullHandle(preview.m_Material);

		if (isSceneBuilt)
		{
			PlaceShape(preview);
			isSceneBuilt = preview.m_InstanceRow != render::INVALID_ROW;
		}

		if (!isSceneBuilt)
		{
			CORE_LOG_ERROR("render: the material preview scene could not be built");
			DestroyMaterialPreview(preview);

			return false;
		}

		return true;
	}

	void DestroyMaterialPreview(render::MaterialPreview& preview)
	{
		DestroyRenderer(preview.m_Renderer);
		DestroyMeshTable(preview.m_Meshes);
		DestroyMaterialTable(preview.m_Materials);
		preview = render::MaterialPreview{};
	}

	bool ResizeMaterialPreview(render::MaterialPreview& preview, u32 width, u32 height)
	{
		if (!ResizeRenderer(preview.m_Renderer, width, height))
		{
			return false;
		}

		UpdateCamera(preview);

		return true;
	}

	void SetPreviewShape(render::MaterialPreview& preview, render::MeshShape shape)
	{
		preview.m_Shape = shape;
		PlaceShape(preview);
	}

	void SetPreviewProgram(render::MaterialPreview& preview, const MaterialProgram* program)
	{
		preview.m_Program = program;
	}

	void SetPreviewYaw(render::MaterialPreview& preview, f32 yaw)
	{
		preview.m_Yaw = yaw;

		// no instance (the scene was not built): nothing to turn
		if (preview.m_InstanceRow == render::INVALID_ROW)
		{
			return;
		}

		render::SetTransform
		(
			preview.m_Instances,
			preview.m_Meshes,
			preview.m_InstanceRow,
			ShapeTransform(preview.m_Shape, yaw)
		);
	}

	void SetPreviewCamera(render::MaterialPreview& preview, const PreviewCamera& camera)
	{
		preview.m_Camera = camera;
		UpdateCamera(preview);
	}

	bool RenderPreview(render::MaterialPreview& preview, std::vector<u8>& rgba)
	{
		return RenderPreview(preview, &rgba);
	}

	bool RenderPreview(render::MaterialPreview& preview, std::vector<u8>* rgba)
	{
		// The override is refreshed every frame: the program's parameter block may have been reallocated or edited.
		const bool hasProgram = preview.m_Program != nullptr;
		bool hasProgramPipeline = false;

		if (hasProgram)
		{
			hasProgramPipeline = !core::IsNullHandle(preview.m_Program->m_Pipelines.m_LitPipeline);
		}

		// A pipeline built for another sample count cannot draw into this pass (both APIs reject it); the fixed
		// pipeline draws until the program is rebuilt with MaterialProgram::m_SampleCount set to the renderer's.
		const bool useProgram =
			hasProgramPipeline && preview.m_Program->m_Pipelines.m_LitSampleCount == preview.m_Renderer.m_SampleCount;

		preview.m_Renderer.m_MaterialBinding = useProgram ? MakeMaterialBinding(*preview.m_Program) : MaterialBinding{};

		return RenderScene
		(
			preview.m_Renderer,
			preview.m_Meshes,
			preview.m_Materials,
			preview.m_Instances,
			preview.m_CullView,
			preview.m_View,
			preview.m_Stats,
			rgba
		);
	}
} // namespace render
