// source/editor/material_document.cpp
// MaterialDocument: material catalogue as node kinds, recompile on every edit, diagnostics and thumbnails.
#include <algorithm>
#include <cmath>
#include <cstring>

#include <editor/material_document.h>
#include <material/hlsl.h>
#include <profile/profile.h>
#include <reflect/reflect.h>
#include <ui/canvas.h>
#include <ui/theme.h>

namespace editor
{
namespace
{
struct Kit
{
    material::Catalogue m_Catalogue;
    std::vector<NodeKind> m_Kinds;
    graph::TypeRules m_Rules;
    bool m_Ok = false;
};

ui::SocketType UiType(material::SocketType type)
{
    switch (type)
    {
        case material::SocketType::FLOAT:
            return ui::SocketType::FLOAT;
        case material::SocketType::VEC2:
        case material::SocketType::VEC3:
            return ui::SocketType::VECTOR;
        case material::SocketType::COLOR:
            return ui::SocketType::COLOR;
        case material::SocketType::SURFACE:
            return ui::SocketType::SHADER;
        case material::SocketType::COUNT:
        default:
            return ui::SocketType::UNKNOWN;
    }
}

ui::Category UiCategory(const std::string& name)
{
    if (name == "Input")
    {
        return ui::Category::INPUT;
    }
    if (name == "Vector")
    {
        return ui::Category::VECTOR;
    }
    if (name == "Color")
    {
        return ui::Category::COLOR;
    }
    if (name == "Texture")
    {
        return ui::Category::TEXTURE;
    }
    if (name == "Shader")
    {
        return ui::Category::SHADER;
    }
    if (name == "Output")
    {
        return ui::Category::OUTPUT;
    }
    return ui::Category::UTILITY;  // Math
}

u32 ByteOf(f32 v)
{
    return static_cast<u32>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

u32 PackRgb(f32 r, f32 g, f32 b)
{
    return (ByteOf(r) << 16) | (ByteOf(g) << 8) | ByteOf(b);
}

SocketDecl MakeDecl(const material::Catalogue& cat, u32 socket, bool input)
{
    const material::SocketTable& t = cat.m_Sockets;
    SocketDecl d;
    d.m_Name = t.m_Name[socket].c_str();
    d.m_Type = UiType(t.m_Type[socket]);
    d.m_TypeId = static_cast<u8>(t.m_Type[socket]);
    d.m_Shape = ui::SocketShape::CIRCLE;
    d.m_HasValue = input && t.m_DefaultKind[socket] == material::DefaultKind::VALUE &&
                   t.m_Type[socket] != material::SocketType::SURFACE;
    d.m_Value = t.m_Default[socket].m_X;
    d.m_Rgb = PackRgb(t.m_Default[socket].m_X, t.m_Default[socket].m_Y, t.m_Default[socket].m_Z);
    return d;
}

Kit BuildKit()
{
    Kit kit;
    reflect::Registry registry = reflect::MakeRegistry();
    if (!material::RegisterNodeRecords(registry))
    {
        return kit;
    }
    std::string errors;
    if (!material::BuildCatalogue(registry, kit.m_Catalogue, &errors))
    {
        return kit;
    }
    const material::Catalogue& cat = kit.m_Catalogue;
    for (u32 k = 0; k < cat.Count(); ++k)
    {
        NodeKind kind;
        kind.m_Name = cat.m_Name[k].c_str();
        kind.m_Category = UiCategory(cat.m_Category[k]);
        kind.m_Description = cat.m_Doc[k].c_str();
        for (u32 i = 0; i < cat.m_OutputCount[k]; ++i)
        {
            SocketDecl d = MakeDecl(cat, cat.m_OutputBegin[k] + i, false);
            if (cat.m_Sockets.m_Op[cat.m_OutputBegin[k] + i] == material::Op::ATTR)
            {
                d.m_Shape = ui::SocketShape::DIAMOND;  // varies per pixel
            }
            kind.m_Outputs.push_back(d);
        }
        for (u32 i = 0; i < cat.m_InputCount[k]; ++i)
        {
            kind.m_Inputs.push_back(MakeDecl(cat, cat.m_InputBegin[k] + i, true));
        }
        const bool surface = !kind.m_Outputs.empty() && kind.m_Outputs[0].m_Type == ui::SocketType::SHADER;
        kind.m_Flags = surface ? (ui::NODE_PREVIEW | ui::NODE_SPHERE)
                               : (kind.m_Category == ui::Category::OUTPUT ? 0u : ui::NODE_PREVIEW);
        kind.m_PreviewRgb = 0x707078;
        kit.m_Kinds.push_back(std::move(kind));
    }
    kit.m_Rules = material::MakeTypeRules();
    kit.m_Ok = cat.Count() > 0;
    return kit;
}

const Kit& GetKit()
{
    static const Kit kit = BuildKit();  // lives for the process: documents point into it
    return kit;
}

u64 Mix64(u64 h, u64 v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0x100000001b3ull;
}

u64 BitsOf(const material::Vec4& v)
{
    u32 a[4];
    std::memcpy(&a[0], &v.m_X, 4);
    std::memcpy(&a[1], &v.m_Y, 4);
    std::memcpy(&a[2], &v.m_Z, 4);
    std::memcpy(&a[3], &v.m_W, 4);
    return (static_cast<u64>(a[0]) << 32 | a[1]) ^ (static_cast<u64>(a[2]) << 17 | a[3]);
}

// Encodes linear 0..1 to a display byte triple (gamma 2.2), packed in ImGui's colour layout.
u32 Display(f32 r, f32 g, f32 b)
{
    auto enc = [](f32 c)
    {
        return ByteOf(std::pow(std::clamp(c, 0.0f, 1.0f), 1.0f / 2.2f));
    };
    return ui::Rgba((enc(r) << 16) | (enc(g) << 8) | enc(b));
}
}  // namespace

bool MaterialSceneAvailable()
{
    return GetKit().m_Ok;
}

MaterialDocument::MaterialDocument(const char* name, const std::vector<NodeKind>* kinds, const graph::TypeRules* rules)
    : GraphDocument(name, kinds, rules)
{
}

u32 MaterialDocument::Put(const char* kindName, ui::Vec2 pos)
{
    const material::Catalogue& cat = GetKit().m_Catalogue;
    return AddNode(material::FindKind(cat, kindName), pos);
}

u32 MaterialDocument::FindInput(u32 node, const char* input) const
{
    const ui::GraphView view = View();
    const ui::NodeRow& row = view.m_Nodes[node];
    for (u32 s = 0; s < row.m_InputCount; ++s)
    {
        const u32 socket = row.m_FirstSocket + row.m_OutputCount + s;
        if (std::strcmp(view.m_Sockets[socket].m_Name, input) == 0)
        {
            return socket;
        }
    }
    return ui::NONE;
}

bool MaterialDocument::Link(u32 fromNode, const char* output, u32 toNode, const char* input)
{
    const ui::GraphView view = View();
    const ui::NodeRow& row = view.m_Nodes[fromNode];
    for (u32 s = 0; s < row.m_OutputCount; ++s)
    {
        if (std::strcmp(view.m_Sockets[row.m_FirstSocket + s].m_Name, output) == 0)
        {
            const u32 in = FindInput(toNode, input);
            return in != ui::NONE && Connect(row.m_FirstSocket + s, in);
        }
    }
    return false;
}

void MaterialDocument::SetInput(u32 node, const char* input, f32 value)
{
    const u32 socket = FindInput(node, input);
    if (socket != ui::NONE)
    {
        SetSocketValue(socket, value);
    }
}

void MaterialDocument::SetInputColor(u32 node, const char* input, u32 rgb)
{
    const u32 socket = FindInput(node, input);
    if (socket != ui::NONE)
    {
        SetSocketColor(socket, rgb);
    }
}

void MaterialDocument::ResetHistory()
{
    m_Undo.clear();
    m_Redo.clear();
    graph::ClearHistory(m_Graph);
    Touch();
}

const char* MaterialDocument::NodeMessage(u32 node) const
{
    const graph::NodeHandle handle = NodeAt(node);
    if (handle.generation == 0 || handle.index >= m_Messages.size() || m_Messages[handle.index].empty())
    {
        return nullptr;
    }
    return m_Messages[handle.index].c_str();
}

void MaterialDocument::DecorateViewNode(u32, graph::NodeHandle node, ui::NodeRow& row) const
{
    if (node.index < m_Messages.size() && !m_Messages[node.index].empty())
    {
        row.m_Flags |= ui::NODE_ERROR;
    }
    if (node.index < m_NodeSphere.size() && m_NodeSphere[node.index] != 0)
    {
        row.m_Flags |= ui::NODE_SPHERE;
        const u32 abgr = m_NodeSphere[node.index];
        row.m_PreviewRgb =
            ((abgr & 0xffu) << 16) | (abgr & 0xff00u) | ((abgr >> 16) & 0xffu);  // ImGui layout back to 0xRRGGBB
    }
    else if (node.index < m_NodeThumb.size() && m_NodeThumb[node.index])
    {
        row.m_Flags &= ~ui::NODE_SPHERE;
        row.m_PreviewPixels = m_NodeThumb[node.index]->data();
        row.m_PreviewSize = THUMB_SIZE;
    }
}

void MaterialDocument::BuildThumbnails(const material::Ir& ir)
{
    // Content hash per instruction: the op, its immediate (constants and parameter values by value) and the hashes of its operands.
    std::vector<u64> hash(ir.Count());
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        u64 h = Mix64(Mix64(14695981039346656037ull, static_cast<u64>(ir.m_Op[i])), static_cast<u64>(ir.m_Type[i]));
        if (ir.m_Op[i] == material::Op::CONST)
        {
            h = Mix64(h, BitsOf(ir.m_Consts[ir.m_Imm[i]]));
        }
        else if (ir.m_Op[i] == material::Op::PARAM)
        {
            h = Mix64(h, BitsOf(ir.m_Params[ir.m_Imm[i]]));
        }
        else
        {
            h = Mix64(h, ir.m_Imm[i]);
        }
        for (u32 a = 0; a < ir.m_ArgCount[i]; ++a)
        {
            h = Mix64(h, hash[ir.m_Args[ir.m_ArgBegin[i] + a]]);
        }
        hash[i] = h;
    }
    // The instruction that holds each node's result: its first output (slot 0), else its last instruction.
    const u32 slots = m_Graph.nodes.pool.capacity;
    std::vector<u32> value(slots, material::NO_VALUE);
    std::vector<u8> preferred(slots, 0);
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        const material::SourceRef& src = ir.m_Source[i];
        if (src.m_Node.generation == 0 || src.m_Node.index >= slots || preferred[src.m_Node.index])
        {
            continue;
        }
        value[src.m_Node.index] = i;
        preferred[src.m_Node.index] = (src.m_Output == 1 && src.m_Slot == 0) ? 1 : 0;
    }
    if (m_Cache.size() > 4096)
    {
        m_Cache.clear();
    }
    m_NodeThumb.assign(slots, nullptr);
    m_NodeSphere.assign(slots, 0);
    std::vector<u32> missing;
    for (u32 n = 0; n < slots; ++n)
    {
        if (value[n] == material::NO_VALUE || ir.m_Type[value[n]] == material::ValueType::NONE)
        {
            continue;
        }
        if (ir.m_Type[value[n]] == material::ValueType::SURFACE)
        {
            continue;  // sphere, below
        }
        if (m_Cache.find(hash[value[n]]) == m_Cache.end())
        {
            missing.push_back(n);
            m_Cache.emplace(hash[value[n]], Thumb{});
        }
    }
    m_LastEvaluations = static_cast<u32>(missing.size());
    std::vector<material::Vec4> values;
    material::MaterialSurface surface;
    material::MaterialSurface centre;
    for (u32 sy = 0; sy < THUMB_SIZE; ++sy)
    {
        for (u32 sx = 0; sx < THUMB_SIZE; ++sx)
        {
            material::ShadingInputs in;
            const f32 u = (static_cast<f32>(sx) + 0.5f) / static_cast<f32>(THUMB_SIZE);
            const f32 v = (static_cast<f32>(sy) + 0.5f) / static_cast<f32>(THUMB_SIZE);
            in.m_Uv = { u, v, 0.0f, 0.0f };
            in.m_Normal = { 0.0f, 0.0f, 1.0f, 0.0f };
            in.m_Position = { u, v, 0.0f, 0.0f };
            in.m_View = { 0.0f, 0.0f, 1.0f, 0.0f };
            if (missing.empty() && !(sx == THUMB_SIZE / 2 && sy == THUMB_SIZE / 2))
            {
                continue;  // nothing to evaluate except the surface sample at the centre
            }
            material::Interpret(ir, in, {}, values, &surface);
            if (sx == THUMB_SIZE / 2 && sy == THUMB_SIZE / 2)
            {
                centre = surface;
            }
            for (u32 n : missing)
            {
                const material::Vec4& c = values[value[n]];
                const material::ValueType type = ir.m_Type[value[n]];
                u32 pixel = 0;
                switch (type)
                {
                    case material::ValueType::F1:
                        pixel = Display(c.m_X, c.m_X, c.m_X);
                        break;
                    case material::ValueType::F2:
                        pixel = Display(c.m_X, c.m_Y, 0.0f);
                        break;
                    default:
                        pixel = Display(c.m_X, c.m_Y, c.m_Z);
                        break;
                }
                m_Cache[hash[value[n]]][sy * THUMB_SIZE + sx] = pixel;
            }
        }
    }
    for (u32 n = 0; n < slots; ++n)
    {
        if (value[n] == material::NO_VALUE)
        {
            continue;
        }
        if (ir.m_Type[value[n]] == material::ValueType::SURFACE)
        {
            m_NodeSphere[n] = Display(centre.m_BaseColor.m_X, centre.m_BaseColor.m_Y, centre.m_BaseColor.m_Z);
        }
        else if (ir.m_Type[value[n]] != material::ValueType::NONE)
        {
            m_NodeThumb[n] = &m_Cache[hash[value[n]]];
        }
    }
}

void MaterialDocument::Update()
{
    if (m_CompiledRevision == Revision())
    {
        return;
    }
    m_CompiledRevision = Revision();
    PROFILE_ZONE("material.update");
    const u64 start = profile::NowMicros();
    const material::Catalogue& cat = GetKit().m_Catalogue;

    // Values typed into unlinked inputs, by graph socket slot.
    material::SocketDefaults defaults;
    std::vector<graph::NodeHandle> nodes;
    graph::ListNodes(m_Graph, nodes);
    for (graph::NodeHandle handle : nodes)
    {
        graph::NodeRecord record;
        if (graph::GetNode(m_Graph, handle, &record) != graph::Error::NONE || record.kind >= cat.Count())
        {
            continue;
        }
        for (u32 i = 0; i < cat.m_InputCount[record.kind]; ++i)
        {
            const u32 catSocket = cat.m_InputBegin[record.kind] + i;
            if (cat.m_Sockets.m_DefaultKind[catSocket] != material::DefaultKind::VALUE)
            {
                continue;
            }
            const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, i);
            const ui::SocketRow& row = m_Side.m_Sockets[socket.index];
            material::Vec4 v{ row.m_Value, row.m_Value, row.m_Value, row.m_Value };
            if (cat.m_Sockets.m_Type[catSocket] == material::SocketType::COLOR)
            {
                v = { static_cast<f32>((row.m_Rgb >> 16) & 0xffu) / 255.0f,
                      static_cast<f32>((row.m_Rgb >> 8) & 0xffu) / 255.0f,
                      static_cast<f32>(row.m_Rgb & 0xffu) / 255.0f,
                      1.0f };
            }
            material::SetDefault(defaults, socket, v);
        }
    }

    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    const bool ok = material::Lower(m_Graph, cat, defaults, { .m_BakeDefaults = false }, ir, diagnostics);
    m_Messages.assign(m_Graph.nodes.pool.capacity, std::string());
    for (const material::Diagnostic& d : diagnostics)
    {
        if (d.m_Node.generation != 0 && d.m_Node.index < m_Messages.size())
        {
            std::string& text = m_Messages[d.m_Node.index];
            text += (text.empty() ? "" : "\n") + std::string(material::DiagName(d.m_Code)) + ": " + d.m_Message;
        }
    }
    m_Result.m_ErrorCount = static_cast<u32>(diagnostics.size());
    m_Result.m_Ok = ok;
    if (ok)
    {
        BuildThumbnails(ir);  // on the unoptimised IR: every node still has its own instructions
        material::Optimize(ir);
        material::HlslOptions options;
        std::string hlsl = material::EmitHlsl(ir, options);
        const bool textChanged =
            hlsl != m_Result.m_Hlsl;  // value edits change m_Params only: the renderer keeps its pipeline
        m_Result.m_Params.clear();
        for (const material::Vec4& p : ir.m_Params)
        {
            m_Result.m_Params.insert(m_Result.m_Params.end(), { p.m_X, p.m_Y, p.m_Z, p.m_W });
        }
        m_Result.m_InstructionCount = ir.Count();
        material::ShadingInputs in;
        in.m_Uv = { 0.5f, 0.5f, 0.0f, 0.0f };
        in.m_Normal = { 0.0f, 0.0f, 1.0f, 0.0f };
        in.m_View = { 0.0f, 0.0f, 1.0f, 0.0f };
        std::vector<material::Vec4> values;
        material::MaterialSurface surface;
        material::Interpret(ir, in, {}, values, &surface);
        m_Result.m_BaseColor[0] = surface.m_BaseColor.m_X;
        m_Result.m_BaseColor[1] = surface.m_BaseColor.m_Y;
        m_Result.m_BaseColor[2] = surface.m_BaseColor.m_Z;
        m_Result.m_Metalness = surface.m_BaseMetalness;
        m_Result.m_Roughness = surface.m_SpecularRoughness;
        m_Result.m_Emission[0] = surface.m_EmissionColor.m_X;
        m_Result.m_Emission[1] = surface.m_EmissionColor.m_Y;
        m_Result.m_Emission[2] = surface.m_EmissionColor.m_Z;
        if (textChanged)
        {
            m_Result.m_Hlsl = std::move(hlsl);
            ++m_Result.m_Version;
        }
    }
    m_Result.m_CompileMillis = static_cast<f32>(profile::NowMicros() - start) * 0.001f;
    m_BuiltRevision = 0;  // the canvas rows carry thumbnails and error flags: rebuild them
}

std::unique_ptr<IDocument> MakeMaterialScene(const char* name)
{
    const Kit& kit = GetKit();
    const bool withOutputLink = std::strcmp(name, "pbr") == 0;
    if (!kit.m_Ok || (!withOutputLink && std::strcmp(name, "pbr_error") != 0))
    {
        return nullptr;
    }
    auto doc = std::make_unique<MaterialDocument>
    (
        withOutputLink ? "Material: copper checker" : "Material: unlinked output",
        &kit.m_Kinds,
        &kit.m_Rules
    );
    const u32 uv = doc->Put("TextureCoordinate", { 0.0f, 60.0f });
    const u32 checker = doc->Put("CheckerTexture", { 300.0f, -10.0f });
    const u32 tint = doc->Put("Rgb", { 300.0f, 290.0f });
    const u32 fresnel = doc->Put("Fresnel", { 300.0f, 540.0f });
    const u32 mix = doc->Put("MixColor", { 620.0f, 40.0f });
    const u32 rough = doc->Put("Value", { 620.0f, 330.0f });
    const u32 surface = doc->Put("OpenPbrSurface", { 940.0f, -30.0f });
    const u32 output = doc->Put("MaterialOutput", { 1260.0f, 120.0f });
    doc->SetInputColor(tint, "color", 0xd9733a);
    doc->SetInput(checker, "scale", 6.0f);
    doc->SetInput(rough, "value", 0.35f);
    doc->SetInput(mix, "factor", 0.35f);
    doc->Link(uv, "uv", checker, "uv");
    doc->Link(checker, "color", mix, "a");
    doc->Link(tint, "color", mix, "b");
    doc->Link(fresnel, "factor", surface, "base_metalness");
    doc->Link(mix, "result", surface, "base_color");
    doc->Link(rough, "value", surface, "specular_roughness");
    if (withOutputLink)
    {
        doc->Link(surface, "surface", output, "surface");
    }
    doc->SetActive(output);
    const std::vector<u8> group = { 1, 1, 1, 1, 1, 0, 0, 0 };
    doc->WrapInFrame(group, "Base colour");
    doc->ResetHistory();
    return doc;
}
}  // namespace editor
