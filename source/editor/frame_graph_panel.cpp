// source/editor/frame_graph_panel.cpp
// Frame Graph panel: FgDebugView -> canvas rows, summary, resource table.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include <editor/frame_graph_panel.h>
#include <ui/Theme.h>

#include "imgui.h"

namespace
{
using namespace editor;

constexpr f32 PASS_COLUMN = 270.0f;
constexpr f32 PASS_Y = 40.0f;
constexpr f32 PASS_ROW = 215.0f;
constexpr u32 PASSES_PER_ROW = 3;  // longer plans wrap onto a second row
constexpr f32 TABLE_MIN_HEIGHT = 120.0f;
constexpr f32 LIFETIME_BAR_WIDTH = 150.0f;

std::string Bytes(u64 bytes)
{
    char text[32];
    if (bytes >= (1u << 20))
    {
        std::snprintf(text, sizeof(text), "%.2f MiB", static_cast<double>(bytes) / (1 << 20));
    }
    else if (bytes >= 1024)
    {
        std::snprintf(text, sizeof(text), "%.1f KiB", static_cast<double>(bytes) / 1024.0);
    }
    else
    {
        std::snprintf(text, sizeof(text), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return text;
}

const render::FgDebugResource* FindResource(const render::FgDebugView& view, const std::string& name)
{
    for (const render::FgDebugResource& r : view.m_Resources)
    {
        if (r.m_Name == name)
        {
            return &r;
        }
    }
    return nullptr;
}

const char* Stable(FrameGraphPanel& panel, const std::string& text)
{
    panel.m_Names.push_back(text);
    return panel.m_Names.back().c_str();
}
}  // namespace

namespace editor
{
render::FgDebugView MakeDemoFrameGraph()
{
    using namespace render;
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgExecuteFn none = [](const FgPassContext&)
    {
    };
    const FgTexture backbuffer =
        FgImport(graph, { .m_Name = "Backbuffer", .m_Width = 1280, .m_Height = 720 }, false, 0);
    FgMarkOutput(graph, backbuffer);
    FgTexture shadow{};
    FgTexture scene{};
    FgTexture depth{};
    FgTexture bloom{};
    FgAddPass
    (
        graph,
        "ShadowMap",
        [&](FgPassBuilder& builder)
        {
            shadow = FgCreate
            (
                builder,
                { .m_Name = "ShadowMap", .m_Width = 1024, .m_Height = 1024, .m_Format = FgFormat::D32F }
            );
            FgWriteDepth(builder, shadow, { .m_HasClear = true, .m_Clear = { 1.0f } });
        },
        none
    );
    FgAddPass
    (
        graph,
        "Forward",
        [&](FgPassBuilder& builder)
        {
            FgSample(builder, shadow);
            scene = FgCreate
            (
                builder,
                { .m_Name = "SceneColor", .m_Width = 1280, .m_Height = 720, .m_Format = FgFormat::RGBA16F }
            );
            depth =
                FgCreate(builder, { .m_Name = "Depth", .m_Width = 1280, .m_Height = 720, .m_Format = FgFormat::D32F });
            FgWriteColor(builder, scene, { .m_HasClear = true });
            FgWriteDepth(builder, depth, { .m_HasClear = true, .m_Clear = { 1.0f } });
        },
        none
    );
    FgAddPass
    (
        graph,
        "Particles",
        [&](FgPassBuilder& builder)
        {
            FgWriteColor(builder, scene, { .m_LoadPrevious = true });
            FgWriteDepth(builder, depth, { .m_LoadPrevious = true });
        },
        none
    );
    FgAddPass
    (
        graph,
        "Bloom",
        [&](FgPassBuilder& builder)
        {
            FgSample(builder, scene);
            bloom = FgCreate
            (
                builder,
                { .m_Name = "BloomHalf", .m_Width = 640, .m_Height = 360, .m_Format = FgFormat::RGBA16F }
            );
            FgWriteColor(builder, bloom, { .m_HasClear = true });
        },
        none
    );
    FgAddPass
    (
        graph,
        "Tonemap",
        [&](FgPassBuilder& builder)
        {
            FgSample(builder, scene);
            FgSample(builder, bloom);
            FgWriteColor(builder, backbuffer, { .m_HasClear = true });
        },
        none
    );
    FgAddPass
    (
        graph,
        "DebugOverlay",  // nobody reads its result: culled
        [&](FgPassBuilder& builder)
        {
            const FgTexture debug = FgCreate(builder, { .m_Name = "DebugTex", .m_Width = 1280, .m_Height = 720 });
            FgWriteColor(builder, debug, { .m_HasClear = true });
        },
        none
    );
    FgAddPass
    (
        graph,
        "Screenshot",
        [&](FgPassBuilder& builder)
        {
            FgReadback(builder, backbuffer);
            FgSideEffect(builder);
        },
        none
    );
    FgCompile(graph, pool);
    return FgBuildDebugView(graph);
}

void SetFrameGraph(FrameGraphPanel& panel, const render::FgDebugView& view, bool live)
{
    panel.m_View = view;
    panel.m_Live = live;
    panel.m_Nodes.clear();
    panel.m_Sockets.clear();
    panel.m_Links.clear();
    panel.m_Frames.clear();
    panel.m_Names.clear();
    const render::FgDebugView& v = panel.m_View;
    // socket index of (pass, resource name, output?) for the links
    struct Slot
    {
        u32 m_Pass;
        std::string m_Name;
        bool m_Output;
        u32 m_Socket;
    };
    std::vector<Slot> slots;
    for (u32 p = 0; p < v.m_Passes.size(); ++p)
    {
        const render::FgDebugPass& pass = v.m_Passes[p];
        ui::NodeRow node;
        node.m_Title = Stable(panel, pass.m_Name);
        const bool copy = pass.m_Group >= 0 && static_cast<u32>(pass.m_Group) < v.m_Groups.size() &&
                          v.m_Groups[static_cast<u32>(pass.m_Group)].m_Kind == render::FgPassKind::COPY;
        node.m_Category = copy ? ui::NodeCategory::UTILITY : ui::NodeCategory::SHADER;
        node.m_Flags = (pass.m_Culled ? ui::NODE_BYPASSED : 0u);
        node.m_Position = { static_cast<f32>(p % PASSES_PER_ROW) * PASS_COLUMN,
                       PASS_Y + static_cast<f32>(p / PASSES_PER_ROW) * PASS_ROW };
        node.m_FirstSocket = static_cast<u32>(panel.m_Sockets.size());
        node.m_OutputCount = static_cast<u16>(pass.m_Writes.size());
        node.m_InputCount = static_cast<u16>(pass.m_Reads.size());
        if (pass.m_Group >= 0)
        {
            node.m_Badge = Stable(panel, "RP" + std::to_string(pass.m_Group));
        }
        auto addSocket = [&](const std::string& name, bool output)
        {
            const render::FgDebugResource* r = FindResource(v, name);
            ui::SocketRow row;
            row.m_Name = Stable(panel, name);
            row.m_Type = ui::SocketType::TEXTURE;
            row.m_Shape =
                (r && r->m_Format == render::FgFormat::D32F) ? ui::SocketShape::DIAMOND : ui::SocketShape::SQUARE;
            row.m_HasValue = false;
            slots.push_back({ p, name, output, static_cast<u32>(panel.m_Sockets.size()) });
            panel.m_Sockets.push_back(row);
        };
        for (const std::string& w : pass.m_Writes)
        {
            addSocket(w, true);
        }
        for (const std::string& r : pass.m_Reads)
        {
            addSocket(r, false);
        }
        panel.m_Nodes.push_back(node);
    }
    // writer -> later readers of the same texture
    for (const Slot& out : slots)
    {
        if (!out.m_Output)
        {
            continue;
        }
        for (const Slot& in : slots)
        {
            if (!in.m_Output && in.m_Pass > out.m_Pass && in.m_Name == out.m_Name)
            {
                panel.m_Links.push_back({ out.m_Socket, in.m_Socket });
            }
        }
    }
    // a frame around the passes of every compiled render pass that holds more than one declared pass
    for (u32 g = 0; g < v.m_Groups.size(); ++g)
    {
        const render::FgDebugGroup& group = v.m_Groups[g];
        if (group.m_Passes.size() < 2)
        {
            continue;
        }
        u32 first = 0xffffffffu;
        u32 last = 0;
        for (u32 p = 0; p < v.m_Passes.size(); ++p)
        {
            if (v.m_Passes[p].m_Group == static_cast<i32>(g))
            {
                first = std::min(first, p);
                last = std::max(last, p);
            }
        }
        ui::FrameRow frame;
        frame.m_Title = Stable(panel, "Render pass " + std::to_string(g) + " (merged)");
        // the member nodes are adjacent in declaration order; with wrapping they may sit in one row only
        const ui::Vec2 pa = panel.m_Nodes[first].m_Position;
        const ui::Vec2 pb = panel.m_Nodes[last].m_Position;
        frame.m_Position = { std::min(pa.x, pb.x) - 24.0f, std::min(pa.y, pb.y) - 60.0f };
        frame.m_Size = { std::abs(pb.x - pa.x) + ui::NODE_WIDTH + 48.0f, std::abs(pb.y - pa.y) + 250.0f };
        frame.m_NestingDepth = static_cast<u8>(g % 3);
        panel.m_Frames.push_back(frame);
    }
    panel.m_Canvas.m_IsFitPending = true;
    panel.m_Canvas.m_InitialMinZoom = 0.6f;
    panel.m_Options.m_ShowMinimap = false;
    panel.m_Options.m_EmptyHint = "No frame graph yet";
}

void DrawFrameGraphPanel(FrameGraphPanel& panel)
{
    if (!ImGui::Begin("Frame Graph"))
    {
        ImGui::End();
        return;
    }
    const render::FgStats& s = panel.m_View.m_Stats;
    ImGui::TextDisabled("%s", panel.m_Live ? "live renderer" : "demo frame");
    ImGui::SameLine();
    ImGui::Text
    (
        "   %u passes (%u culled, %u merged)   %u render pass(es), %u copy   attachment traffic %s   transients %s -> "
        "pool %s (%u slots)",
        s.m_PassesDeclared,
        s.m_PassesCulled,
        s.m_PassesMerged,
        s.m_RenderPasses,
        s.m_CopyPasses,
        Bytes(s.m_AttachmentBytes).c_str(),
        Bytes(s.m_TransientBytes).c_str(),
        Bytes(s.m_PoolBytesUsed).c_str(),
        s.m_PoolSlotsUsed
    );
    if (!panel.m_View.m_Diagnostics.empty())
    {
        ImGui::TextColored
        (
            ImVec4(1.0f, 0.42f, 0.42f, 1.0f),
            "frame graph diagnostics: %zu (see FgDescribe)",
            panel.m_View.m_Diagnostics.size()
        );
    }
    const f32 tableHeight = std::max(TABLE_MIN_HEIGHT, ImGui::GetContentRegionAvail().y * 0.38f);
    ImGui::BeginChild
    (
        "##fg_canvas",
        ImVec2(0, ImGui::GetContentRegionAvail().y - tableHeight - 6.0f),
        ImGuiChildFlags_None,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    const ui::GraphView graph{ std::span<const ui::NodeRow>(panel.m_Nodes),
                               std::span<const ui::SocketRow>(panel.m_Sockets),
                               std::span<const ui::LinkRow>(panel.m_Links),
                               std::span<const ui::FrameRow>(panel.m_Frames) };
    ui::DrawCanvas(panel.m_Canvas, graph, panel.m_Options, panel.m_Events);  // read only: the events are ignored
    ImGui::EndChild();

    if (ImGui::BeginTable
        (
            "##fg_resources",
            7,
            ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp |
                ImGuiTableFlags_BordersInnerV
        ))
    {
        ImGui::TableSetupColumn("Texture");
        ImGui::TableSetupColumn("Size");
        ImGui::TableSetupColumn("Format");
        ImGui::TableSetupColumn("Bytes");
        ImGui::TableSetupColumn("Lifetime (render passes)");
        ImGui::TableSetupColumn("Slot");
        ImGui::TableSetupColumn("Shares slot with");
        ImGui::TableHeadersRow();
        const i32 groups = static_cast<i32>(std::max<std::size_t>(panel.m_View.m_Groups.size(), 1));
        for (const render::FgDebugResource& r : panel.m_View.m_Resources)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(r.m_Name.c_str());
            if (r.m_Imported)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("imported%s", r.m_Output ? ", output" : "");
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%u x %u", r.m_Width, r.m_Height);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(render::FgFormatName(r.m_Format));
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(Bytes(r.m_Bytes).c_str());
            ImGui::TableSetColumnIndex(4);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const f32 h = ImGui::GetTextLineHeight();
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            drawList
                ->AddRectFilled(p, ImVec2(p.x + LIFETIME_BAR_WIDTH, p.y + h), ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND), 3.0f);
            if (r.m_FirstGroup >= 0)
            {
                const f32 w = LIFETIME_BAR_WIDTH / static_cast<f32>(groups);
                drawList->AddRectFilled
                (
                    ImVec2(p.x + w * static_cast<f32>(r.m_FirstGroup), p.y),
                    ImVec2(p.x + w * static_cast<f32>(r.m_LastGroup + 1), p.y + h),
                    r.m_Imported ? ui::ThemeColor(ui::ColorRole::ACCENT) : ui::ThemeColor(ui::ColorRole::STATUS_OK),
                    3.0f
                );
            }
            ImGui::Dummy(ImVec2(LIFETIME_BAR_WIDTH, h));
            ImGui::TableSetColumnIndex(5);
            if (r.m_Slot >= 0)
            {
                ImGui::Text("%d", r.m_Slot);
            }
            else
            {
                ImGui::TextDisabled("-");
            }
            ImGui::TableSetColumnIndex(6);
            std::string shared;
            for (const std::string& other : r.m_SharesSlotWith)
            {
                shared += (shared.empty() ? "" : ", ") + other;
            }
            ImGui::TextUnformatted(shared.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::End();
}
}  // namespace editor
