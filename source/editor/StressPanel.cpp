// source/editor/StressPanel.cpp
// Renderer Stress panel: builds the stress scene on demand, culls it each frame with the chosen path, shows the numbers.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include <editor/StressPanel.h>
#include <profile/Profile.h>
#include <ui/Theme.h>

#include "imgui.h"

namespace
{
using namespace editor;

constexpr u32 STRESS_INSTANCE_COUNTS[] = { 1000, 10000, 50000, 100000 };
constexpr const char* STRESS_COUNT_LABELS[] = { "1 000", "10 000", "50 000", "100 000" };
constexpr f32 ORBIT_RADIANS_PER_FRAME = 0.004f;
constexpr f32 DEFAULT_ASPECT = 16.0f / 9.0f;
constexpr u32 MAP_POINT_BUDGET = 8000;  // dots drawn per layer, so 100k instances stay cheap to draw

f64 NowMs()
{
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<f64, std::milli>(Clock::now().time_since_epoch()).count();
}

void RebuildStressScene(StressPanel& panel)
{
    render::DestroyStressScene(panel.m_Scene);
    panel.m_Scene = render::StressScene{};
    const u32 count = STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex];
    const f64 startMs = NowMs();
    render::CreateStressScene(panel.m_Scene, { .m_InstanceCount = count }, DEFAULT_ASPECT);
    panel.m_BuildMs = static_cast<f32>(NowMs() - startMs);
    panel.m_BuiltInstanceCount = count;
    panel.m_HistoryWriteIndex = 0;
    std::fill(std::begin(panel.m_History), std::end(panel.m_History), 0.0f);
}

void FormatOverlay(StressPanel& panel);

void StepStressFrame(StressPanel& panel)
{
    PROFILE_ZONE("stress.step");
    if (panel.m_Context.m_Jobs == nullptr)
    {
        return;
    }
    if (panel.m_BuiltInstanceCount != STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex])
    {
        RebuildStressScene(panel);
    }
    if (panel.m_IsRunning && panel.m_IsOrbiting)
    {
        panel.m_OrbitAngle += ORBIT_RADIANS_PER_FRAME;
    }
    const render::StressCameraState camera =
        render::MakeStressCamera(panel.m_BuiltInstanceCount, 2.0f, DEFAULT_ASPECT, panel.m_OrbitAngle);
    const render::CullView view = render::MakeCullView
    (
        camera.m_ViewProjection,
        camera.m_Position,
        camera.m_FarDistance,
        render::PassKind::FORWARD
    );
    render::FrameStats stats;
    render::PrepareDrawStreamSystem
    (
        panel.m_Context,
        panel.m_Scene.m_Instances,
        panel.m_Scene.m_Materials,
        view,
        panel.m_Scratch,
        panel.m_DrawStream,
        stats
    );
    panel.m_Stats = stats;
    FormatOverlay(panel);
    panel.m_History[panel.m_HistoryWriteIndex % STRESS_HISTORY_LENGTH] = stats.m_CpuMs;
    ++panel.m_HistoryWriteIndex;
    ++panel.m_FrameCount;
}

void DrawMap(const StressPanel& panel, ImVec2 origin, ImVec2 size)
{
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled
    (
        origin,
        ImVec2(origin.x + size.x, origin.y + size.y),
        ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
        6.0f
    );
    const std::vector<render::StressInstance>& instances = panel.m_Scene.m_SourceInstances;
    if (instances.empty())
    {
        return;
    }
    // bounds of the lattice in x / z (translation of the 3x4 affine: m_V[3], m_V[11])
    f32 minX = 1e30f, maxX = -1e30f, minZ = 1e30f, maxZ = -1e30f;
    for (const render::StressInstance& s : instances)
    {
        minX = std::min(minX, s.m_WorldFromLocal.m_Values[3]);
        maxX = std::max(maxX, s.m_WorldFromLocal.m_Values[3]);
        minZ = std::min(minZ, s.m_WorldFromLocal.m_Values[11]);
        maxZ = std::max(maxZ, s.m_WorldFromLocal.m_Values[11]);
    }
    const f32 pad = 12.0f;
    const f32 scale = std::min
    (
        (size.x - 2.0f * pad) / std::max(maxX - minX, 1.0f),
        (size.y - 2.0f * pad) / std::max(maxZ - minZ, 1.0f)
    );
    auto toMap = [&](f32 x, f32 z)
    {
        return ImVec2(origin.x + pad + (x - minX) * scale, origin.y + pad + (z - minZ) * scale);
    };
    const u32 stride = static_cast<u32>(instances.size()) / MAP_POINT_BUDGET + 1;
    for (u32 i = 0; i < instances.size(); i += stride)  // every instance, faint
    {
        const ImVec2 point =
            toMap(instances[i].m_WorldFromLocal.m_Values[3], instances[i].m_WorldFromLocal.m_Values[11]);
        drawList->AddRectFilled
        (
            point,
            ImVec2(point.x + 1.5f, point.y + 1.5f),
            ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 70)
        );
    }
    const std::vector<u32>& rows = panel.m_DrawStream.m_InstanceRows;  // what the camera sees, in draw order
    const u32 visibleStride = static_cast<u32>(rows.size()) / MAP_POINT_BUDGET + 1;
    const u32 colour = ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED);
    for (u32 i = 0; i < rows.size(); i += visibleStride)
    {
        if (rows[i] >= instances.size())
        {
            continue;
        }
        const ImVec2 point =
            toMap(instances[rows[i]].m_WorldFromLocal.m_Values[3], instances[rows[i]].m_WorldFromLocal.m_Values[11]);
        drawList->AddRectFilled(point, ImVec2(point.x + 2.2f, point.y + 2.2f), colour);
    }
    const render::StressCameraState camera =
        render::MakeStressCamera(panel.m_BuiltInstanceCount, 2.0f, DEFAULT_ASPECT, panel.m_OrbitAngle);
    const ImVec2 cam = toMap(camera.m_Position.m_X, camera.m_Position.m_Z);
    drawList->AddCircleFilled(cam, 5.0f, ui::ThemeColor(ui::ColorRole::ACTIVE_NODE), 16);
}

// The renderer's picture, scaled to the free area with the statistics over its corner; false when there is no picture yet.
bool DrawPicture(const StressPanel& panel)
{
    if (panel.m_TextureId == 0 || panel.m_TextureWidth == 0 || panel.m_TextureHeight == 0)
    {
        return false;
    }
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const f32 aspect = static_cast<f32>(panel.m_TextureWidth) / static_cast<f32>(panel.m_TextureHeight);
    const f32 width = std::max(std::min(available.x, available.y * aspect), 64.0f);
    const ImVec2 size(width, width / aspect);
    ImGui::Image(ImTextureRef(static_cast<ImTextureID>(panel.m_TextureId)), size);
    const ImVec2 corner = ImGui::GetItemRectMin();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 textSize = ImGui::CalcTextSize(panel.m_OverlayText);
    drawList->AddRectFilled
    (
        ImVec2(corner.x + 6.0f, corner.y + 6.0f),
        ImVec2(corner.x + 18.0f + textSize.x, corner.y + 14.0f + textSize.y),
        ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
        4.0f
    );
    drawList
        ->AddText(ImVec2(corner.x + 12.0f, corner.y + 10.0f), ui::ThemeColor(ui::ColorRole::TEXT), panel.m_OverlayText);
    return true;
}

// The statistics over the picture, in the panel and in the Viewport slot.
void FormatOverlay(StressPanel& panel)
{
    const render::FrameStats& stats = panel.m_Stats;
    std::snprintf
    (
        panel.m_OverlayText,
        sizeof(panel.m_OverlayText),
        "instances %u   visible %u (%.1f%%)\ndraws %u   CPU %.3f ms   (cull %.3f, sort %.3f, stream %.3f)",
        stats.m_InstancesTotal,
        stats.m_InstancesVisible,
        stats.m_InstancesTotal ? 100.0 * stats.m_InstancesVisible / stats.m_InstancesTotal : 0.0,
        stats.m_DrawCalls,
        static_cast<double>(stats.m_CpuMs),
        static_cast<double>(stats.m_CullMs),
        static_cast<double>(stats.m_SortMs),
        static_cast<double>(stats.m_StreamMs)
    );
}
}  // namespace

namespace editor
{
void DrawStressPanel(StressPanel& panel)
{
    if (!ImGui::Begin("Renderer Stress"))
    {
        panel.m_WantsPicture = false;
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(130.0f);
    ImGui::Combo("Instances", &panel.m_InstanceCountIndex, STRESS_COUNT_LABELS, 4);
    ImGui::SameLine();
    ImGui::Checkbox("Orbit", &panel.m_IsOrbiting);
    ImGui::SameLine();
    ImGui::Checkbox("Run", &panel.m_IsRunning);
    ImGui::RadioButton("Map", &panel.m_DisplayMode, 0);
    ImGui::SameLine();
    ImGui::RadioButton("3D", &panel.m_DisplayMode, 1);
    ImGui::SameLine();
    ImGui::Checkbox("Viewport", &panel.m_ShowsInViewport);
    panel.m_WantsPicture = panel.m_DisplayMode == 1 || panel.m_ShowsInViewport;
    if (panel.m_IsRunning || panel.m_FrameCount == 0)
    {
        StepStressFrame(panel);
    }
    const render::FrameStats& s = panel.m_Stats;
    ImGui::Text
    (
        "instances %u   visible %u (%.1f%%)   draws %u   pipeline changes %u   mesh changes %u   stream %u words",
        s.m_InstancesTotal,
        s.m_InstancesVisible,
        s.m_InstancesTotal ? 100.0 * s.m_InstancesVisible / s.m_InstancesTotal : 0.0,
        s.m_DrawCalls,
        s.m_PipelineChanges,
        s.m_MeshChanges,
        s.m_StreamWords
    );
    ImGui::Text
    (
        "CPU %.3f ms   cull %.3f   sort %.3f   stream %.3f   (scene build %.1f ms)",
        static_cast<double>(s.m_CpuMs),
        static_cast<double>(s.m_CullMs),
        static_cast<double>(s.m_SortMs),
        static_cast<double>(s.m_StreamMs),
        static_cast<double>(panel.m_BuildMs)
    );
    char overlay[48];
    const u32 last = (panel.m_HistoryWriteIndex + STRESS_HISTORY_LENGTH - 1) % STRESS_HISTORY_LENGTH;
    std::snprintf(overlay, sizeof(overlay), "CPU %.3f ms", static_cast<double>(panel.m_History[last]));
    ImGui::PushStyleColor(ImGuiCol_PlotLines, ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED));
    ImGui::PlotLines
    (
        "##cpu",
        panel.m_History,
        static_cast<int>(STRESS_HISTORY_LENGTH),
        static_cast<int>(panel.m_HistoryWriteIndex % STRESS_HISTORY_LENGTH),
        overlay,
        0.0f,
        FLT_MAX,
        ImVec2(ImGui::GetContentRegionAvail().x, 54.0f)
    );
    ImGui::PopStyleColor();
    if (panel.m_DisplayMode == 1 && DrawPicture(panel))
    {
        ImGui::End();
        return;
    }
    ImGui::TextDisabled
    (
        panel.m_DisplayMode == 1
            ? "no GPU picture available here; top view: dots = instances, bright = visible, orange = camera"
            : "top view: dots = instances, bright = visible, orange = camera"
    );
    const ImVec2 mapOrigin = ImGui::GetCursorScreenPos();
    const ImVec2 mapSize(ImGui::GetContentRegionAvail().x, std::max(ImGui::GetContentRegionAvail().y, 80.0f));
    DrawMap(panel, mapOrigin, mapSize);
    ImGui::Dummy(mapSize);
    ImGui::End();
}

void DestroyStressPanel(StressPanel& panel)
{
    render::DestroyStressScene(panel.m_Scene);
}
}  // namespace editor
