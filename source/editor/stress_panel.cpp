// source/editor/stress_panel.cpp
// Renderer Stress panel: builds the stress scene on demand, culls it each frame with the chosen path, shows the numbers.
#include <algorithm>
#include <chrono>
#include <cmath>

#include <editor/stress_panel.h>
#include <profile/profile.h>
#include <ui/theme.h>

#include "imgui.h"

namespace editor
{
namespace
{
constexpr u32 STRESS_COUNTS[] = { 1000, 10000, 50000, 100000 };
constexpr const char* STRESS_COUNT_LABELS[] = { "1 000", "10 000", "50 000", "100 000" };
constexpr u32 STRESS_WORKERS[] = { 0, 4, 8 };
constexpr const char* STRESS_WORKER_LABELS[] = { "0 workers (inline)", "4 workers", "8 workers" };
constexpr f32 ORBIT_PER_FRAME = 0.004f;
constexpr f32 DEFAULT_ASPECT = 16.0f / 9.0f;
constexpr f32 MAP_HEIGHT_FRACTION = 0.5f;
constexpr u32 MAP_POINT_BUDGET = 8000;  // dots drawn per layer, so 100k instances stay cheap to draw

f64 NowMs()
{
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<f64, std::milli>(Clock::now().time_since_epoch()).count();
}

void Rebuild(StressPanel& p)
{
    p.m_Entity.reset();
    p.m_Jobs.reset();
    render::DestroyStressScene(p.m_Scene);
    p.m_Scene = render::StressScene{};
    const u32 count = STRESS_COUNTS[p.m_CountIndex];
    const f64 t0 = NowMs();
    render::CreateStressScene(p.m_Scene, { .m_Count = count }, DEFAULT_ASPECT);
    p.m_BuildMs[0] = static_cast<f32>(NowMs() - t0);
    p.m_BuiltCount = count;
    p.m_BuiltWorkers = -1;
    p.m_HistoryNext[0] = p.m_HistoryNext[1] = 0;
    std::fill(&p.m_History[0][0], &p.m_History[0][0] + 2 * STRESS_HISTORY, 0.0f);
}

void BuildEntity(StressPanel& p)
{
    p.m_Entity.reset();
    p.m_Jobs = std::make_unique<jobs::JobSystem>(STRESS_WORKERS[p.m_WorkerIndex]);
    const f64 t0 = NowMs();
    p.m_Entity = render::CreateEntityRenderer(*p.m_Jobs, p.m_Scene.m_Materials);
    for (const render::StressInstance& source : p.m_Scene.m_Source)
    {
        render::EntityAddInstance
        (
            *p.m_Entity,
            p.m_Scene.m_Meshes,
            { .m_Mesh = p.m_Scene.m_Shapes[source.m_Shape],
              .m_Material = p.m_Scene.m_MaterialHandles[source.m_Material],
              .m_WorldFromLocal = source.m_WorldFromLocal }
        );
    }
    render::EntityFlush(*p.m_Entity);
    p.m_BuildMs[1] = static_cast<f32>(NowMs() - t0);
    p.m_BuiltWorkers = static_cast<i32>(p.m_WorkerIndex);
}

void Step(StressPanel& p)
{
    PROFILE_ZONE("stress.step");
    if (p.m_BuiltCount != STRESS_COUNTS[p.m_CountIndex])
    {
        Rebuild(p);
    }
    if (p.m_Mode == 1 && p.m_BuiltWorkers != p.m_WorkerIndex)
    {
        BuildEntity(p);
    }
    if (p.m_Running && p.m_Animate)
    {
        p.m_Orbit += ORBIT_PER_FRAME;
    }
    const render::StressCameraState camera = render::MakeStressCamera(p.m_BuiltCount, 2.0f, DEFAULT_ASPECT, p.m_Orbit);
    const render::CullView view =
        render::MakeCullView(camera.m_ViewProj, camera.m_Position, camera.m_FarDistance, render::PassKind::FORWARD);
    render::FrameStats stats;
    if (p.m_Mode == 0)
    {
        render::PrepareDrawStream(p.m_Scene.m_Instances, p.m_Scene.m_Materials, view, p.m_Scratch, p.m_Stream, stats);
    }
    else
    {
        render::EntityPrepareDrawStream(*p.m_Entity, view, p.m_Scratch, p.m_Stream, stats);
    }
    p.m_Stats = stats;
    f32* history = p.m_History[p.m_Mode];
    history[p.m_HistoryNext[p.m_Mode] % STRESS_HISTORY] = stats.m_CpuMs;
    ++p.m_HistoryNext[p.m_Mode];
    ++p.m_Frame;
}

void DrawMap(const StressPanel& p, ImVec2 origin, ImVec2 size)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), ui::Color(ui::Role::CANVAS_BG), 6.0f);
    const std::vector<render::StressInstance>& src = p.m_Scene.m_Source;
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
        const ImVec2 q = at(src[i].m_WorldFromLocal.m_V[3], src[i].m_WorldFromLocal.m_V[11]);
        dl->AddRectFilled(q, ImVec2(q.x + 1.5f, q.y + 1.5f), ui::WithAlpha(ui::Color(ui::Role::TEXT_DIM), 70));
    }
    const std::vector<u32>& rows = p.m_Stream.m_InstanceRows;  // what the camera sees, in draw order
    const u32 visibleStride = static_cast<u32>(rows.size()) / MAP_POINT_BUDGET + 1;
    const u32 colour = p.m_Mode == 0 ? ui::Color(ui::Role::ACCENT_HOVER) : ui::Color(ui::Role::STATUS_OK);
    for (u32 i = 0; i < rows.size(); i += visibleStride)
    {
        if (rows[i] >= src.size())
        {
            continue;
        }
        const ImVec2 q = at(src[rows[i]].m_WorldFromLocal.m_V[3], src[rows[i]].m_WorldFromLocal.m_V[11]);
        dl->AddRectFilled(q, ImVec2(q.x + 2.2f, q.y + 2.2f), colour);
    }
    const render::StressCameraState camera = render::MakeStressCamera(p.m_BuiltCount, 2.0f, DEFAULT_ASPECT, p.m_Orbit);
    const ImVec2 cam = at(camera.m_Position.m_X, camera.m_Position.m_Z);
    dl->AddCircleFilled(cam, 5.0f, ui::Color(ui::Role::ACTIVE_NODE), 16);
    dl->AddText
    (
        ImVec2(origin.x + 10.0f, origin.y + 8.0f),
        ui::Color(ui::Role::TEXT_DIM),
        "top view: dots = instances, bright = visible, orange = camera"
    );
}
}  // namespace

void DrawStressPanel(StressPanel& p)
{
    if (!ImGui::Begin("Renderer Stress"))
    {
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(130.0f);
    ImGui::Combo("Instances", &p.m_CountIndex, STRESS_COUNT_LABELS, 4);
    ImGui::SameLine();
    ImGui::RadioButton("DOD", &p.m_Mode, 0);
    ImGui::SameLine();
    ImGui::RadioButton("entity store", &p.m_Mode, 1);
    if (p.m_Mode == 1)
    {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(160.0f);
        ImGui::Combo("##workers", &p.m_WorkerIndex, STRESS_WORKER_LABELS, 3);
    }
    ImGui::SameLine();
    ImGui::Checkbox("Orbit", &p.m_Animate);
    ImGui::SameLine();
    ImGui::Checkbox("Run", &p.m_Running);
    if (p.m_Running || p.m_Frame == 0)
    {
        Step(p);
    }
    const render::FrameStats& s = p.m_Stats;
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
        "CPU %.3f ms   cull %.3f   sort %.3f   stream %.3f   (%s%s, scene build %.1f ms)",
        static_cast<double>(s.m_CpuMs),
        static_cast<double>(s.m_CullMs),
        static_cast<double>(s.m_SortMs),
        static_cast<double>(s.m_StreamMs),
        p.m_Mode == 0 ? "DOD" : "entity store ",
        p.m_Mode == 0 ? "" : STRESS_WORKER_LABELS[p.m_WorkerIndex],
        static_cast<double>(p.m_BuildMs[p.m_Mode])
    );
    // History of both paths: the one not selected stops where it was, so the comparison stays on screen.
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const f32 plotWidth = (avail.x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    for (int mode = 0; mode < 2; ++mode)
    {
        if (mode > 0)
        {
            ImGui::SameLine();
        }
        char overlay[48];
        const u32 last = (p.m_HistoryNext[mode] + STRESS_HISTORY - 1) % STRESS_HISTORY;
        std::snprintf
        (
            overlay,
            sizeof(overlay),
            "%s %.3f ms",
            mode == 0 ? "DOD" : "entity store",
            static_cast<double>(p.m_History[mode][last])
        );
        ImGui::PushStyleColor
        (
            ImGuiCol_PlotLines,
            mode == 0 ? ui::Color(ui::Role::ACCENT_HOVER) : ui::Color(ui::Role::STATUS_OK)
        );
        ImGui::PlotLines
        (
            mode == 0 ? "##dod" : "##entities",
            p.m_History[mode],
            static_cast<int>(STRESS_HISTORY),
            static_cast<int>(p.m_HistoryNext[mode] % STRESS_HISTORY),
            overlay,
            0.0f,
            FLT_MAX,
            ImVec2(plotWidth, 54.0f)
        );
        ImGui::PopStyleColor();
    }
    const ImVec2 mapOrigin = ImGui::GetCursorScreenPos();
    const ImVec2 mapSize(ImGui::GetContentRegionAvail().x, std::max(ImGui::GetContentRegionAvail().y, 80.0f) * 1.0f);
    DrawMap(p, mapOrigin, mapSize);
    ImGui::Dummy(mapSize);
    (void)MAP_HEIGHT_FRACTION;
    ImGui::End();
}

void DestroyStressPanel(StressPanel& p)
{
    p.m_Entity.reset();
    p.m_Jobs.reset();
    render::DestroyStressScene(p.m_Scene);
}
}  // namespace editor
