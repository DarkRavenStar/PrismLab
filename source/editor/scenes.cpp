// source/editor/scenes.cpp
// Built-in demo scenes so the look can be checked without input: "material" (a small material graph), "stress"
// (200 nodes, all socket types, frames and reroutes), "showcase" (every card state) and "empty".
#include <cstring>

#include <editor/catalogue.h>
#include <editor/document.h>
#include <editor/document_mock.h>
#include <editor/graph_document.h>
#include <editor/material_document.h>
#include <ui/Canvas.h>

namespace
{
using namespace editor;

constexpr const char* SCENE_NAMES[] = { "material", "stress", "showcase", "empty" };

    // Adds a node without an undo entry (scene building).
u32 Put(MockDocument& doc, const char* kind, f32 x, f32 y, u32 flags = 0)
{
    const u32 index = FindKind(kind);
    const u32 node = doc.AddNode(index, { x, y });
    doc.Data().m_Nodes[node].m_Flags |= flags;
    return node;
}

u32 OwnerNode(const MockData& data, u32 socket)
{
    for (u32 i = 0; i < data.m_Nodes.size(); ++i)
    {
        const ui::NodeRow& n = data.m_Nodes[i];
        if (socket >= n.m_FirstSocket && socket < n.m_FirstSocket + n.m_OutputCount + n.m_InputCount)
        {
            return i;
        }
    }
    return 0;
}

u32 FindSocket(const MockData& data, u32 node, const char* name, bool output)
{
    const ui::NodeRow& n = data.m_Nodes[node];
    const u32 begin = output ? 0u : n.m_OutputCount;
    const u32 end = output ? n.m_OutputCount : static_cast<u32>(n.m_OutputCount) + n.m_InputCount;
    for (u32 s = begin; s < end; ++s)
    {
        if (std::strcmp(data.m_Sockets[n.m_FirstSocket + s].m_Name, name) == 0)
        {
            return n.m_FirstSocket + s;
        }
    }
    return ui::INVALID_INDEX;
}

void Link(MockDocument& doc, u32 from, const char* outName, u32 to, const char* inName)
{
    const u32 out = FindSocket(doc.Data(), from, outName, true);
    const u32 in = FindSocket(doc.Data(), to, inName, false);
    if (out != ui::INVALID_INDEX && in != ui::INVALID_INDEX)
    {
        doc.Data().m_Links.push_back({ out, in });
    }
}

std::unique_ptr<MockDocument> BuildMaterial()
{
    auto doc = std::make_unique<MockDocument>("Material: copper");
    const u32 coord = Put(*doc, "Texture Coordinate", 0, 140);
    const u32 mapping = Put(*doc, "Mapping", 310, 70);
    const u32 noise = Put(*doc, "Noise Texture", 640, -40);
    const u32 image = Put(*doc, "Image Texture", 640, 420, ui::NODE_COMPILING);
    const u32 ramp = Put(*doc, "Color Ramp", 970, -40);
    const u32 normalMap = Put(*doc, "Normal Map", 970, 420);
    const u32 mix = Put(*doc, "Mix Color", 1300, 40);
    const u32 value = Put(*doc, "Value", 1300, 400);
    const u32 principled = Put(*doc, "Principled BSDF", 1640, -20, ui::NODE_ACTIVE);
    const u32 emission = Put(*doc, "Emission", 1640, 410, ui::NODE_BYPASSED);
    const u32 output = Put(*doc, "Material Output", 1980, 110);
    const u32 reroute = doc->AddReroute({ 1530, 452 }, ui::SocketType::FLOAT);
    doc->Data().m_Nodes[mix].m_Width = 250.0f;

    Link(*doc, coord, "UV", mapping, "Vector");
    Link(*doc, mapping, "Vector", noise, "Vector");
    Link(*doc, mapping, "Vector", image, "Vector");
    Link(*doc, noise, "Fac", ramp, "Fac");
    Link(*doc, ramp, "Color", mix, "A");
    Link(*doc, image, "Color", mix, "B");
    Link(*doc, image, "Color", normalMap, "Color");
    Link(*doc, mix, "Result", principled, "Base Color");
    Link(*doc, normalMap, "Normal", principled, "Normal");
    Link(*doc, value, "Value", reroute, "");
    Link(*doc, reroute, "", principled, "Roughness");
    Link(*doc, principled, "BSDF", output, "Surface");
    Link(*doc, emission, "Emission", output, "Volume");
    doc->AddFrame("Procedural colour", { 612.0f, -96.0f }, { 632.0f, 366.0f }, 0);
    doc->AddFrame("Surface detail", { 612.0f, 356.0f }, { 632.0f, 330.0f }, 1);
    doc->Reset();
    return doc;
}

struct Lcg
{
    u32 m_State = 12345;

    u32 Next()
    {
        m_State = m_State * 1664525u + 1013904223u;
        return m_State >> 8;
    }
};

std::unique_ptr<MockDocument> BuildStress()
{
    constexpr u32 COLUMNS = 19;
    constexpr u32 ROWS = 10;
    constexpr u32 REROUTES = 10;
    constexpr f32 COLUMN_SPACING = 310.0f;
    constexpr f32 ROW_SPACING = 340.0f;
    auto doc = std::make_unique<MockDocument>("Stress: 200 nodes (190 cards, 10 reroutes)");
    const std::vector<NodeKind>& kinds = Catalogue();
    Lcg rng;
    std::vector<u32> grid(COLUMNS * ROWS, ui::INVALID_INDEX);
    for (u32 c = 0; c < COLUMNS; ++c)
    {
        for (u32 r = 0; r < ROWS; ++r)
        {
            const u32 kind = rng.Next() % static_cast<u32>(kinds.size());
            const f32 jitterY = static_cast<f32>(rng.Next() % 40);
            u32 flags = 0;
            const u32 roll = rng.Next() % 40;
            if (roll == 0)
            {
                flags = ui::NODE_ERROR;
            }
            else if (roll == 1)
            {
                flags = ui::NODE_BYPASSED;
            }
            else if (roll == 2)
            {
                flags = ui::NODE_COLLAPSED;
            }
            const u32 node = doc->AddNode
            (
                kind,
                { static_cast<f32>(c) * COLUMN_SPACING, static_cast<f32>(r) * ROW_SPACING + jitterY }
            );
            doc->Data().m_Nodes[node].m_Flags |= flags;
            grid[r * COLUMNS + c] = node;
        }
    }
    // Links: every node after the first column takes up to two inputs from the previous column.
    MockData& d = doc->Data();
    for (u32 c = 1; c < COLUMNS; ++c)
    {
        for (u32 r = 0; r < ROWS; ++r)
        {
            const ui::NodeRow& to = d.m_Nodes[grid[r * COLUMNS + c]];
            u32 made = 0;
            for (u32 i = 0; i < to.m_InputCount && made < 2; ++i)
            {
                const u32 inSocket = to.m_FirstSocket + to.m_OutputCount + i;
                const u32 pickRow = (r + rng.Next() % 3 + ROWS - 1) % ROWS;
                const ui::NodeRow& from = d.m_Nodes[grid[pickRow * COLUMNS + (c - 1)]];
                for (u32 o = 0; o < from.m_OutputCount; ++o)
                {
                    const u32 outSocket = from.m_FirstSocket + o;
                    if (ui::AreSocketsCompatible(d.m_Sockets[outSocket].m_Type, d.m_Sockets[inSocket].m_Type))
                    {
                        d.m_Links.push_back({ outSocket, inSocket });
                        ++made;
                        break;
                    }
                }
            }
        }
    }
    // Reroutes sit on a few links: remove the link and route it through a dot.
    for (u32 k = 0; k < REROUTES && d.m_Links.size() > 8; ++k)
    {
        const u32 linkIndex = rng.Next() % static_cast<u32>(d.m_Links.size());
        const ui::LinkRow link = d.m_Links[linkIndex];
        const u32 fromNode = OwnerNode(d, link.m_FromSocket);
        const ui::Vec2 at = d.m_Nodes[fromNode].m_Position + ui::Vec2{ COLUMN_SPACING * 0.5f + 60.0f, 30.0f };
        const u32 reroute = doc->AddReroute(at, d.m_Sockets[link.m_FromSocket].m_Type);
        const u32 rin = d.m_Nodes[reroute].m_FirstSocket + 1;
        const u32 rout = d.m_Nodes[reroute].m_FirstSocket;
        d.m_Links[linkIndex].m_ToSocket = rin;
        d.m_Links.push_back({ rout, link.m_ToSocket });
    }
    d.m_Nodes[grid[3 * COLUMNS + 6]].m_Flags |= ui::NODE_ACTIVE;
    // Six frames over blocks of cells; levels 0..2 cycle through the three hues.
    static const char* const FRAME_TITLES[] = { "Albedo", "Normals", "Roughness", "Detail", "Mask", "Emission" };
    for (u32 f = 0; f < 6; ++f)
    {
        const u32 c0 = 1 + (f % 3) * 6;
        const u32 r0 = (f / 3) * 5;
        const ui::Vec2 pos = { static_cast<f32>(c0) * COLUMN_SPACING - 30.0f,
                               static_cast<f32>(r0) * ROW_SPACING - 60.0f };
        doc->AddFrame
        (
            FRAME_TITLES[f],
            pos,
            { COLUMN_SPACING * 2.0f + 250.0f, ROW_SPACING * 2.0f + 40.0f },
            static_cast<u8>(f % 3)
        );
    }
    doc->Reset();
    return doc;
}

std::unique_ptr<MockDocument> BuildShowcase()
{
    auto doc = std::make_unique<MockDocument>("Showcase: card states");
    constexpr f32 DX = 310.0f;
    constexpr f32 DY = 380.0f;
    Put(*doc, "Principled BSDF", 0 * DX, 0, ui::NODE_ACTIVE);
    Put(*doc, "Noise Texture", 1 * DX, 0, ui::NODE_ERROR);
    Put(*doc, "Mix Color", 2 * DX, 0, ui::NODE_BYPASSED);
    Put(*doc, "Math", 3 * DX, 0, ui::NODE_COLLAPSED);
    Put(*doc, "Voronoi Texture", 4 * DX, 0, ui::NODE_COMPILING);
    Put(*doc, "Boolean Math", 0 * DX, DY);
    Put(*doc, "Integer", 1 * DX, DY);
    Put(*doc, "Sampler", 2 * DX, DY);
    Put(*doc, "Threshold", 3 * DX, DY, ui::NODE_SEARCH_MATCH);
    Put(*doc, "Mapping", 4 * DX, DY);
    const u32 a = Put(*doc, "Texture Coordinate", 0 * DX, 2 * DY);
    const u32 b = Put(*doc, "Image Texture", 1 * DX, 2 * DY);
    const u32 c = Put(*doc, "Checker Texture", 2 * DX, 2 * DY);
    const u32 d = Put(*doc, "Diffuse BSDF", 3 * DX, 2 * DY);
    const u32 e = Put(*doc, "Material Output", 4 * DX, 2 * DY);
    Link(*doc, a, "UV", b, "Vector");
    Link(*doc, a, "Object", c, "Vector");
    Link(*doc, c, "Color", d, "Color");
    Link(*doc, d, "BSDF", e, "Surface");
    doc->AddFrame("Card states", { -30.0f, -70.0f }, { DX * 5.0f - 20.0f, DY - 20.0f }, 0);
    doc->Reset();
    return doc;
}
}  // namespace

namespace editor
{
const char* const* SceneNames(u32& count)
{
    static const char* const WITH_MATERIAL[] = { "pbr", "pbr_error", "material", "stress", "showcase", "empty" };
    if (MaterialSceneAvailable())
    {
        count = static_cast<u32>(sizeof(WITH_MATERIAL) / sizeof(WITH_MATERIAL[0]));
        return WITH_MATERIAL;
    }
    count = static_cast<u32>(sizeof(SCENE_NAMES) / sizeof(SCENE_NAMES[0]));
    return SCENE_NAMES;
}

std::unique_ptr<IDocument> MakeSceneWithBackend(const char* name, bool useGraph)
{
    if (std::strncmp(name, "pbr", 3) == 0)
    {
        return MakeMaterialScene(name);
    }
    std::unique_ptr<MockDocument> mock;
    if (std::strcmp(name, "material") == 0)
    {
        mock = BuildMaterial();
    }
    else if (std::strcmp(name, "stress") == 0)
    {
        mock = BuildStress();
    }
    else if (std::strcmp(name, "showcase") == 0)
    {
        mock = BuildShowcase();
    }
    else if (std::strcmp(name, "empty") == 0)
    {
        mock = std::make_unique<MockDocument>("Empty");
    }
    else
    {
        return nullptr;
    }
    if (!useGraph)
    {
        return mock;
    }
    return std::make_unique<GraphDocument>(mock->Name(), mock->Data());
}

std::unique_ptr<IDocument> MakeScene(const char* name)
{
    return MakeSceneWithBackend(name, true);
}
}  // namespace editor
