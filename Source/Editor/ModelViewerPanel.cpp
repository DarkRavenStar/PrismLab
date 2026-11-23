// Source/Editor/ModelViewerPanel.cpp
#include "Editor/ModelViewerPanel.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>

#include "SDL3/SDL.h"
#include "imgui.h"

namespace
{
constexpr f32 CONTROLS_WIDTH = 340.0f;
constexpr f32 CONTROLS_ITEM_WIDTH = 170.0f;

const std::vector<std::string> MODEL_EXTENSIONS = { ".gltf", ".glb" };
const std::vector<std::string> ENVIRONMENT_EXTENSIONS = { ".hdr" };

std::string LowercaseExtension(const std::filesystem::path& path)
{
    std::string extension = path.extension().string();
    std::transform
    (
        extension.begin(),
        extension.end(),
        extension.begin(),
        [](unsigned char letter)
        {
            return static_cast<char>(std::tolower(letter));
        }
    );
    return extension;
}

void CopyText(char* destination, u32 capacity, const char* source)
{
    std::snprintf(destination, capacity, "%s", source != nullptr ? source : "");
}

void RescanAssetFolders(editor::ModelViewerPanel& panel)
{
    editor::ScanAssetFolder(panel.m_ModelFolder, MODEL_EXTENSIONS, panel.m_ModelFileNames);
    editor::ScanAssetFolder(panel.m_EnvironmentFolder, ENVIRONMENT_EXTENSIONS, panel.m_EnvironmentFileNames);
    panel.m_ModelIndex = -1;
    panel.m_EnvironmentIndex = -1;
    panel.m_Request.m_ModelPath[0] = '\0';
    panel.m_Request.m_EnvironmentPath[0] = '\0';
    panel.m_IsScanned = true;
}

// A combo over `names` that writes the chosen file's full path into `path`; the first entry means "none".
void DrawFileCombo(
    const char* label,
    const char* noneLabel,
    const char* folder,
    const std::vector<std::string>& names,
    i32& index,
    char* path
)
{
    const char* preview = index < 0 ? noneLabel : names[static_cast<size_t>(index)].c_str();
    if (!ImGui::BeginCombo(label, preview))
    {
        return;
    }
    if (ImGui::Selectable(noneLabel, index < 0))
    {
        index = -1;
        path[0] = '\0';
    }
    for (size_t entry = 0; entry < names.size(); ++entry)
    {
        const bool selected = index == static_cast<i32>(entry);
        if (ImGui::Selectable(names[entry].c_str(), selected))
        {
            index = static_cast<i32>(entry);
            editor::JoinAssetPath(folder, names[entry].c_str(), path, editor::ASSET_PATH_CAPACITY);
        }
    }
    ImGui::EndCombo();
}

// The light list: the model's own lights on/off, and a few editable lights with a shadow section.
void DrawLightControls(editor::ModelViewerRequest& request)
{
    if (!ImGui::CollapsingHeader("Lights"))
    {
        return;
    }
    ImGui::Checkbox("Use the model's lights", &request.m_UsesModelLights);
    for (u32 index = 0; index < editor::PANEL_LIGHT_COUNT; ++index)
    {
        editor::PanelLight& light = request.m_Lights[index];
        ImGui::PushID(static_cast<int>(index));
        char title[32];
        std::snprintf(title, sizeof title, "Light %u", index + 1);
        ImGui::Checkbox("##enabled", &light.m_IsEnabled);
        ImGui::SameLine();
        if (ImGui::TreeNode(title))
        {
            int type = static_cast<int>(light.m_Type);
            ImGui::Combo("Type", &type, "Directional (lux)\0Point (candela)\0Spot (candela)\0");
            light.m_Type = static_cast<editor::PanelLightType>(type);
            ImGui::ColorEdit4("Colour", light.m_Color, ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_Float);
            ImGui::DragFloat("Intensity", &light.m_Intensity, 0.05f, 0.0f, 1000.0f, "%.2f");
            ImGui::SliderFloat("Azimuth", &light.m_AzimuthDegrees, 0.0f, 360.0f, "%.0f deg");
            ImGui::SliderFloat("Elevation", &light.m_ElevationDegrees, -89.0f, 89.0f, "%.0f deg");
            if (light.m_Type != editor::PanelLightType::DIRECTIONAL)
            {
                ImGui::SliderFloat("Distance", &light.m_DistanceRadii, 0.5f, 8.0f, "%.1f radii");
            }
            if (light.m_Type == editor::PanelLightType::SPOT)
            {
                ImGui::SliderFloat("Cone", &light.m_OuterConeDegrees, 5.0f, 80.0f, "%.0f deg");
            }
            if (light.m_Type == editor::PanelLightType::DIRECTIONAL)
            {
                ImGui::Checkbox("Casts shadows", &light.m_CastsShadow);
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    ImGui::Checkbox("Shadows", &request.m_IsShadowEnabled);
    ImGui::BeginDisabled(!request.m_IsShadowEnabled);
    ImGui::SliderFloat("Depth bias (texels)", &request.m_ShadowDepthBiasTexels, 0.0f, 8.0f, "%.1f");
    ImGui::SliderFloat("Normal bias (texels)", &request.m_ShadowNormalBiasTexels, 0.0f, 8.0f, "%.1f");
    ImGui::SliderInt("Filter radius (texels)", &request.m_ShadowPcfRadius, 0, 3);
    ImGui::EndDisabled();
}
}  // namespace

namespace editor
{
void ScanAssetFolder(const char* folder, const std::vector<std::string>& extensions, std::vector<std::string>& names)
{
    names.clear();
    if (folder == nullptr || folder[0] == '\0')
    {
        return;
    }
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(folder, error))
    {
        if (!entry.is_regular_file(error))
        {
            continue;
        }
        const std::string extension = LowercaseExtension(entry.path());
        if (std::find(extensions.begin(), extensions.end(), extension) != extensions.end())
        {
            names.push_back(entry.path().filename().string());
        }
    }
    std::sort(names.begin(), names.end());
}

bool JoinAssetPath(const char* folder, const char* name, char* out, u32 capacity)
{
    const int written = std::snprintf(out, capacity, "%s/%s", folder, name);
    return written > 0 && static_cast<u32>(written) < capacity;
}

void DrawModelViewerPanel(ModelViewerPanel& panel)
{
    if (!ImGui::Begin("Model Viewer"))
    {
        panel.m_WantsPicture = false;
        ImGui::End();
        return;
    }
    panel.m_WantsPicture = true;
    if (!panel.m_IsScanned)
    {
        CopyText(panel.m_ModelFolder, ASSET_PATH_CAPACITY, SDL_getenv("PRISMLAB_MODELS"));
        CopyText(panel.m_EnvironmentFolder, ASSET_PATH_CAPACITY, SDL_getenv("PRISMLAB_ENVIRONMENTS"));
        RescanAssetFolders(panel);
    }
    ModelViewerRequest& request = panel.m_Request;
    // Controls on the left, the picture takes the rest (a short dock tab still shows the picture).
    ImGui::BeginChild("controls", ImVec2(CONTROLS_WIDTH, 0.0f));
    ImGui::PushItemWidth(CONTROLS_ITEM_WIDTH);
    bool folderEdited = ImGui::InputText("Model folder", panel.m_ModelFolder, ASSET_PATH_CAPACITY);
    folderEdited |= ImGui::InputText("Environment folder", panel.m_EnvironmentFolder, ASSET_PATH_CAPACITY);
    if (folderEdited)
    {
        RescanAssetFolders(panel);
    }
    DrawFileCombo
    (
        "Model",
        "(built-in sphere)",
        panel.m_ModelFolder,
        panel.m_ModelFileNames,
        panel.m_ModelIndex,
        request.m_ModelPath
    );
    DrawFileCombo
    (
        "Environment",
        "(procedural sky)",
        panel.m_EnvironmentFolder,
        panel.m_EnvironmentFileNames,
        panel.m_EnvironmentIndex,
        request.m_EnvironmentPath
    );
    ImGui::BeginDisabled(!panel.m_HasGraphMaterial);
    int materialSource = request.m_UsesGraphMaterial && panel.m_HasGraphMaterial ? 1 : 0;
    ImGui::RadioButton("Model materials", &materialSource, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Open material graph", &materialSource, 1);
    request.m_UsesGraphMaterial = materialSource == 1;
    ImGui::EndDisabled();
    ImGui::SliderFloat("Exposure", &request.m_Exposure, 0.1f, 8.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
    ImGui::SliderFloat("Environment rotation", &request.m_EnvironmentRotation, 0.0f, 360.0f, "%.0f deg");
    ImGui::Checkbox("Orbit", &request.m_IsOrbiting);
    DrawLightControls(request);
    if (panel.m_ModelFileNames.empty() && panel.m_EnvironmentFileNames.empty())
    {
        ImGui::TextDisabled("Set PRISMLAB_MODELS / PRISMLAB_ENVIRONMENTS or type a folder above.");
    }
    if (!panel.m_Status.empty())
    {
        ImGui::TextWrapped("%s", panel.m_Status.c_str());
    }
    ImGui::PopItemWidth();
    ImGui::EndChild();
    ImGui::SameLine();
    if (panel.m_Texture != 0 && panel.m_TextureWidth != 0 && panel.m_TextureHeight != 0)
    {
        const ImVec2 available = ImGui::GetContentRegionAvail();
        const f32 aspect = static_cast<f32>(panel.m_TextureWidth) / static_cast<f32>(panel.m_TextureHeight);
        const f32 width = std::max(std::min(available.x, available.y * aspect), 64.0f);
        ImGui::Image(ImTextureRef(static_cast<ImTextureID>(panel.m_Texture)), ImVec2(width, width / aspect));
    }
    else
    {
        ImGui::TextDisabled
        (
            panel.m_IsRendererAvailable ? "waiting for the first picture"
                                        : "no renderer viewer yet (glTF + PBR + IBL are being built in the renderer)"
        );
    }
    ImGui::End();
}
}  // namespace editor
