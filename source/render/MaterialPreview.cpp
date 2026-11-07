// source/render/MaterialPreview.cpp
// Material preview scene: one instance in the DOD tables, drawn by the forward renderer.
#include "MaterialPreview.h"

namespace render
{
namespace
{
constexpr f32 PREVIEW_FIELD_OF_VIEW_Y = 32.0f * core::PI / 180.0f;
constexpr f32 PREVIEW_NEAR = 0.1f;
constexpr f32 PREVIEW_FAR = 20.0f;

core::Affine ShapeTransform(MeshShape shape, f32 yaw)
{
    switch (shape)
    {
        case MeshShape::PLANE:
            return core::MakeAffine({ 0.0f, 0.0f, 0.0f }, yaw, 1.3f);
        case MeshShape::TORUS:
            return core::MakeAffine({ 0.0f, 0.0f, 0.0f }, yaw, 1.5f);
        default:
            return core::MakeAffine({ 0.0f, 0.0f, 0.0f }, yaw, 1.3f);
    }
}

void UpdateCamera(MaterialPreview& preview)
{
    const bool isFlat = preview.m_Shape == MeshShape::PLANE;
    const core::Vec3 eye = isFlat ? core::Vec3{ 0.0f, 1.5f, 2.3f } : core::Vec3{ 0.0f, 0.55f, 2.7f };
    const f32 aspect = static_cast<f32>(preview.m_Renderer.m_Width) / static_cast<f32>(preview.m_Renderer.m_Height);
    const core::Mat4 viewProjection = Multiply
    (
        core::Perspective(PREVIEW_FIELD_OF_VIEW_Y, aspect, PREVIEW_NEAR, PREVIEW_FAR),
        LookAt(eye, { 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f })
    );
    preview.m_View.m_ViewProjection = viewProjection;
    preview.m_View.m_CameraPosition = eye;
    preview.m_CullView = MakeCullView(viewProjection, eye, PREVIEW_FAR, PassKind::FORWARD);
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

bool CreateMaterialPreview
(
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
    preview.m_Meshes = CreateMeshTable();
    preview.m_Materials = CreateMaterialTable();
    for (u32 shape = 0; shape < COUNT; ++shape)
    {
        preview.m_Shapes[shape] = AddMesh(preview.m_Meshes, MakeMesh(static_cast<MeshShape>(shape), 2));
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
    SetTransform(preview.m_Instances, preview.m_Meshes, preview.m_InstanceRow, ShapeTransform(preview.m_Shape, yaw));
}

bool RenderPreview(MaterialPreview& preview, std::vector<u8>& rgba)
{
    // The override is refreshed every frame: the program's parameter block may have been reallocated or edited.
    const bool useProgram = preview.m_Program != nullptr && !core::IsInvalidHandle(preview.m_Program->m_LitPipeline);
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
        &rgba
    );
}
}  // namespace render
