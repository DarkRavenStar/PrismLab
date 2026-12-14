// Source/Render/MaterialPreview.cpp
// Material preview scene: one instance in the DOD tables, drawn by the forward renderer.
#include "MaterialPreview.h"

namespace
{
	using render::CameraPlacement;
	using render::INVALID_ROW;
	using render::MakeCullView;
	using render::MaterialPreview;
	using render::MeshShape;
	using render::PassType;
	using render::SetTransform;

	constexpr f32 PREVIEW_FIELD_OF_VIEW_Y = 32.0f * core::PI / 180.0f;
	constexpr f32 PREVIEW_NEAR = 0.1f;
	constexpr f32 PREVIEW_FAR = 20.0f;

	core::Affine ShapeTransform(MeshShape shape, f32 yaw)
	{
		switch (shape)
		{
		case MeshShape::PLANE:
			return core::MakeAffine
			(
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				yaw,
				1.3f
			);
		case MeshShape::TORUS:
			return core::MakeAffine
			(
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				yaw,
				1.5f
			);
		default:
			return core::MakeAffine
			(
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				yaw,
				1.3f
			);
		}
	}

	void UpdateCamera(MaterialPreview& preview)
	{
		const CameraPlacement camera =
			PlacePreviewCamera(PreviewRestingEye(preview.m_Shape), preview.m_Camera);

		const f32 aspect = static_cast<f32>(preview.m_Renderer.m_Width) /
			static_cast<f32>(preview.m_Renderer.m_Height);

		const core::Mat4 viewProjection = Multiply
		(
			core::Perspective(PREVIEW_FIELD_OF_VIEW_Y, aspect, PREVIEW_NEAR, PREVIEW_FAR),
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
		preview.m_CullView =
			MakeCullView(viewProjection, camera.m_Eye, PREVIEW_FAR, PassType::FORWARD);
	}

	void PlaceShape(MaterialPreview& preview)
	{
		if (preview.m_InstanceRow != INVALID_ROW)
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
		MaterialPreview& preview,
		Device& device,
		const ShaderBlobs& blobs,
		u32 size,
		const RenderContext& context
	)
	{
		preview = MaterialPreview{};

		if (!CreateRenderer(preview.m_Renderer, device, size, size, blobs, context))
		{
			return false;
		}

		preview.m_Meshes = CreateMeshTable(MAX_MESHES, context.m_Allocator);
		preview.m_Materials = CreateMaterialTable(MAX_MATERIALS, context.m_Allocator);

		for (u32 shape = 0; shape < COUNT; ++shape)
		{
			preview.m_Shapes[shape] =
				AddMesh(preview.m_Meshes, MakeMesh(static_cast<MeshShape>(shape), 2));
		}

		preview.m_Material = AddMaterial(preview.m_Materials, MaterialRecord{});
		PlaceShape(preview);

		return true;
	}

	void DestroyMaterialPreview(MaterialPreview& preview)
	{
		DestroyRenderer(preview.m_Renderer);
		DestroyMeshTable(preview.m_Meshes);
		DestroyMaterialTable(preview.m_Materials);
		preview = MaterialPreview{};
	}

	bool ResizeMaterialPreview(MaterialPreview& preview, u32 width, u32 height)
	{
		if (!ResizeRenderer(preview.m_Renderer, width, height))
		{
			return false;
		}

		UpdateCamera(preview);

		return true;
	}

	void SetPreviewShape(MaterialPreview& preview, MeshShape shape)
	{
		preview.m_Shape = shape;
		PlaceShape(preview);
	}

	void SetPreviewMaterial(MaterialPreview& preview, const MaterialRecord& material)
	{
		SetMaterial(preview.m_Materials, preview.m_Material, material);
	}

	void SetPreviewProgram(MaterialPreview& preview, const MaterialProgram* program)
	{
		preview.m_Program = program;
	}

	void SetPreviewYaw(MaterialPreview& preview, f32 yaw)
	{
		preview.m_Yaw = yaw;
		SetTransform
		(
			preview.m_Instances,
			preview.m_Meshes,
			preview.m_InstanceRow,
			ShapeTransform(preview.m_Shape, yaw)
		);
	}

	void SetPreviewCamera(MaterialPreview& preview, const PreviewCamera& camera)
	{
		preview.m_Camera = camera;
		UpdateCamera(preview);
	}

	bool RenderPreview(MaterialPreview& preview, std::vector<u8>& rgba)
	{
		return RenderPreview(preview, &rgba);
	}

	bool RenderPreview(MaterialPreview& preview, std::vector<u8>* rgba)
	{
		// The override is refreshed every frame: the program's parameter block may have been reallocated or edited.
		const bool useProgram = preview.m_Program != nullptr &&
			!core::IsNullHandle(preview.m_Program->m_Pipelines.m_LitPipeline);

		preview.m_Renderer.m_MaterialBinding =
			useProgram ? MakeMaterialBinding(*preview.m_Program) : MaterialBinding{};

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
