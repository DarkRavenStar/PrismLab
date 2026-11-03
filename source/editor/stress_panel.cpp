// source/editor/stress_panel.cpp
// Renderer Stress panel: builds the stress scene on demand, culls it each frame with the chosen path, shows the numbers.
#include <algorithm>
#include <chrono>
#include <cmath>

#include <editor/stress_panel.h>
#include <profile/Profile.h>
#include <ui/Theme.h>

#include "imgui.h"

namespace
{
using namespace editor;

constexpr u32 STRESS_COUNTS[] = { 1000, 10000, 50000, 100000 };
constexpr const char* STRESS_COUNT_LABELS[] = { "1 000", "10 000", "50 000", "100 000" };
constexpr f32 ORBIT_PER_FRAME = 0.004f;
constexpr f32 DEFAULT_ASPECT = 16.0f / 9.0f;
constexpr u32 MAP_POINT_BUDGET = 8000;  // dots drawn per layer, so 100k instances stay cheap to draw

f64 NowMs()
{
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<f64, std::milli>(Clock::now().time_since_epoch()).count();
}

void Rebuild(StressPanel& panel)
{
    render::DestroyStressScene(panel.m_Scene);
    panel.m_Scene = render::StressScene{};
    const u32 count = STRESS_COUNTS[panel.m_CountIndex];
    const f64 t0 = NowMs();
    render::CreateStressScene(panel.m_Scene, { .m_Count = count }, DEFAULT_ASPECT);
    panel.m_BuildMs = static_cast<f32>(NowMs() - t0);
    panel.m_BuiltCount = count;
    panel.m_HistoryNext = 0;
    std::fill(std::begin(panel.m_History), std::end(panel.m_History), 0.0f);
}

void FormatOverlay(StressPanel& panel);

void Step(StressPanel& panel)
{
    PROFILE_ZONE("stress.step");
    if (panel.m_BuiltCount != STRESS_COUNTS[panel.m_CountIndex])
    {
        Rebuild(panel);
    }
    if (panel.m_Running && panel.m_Animate)
    {
        panel.m_Orbit += ORBIT_PER_FRAME;
    }
    const render::StressCameraState camera =
        render::MakeStressCamera(panel.m_BuiltCount, 2.0f, DEFAULT_ASPECT, panel.m_Orbit);
    const render::CullView view =
        render::MakeCullView(camera.m_ViewProj, camera.m_Position, camera.m_FarDistance, render::PassKind::FORWARD);
    render::FrameStats stats;
    render::PrepareDrawStream
    (
        panel.m_Scene.m_Instances,
        panel.m_Scene.m_Materials,
        view,
        panel.m_Scratch,
        panel.m_Stream,
        stats
    );
    panel.m_Stats = stats;
    FormatOverlay(panel);
    panel.m_History[panel.m_HistoryNext % STRESS_HISTORY] = stats.m_CpuMs;
    ++panel.m_HistoryNext;
    ++panel.m_Frame;
}

void DrawMap(const StressPanel& panel, ImVec2 origin, ImVec2 size)
{
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList
        ->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND), 6.0f);
    const std::vector<render::StressInstance>& src = panel.m_Scene.m_Source;
    if (src.empty())
    {
        return;
    }
    // bounds of the lattice in x / z (translation of the 3x4 affine: m_V[3], m_V[11])
    f32 minX = 1e30f, maxX = -1e30f, minZ = 1e30f, maxZ = -1e30f;
    for (const render::StressInstance& s : src)
    {
        minX = std::min(minX, s.m_WorldFromLocal.m_V[3]);
        maxX = std::max(maxX, s.m_WorldFromLocal.m_V[3]);
        minZ = std::min(minZ, s.m_WorldFromLocal.m_V[11]);
        maxZ = std::max(maxZ, s.m_WorldFromLocal.m_V[11]);
    }
    const f32 pad = 12.0f;
    const f32 scale = std::min
    (
        (size.x - 2.0f * pad) / std::max(maxX - minX, 1.0f),
        (size.y - 2.0f * pad) / std::max(maxZ - minZ, 1.0f)
    );
    auto at = [&](f32 x, f32 z)
    {
        return ImVec2(origin.x + pad + (x - minX) * scale, origin.y + pad + (z - minZ) * scale);
    };
    const u32 stride = static_cast<u32>(src.size()) / MAP_POINT_BUDGET + 1;
    for (u32 i = 0; i < src.size(); i += stride)  // every instance, faint
    {
        const ImVec2 point = at(src[i].m_WorldFromLocal.m_V[3], src[i].m_WorldFromLocal.m_V[11]);
        drawList->AddRectFilled
        (
            point,
            ImVec2(point.x + 1.5f, point.y + 1.5f),
            ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 70)
        );
    }
    const std::vector<u32>& rows = panel.m_Stream.m_InstanceRows;  // what the camera sees, in draw order
    const u32 visibleStride = static_cast<u32>(rows.size()) / MAP_POINT_BUDGET + 1;
    const u32 colour = ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED);
    for (u32 i = 0; i < rows.size(); i += visibleStride)
    {
        if (rows[i] >= src.size())
        {
            continue;
        }
        const ImVec2 point = at(src[rows[i]].m_WorldFromLocal.m_V[3], src[rows[i]].m_WorldFromLocal.m_V[11]);
        drawList->AddRectFilled(point, ImVec2(point.x + 2.2f, point.y + 2.2f), colour);
    }
    const render::StressCameraState camera =
        render::MakeStressCamera(panel.m_BuiltCount, 2.0f, DEFAULT_ASPECT, panel.m_Orbit);
    const ImVec2 cam = at(camera.m_Position.m_X, camera.m_Position.m_Z);
    drawList->AddCircleFilled(cam, 5.0f, ui::ThemeColor(ui::ColorRole::ACTIVE_NODE), 16);
}

// The renderer's picture, scaled to the free area with the statistics over its corner; false when there is no picture yet.
bool DrawPicture(const StressPanel& panel)
{
    if (panel.m_Texture == 0 || panel.m_TextureWidth == 0 || panel.m_TextureHeight == 0)
    {
        return false;
    }
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const f32 aspect = static_cast<f32>(panel.m_TextureWidth) / static_cast<f32>(panel.m_TextureHeight);
    const f32 width = std::max(std::min(available.x, available.y * aspect), 64.0f);
    const ImVec2 size(width, width / aspect);
    ImGui::Image(ImTextureRef(static_cast<ImTextureID>(panel.m_Texture)), size);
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
    drawList->AddText(ImVec2(corner.x + 12.0f, corner.y + 10.0f), ui::ThemeColor(ui::ColorRole::TEXT), panel.m_OverlayText);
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
        panel.m_WantPicture = false;
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(130.0f);
    ImGui::Combo("Instances", &panel.m_CountIndex, STRESS_COUNT_LABELS, 4);
    ImGui::SameLine();
    ImGui::Checkbox("Orbit", &panel.m_Animate);
    ImGui::SameLine();
    ImGui::Checkbox("Run", &panel.m_Running);
    ImGui::RadioButton("Map", &panel.m_View, 0);
    ImGui::SameLine();
    ImGui::RadioButton("3D", &panel.m_View, 1);
    ImGui::SameLine();
    ImGui::Checkbox("Viewport", &panel.m_ToViewport);
    panel.m_WantPicture = panel.m_View == 1 || panel.m_ToViewport;
    if (panel.m_Running || panel.m_Frame == 0)
    {
        Step(panel);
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
    const u32 last = (panel.m_HistoryNext + STRESS_HISTORY - 1) % STRESS_HISTORY;
    std::snprintf(overlay, sizeof(overlay), "CPU %.3f ms", static_cast<double>(panel.m_History[last]));
    ImGui::PushStyleColor(ImGuiCol_PlotLines, ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED));
    ImGui::PlotLines
    (
        "##cpu",
        panel.m_History,
        static_cast<int>(STRESS_HISTORY),
        static_cast<int>(panel.m_HistoryNext % STRESS_HISTORY),
        overlay,
        0.0f,
        FLT_MAX,
        ImVec2(ImGui::GetContentRegionAvail().x, 54.0f)
    );
    ImGui::PopStyleColor();
    if (panel.m_View == 1 && DrawPicture(panel))
    {
        ImGui::End();
        return;
    }
    ImGui::TextDisabled
    (
        panel.m_View == 1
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
