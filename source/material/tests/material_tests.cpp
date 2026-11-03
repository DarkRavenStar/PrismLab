// source/material/tests/material_tests.cpp
// Material compiler tests: catalogue from the .meta records, lowering, optimiser, interpreter against hand-computed
// values, malformed graphs, golden IR / HLSL dumps (tests/golden; set MATERIAL_UPDATE_GOLDEN=1 to rewrite them and
// review the diff), and DXC compiles through the shader service (skipped with a message when DXC is not found).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>

#include <material/catalogue.h>
#include <material/compiler.h>
#include <material/hlsl.h>
#include <material/shader_service.h>
#include <reflect/Registry.h>
#include <test/TestFramework.h>

namespace fs = std::filesystem;
using namespace material;

namespace
{
constexpr f32 EPSILON = 1e-6f;

const Catalogue& Cat()
{
    static Catalogue catalogue = []
    {
        reflect::Registry registry = reflect::MakeRegistry();
        RegisterNodeRecords(registry);
        Catalogue c;
        std::string errors;
        if (!BuildCatalogue(registry, c, &errors))
        {
            std::printf("catalogue errors:\n%s", errors.c_str());
        }
        return c;
    }();
    return catalogue;
}

struct Fixture
{
    graph::Graph m_Graph = graph::CreateGraph({ .m_TypeRules = MakeTypeRules() });
    SocketDefaults m_Defaults;
    bool m_Ok = true;

    ~Fixture()
    {
        graph::DestroyGraph(m_Graph);
    }

    graph::NodeHandle Node(const char* kind)
    {
        graph::NodeHandle n;
        m_Ok &= AddMaterialNode(m_Graph, Cat(), FindKind(Cat(), kind), &n) == graph::Error::NONE;
        return n;
    }
    void Link(graph::NodeHandle from, u32 out, graph::NodeHandle to, u32 in)
    {
        m_Ok &= graph::AddLink
                (
                    m_Graph,
                    graph::FindSocket(m_Graph, from, graph::Direction::OUTPUT, out),
                    graph::FindSocket(m_Graph, to, graph::Direction::INPUT, in),
                    nullptr
                ) == graph::Error::NONE;
    }
    void Set(graph::NodeHandle node, u32 in, f32 x, f32 y = 0.0f, f32 z = 0.0f)
    {
        SetDefault(m_Defaults, graph::FindSocket(m_Graph, node, graph::Direction::INPUT, in), { x, y, z, 0.0f });
    }
};

bool Near(f32 a, f32 b)
{
    return std::fabs(a - b) <= EPSILON;
}

// The full fixture: every node kind; expected values computed by hand in the comments.
//   uv (0.3, 0.6), normal (0, 0, 1), view (0, 0.6, 0.8)
void BuildFull(Fixture& f)
{
    const graph::NodeHandle uv = f.Node("TextureCoordinate");
    const graph::NodeHandle tex = f.Node("CheckerTexture");    // floor(1.2) + floor(2.4) = 3, odd -> 0.8 grey
    f.Link(uv, 0, tex, 0);
    f.Set(tex, 1, 4.0f);
    const graph::NodeHandle fresnel = f.Node("Fresnel");       // f0 0.04, cos 0.8: 0.04 + 0.96 * 0.2^5 = 0.0403072
    const graph::NodeHandle red = f.Node("Rgb");
    f.Set(red, 0, 1.0f, 0.0f, 0.0f);
    const graph::NodeHandle mix = f.Node("MixColor");          // lerp(0.8 grey, red, F)
    f.Link(fresnel, 0, mix, 0);
    f.Link(tex, 0, mix, 1);
    f.Link(red, 0, mix, 2);
    const graph::NodeHandle divide = f.Node("Divide");         // 1 / 0 -> 0
    f.Set(divide, 1, 0.0f);
    const graph::NodeHandle power = f.Node("Power");           // 0.5^2 = 0.25
    f.Set(power, 0, 0.5f);
    f.Set(power, 1, 2.0f);
    const graph::NodeHandle add = f.Node("Add");               // 0.25 + 1 = 1.25
    f.Link(power, 0, add, 0);
    f.Set(add, 1, 1.0f);
    const graph::NodeHandle clamp = f.Node("Clamp");           // 1.0
    f.Link(add, 0, clamp, 0);
    const graph::NodeHandle combine = f.Node("CombineXyz");    // (3, 0, 4)
    f.Set(combine, 0, 3.0f);
    f.Set(combine, 2, 4.0f);
    const graph::NodeHandle normalize = f.Node("Normalize");   // (0.6, 0, 0.8)
    f.Link(combine, 0, normalize, 0);
    const graph::NodeHandle separate = f.Node("SeparateXyz");
    f.Link(normalize, 0, separate, 0);
    const graph::NodeHandle n = f.Node("GeometryNormal");
    const graph::NodeHandle v = f.Node("ViewDirection");
    const graph::NodeHandle dot = f.Node("DotProduct");        // 0.8
    f.Link(n, 0, dot, 0);
    f.Link(v, 0, dot, 1);
    const graph::NodeHandle emission = f.Node("CombineXyz");   // (0.6, 0.8, 0)
    f.Link(separate, 0, emission, 0);
    f.Link(dot, 0, emission, 1);
    const graph::NodeHandle surface = f.Node("OpenPbrSurface");
    f.Link(mix, 0, surface, 0);
    f.Link(divide, 0, surface, 1);
    f.Link(clamp, 0, surface, 2);
    f.Link(emission, 0, surface, 4);
    const graph::NodeHandle output = f.Node("MaterialOutput");
    f.Link(surface, 0, output, 0);
    // Not connected to the output: removed by DCE.
    const graph::NodeHandle unused = f.Node("Multiply");
    f.Link(power, 0, unused, 0);
}

ShadingInputs FullInputs()
{
    ShadingInputs in;
    in.m_Uv = { 0.3f, 0.6f, 0.0f, 0.0f };
    in.m_Normal = { 0.0f, 0.0f, 1.0f, 0.0f };
    in.m_View = { 0.0f, 0.6f, 0.8f, 0.0f };
    return in;
}

void CheckFullSurface(const MaterialSurface& s)
{
    const f32 fresnel = 0.04f + 0.96f * std::pow(0.2f, 5.0f);
    TEST_CHECK(Near(s.m_BaseColor.m_X, 0.8f + 0.2f * fresnel));
    TEST_CHECK(Near(s.m_BaseColor.m_Y, 0.8f - 0.8f * fresnel));
    TEST_CHECK(Near(s.m_BaseColor.m_Z, 0.8f - 0.8f * fresnel));
    TEST_CHECK(s.m_BaseMetalness == 0.0f);
    TEST_CHECK(Near(s.m_SpecularRoughness, 1.0f));
    TEST_CHECK(Near(s.m_SpecularIor, 1.5f));
    TEST_CHECK(Near(s.m_EmissionColor.m_X, 0.6f) && Near(s.m_EmissionColor.m_Y, 0.8f) && s.m_EmissionColor.m_Z == 0.0f);
    TEST_CHECK(s.m_GeometryNormal.m_Z == 1.0f);
    TEST_CHECK(s.m_GeometryOpacity == 1.0f);
}

std::string ReadFileContents(const fs::path& p)
{
    std::string text;
    std::FILE* f = std::fopen(p.string().c_str(), "rb");
    if (!f)
    {
        return text;
    }
    char buffer[4096];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0)
    {
        text.append(buffer, got);
    }
    std::fclose(f);
    return text;
}

// Compares with tests/golden/<name>; writes it when missing or when MATERIAL_UPDATE_GOLDEN is set.
bool MatchesGolden(const char* name, const std::string& text)
{
    const fs::path path = fs::path(MATERIAL_TEST_DIR) / "golden" / name;
    if (std::getenv("MATERIAL_UPDATE_GOLDEN") || !fs::exists(path))
    {
        fs::create_directories(path.parent_path());
        std::FILE* f = std::fopen(path.string().c_str(), "wb");
        if (f)
        {
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
        }
        std::printf("golden written: %s\n", path.string().c_str());
        return true;
    }
    const std::string want = ReadFileContents(path);
    if (want != text)
    {
        std::printf("golden differs: %s (MATERIAL_UPDATE_GOLDEN=1 rewrites it)\n", path.string().c_str());
    }
    return want == text;
}

bool HasCode(const std::vector<Diagnostic>& diags, DiagCode code)
{
    for (const Diagnostic& d : diags)
    {
        if (d.m_Code == code)
        {
            return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE(CatalogueFromMetaRecords)
{
    TEST_REQUIRE(Cat().Count() >= 15);
    const u32 surface = FindKind(Cat(), "OpenPbrSurface");
    TEST_REQUIRE(surface != NO_KIND);
    TEST_CHECK(Cat().m_InputCount[surface] == SURFACE_FIELD_COUNT);
    TEST_CHECK(Cat().m_Sockets.m_Name[Cat().m_InputBegin[surface]] == "base_color");
    const u32 separate = FindKind(Cat(), "SeparateXyz");
    TEST_REQUIRE(separate != NO_KIND);
    TEST_CHECK(Cat().m_Sockets.m_Op[Cat().m_OutputBegin[separate] + 2] == Op::EXTRACT);
    TEST_CHECK(Cat().m_Sockets.m_Imm[Cat().m_OutputBegin[separate] + 2] == 2);
    const u32 fresnel = FindKind(Cat(), "Fresnel");
    TEST_CHECK(Cat().m_Sockets.m_DefaultKind[Cat().m_InputBegin[fresnel] + 1] == DefaultKind::ATTRIBUTE);
}

TEST_CASE(CatalogueRejectsBadRecords)
{
    static const reflect::MetaValue badInputs[] = { { reflect::ValueKind::WORD, "a", "quaternion", "", nullptr, 0 } };
    static const reflect::MetaValue badEntries[] = { { reflect::ValueKind::LIST, "inputs", "", "", badInputs, 1 },
                                                     { reflect::ValueKind::WORD, "op", "add", "", nullptr, 0 } };
    static const reflect::MetaValue noOp[] = { { reflect::ValueKind::WORD, "op", "teleport", "", nullptr, 0 } };
    static const reflect::Record records[] = { { "node", "BadType", badEntries, 2, "test.meta", 1 },
                                               { "node", "BadOp", noOp, 1, "test.meta", 2 } };
    reflect::Registry registry = reflect::MakeRegistry();
    reflect::AddRecords(registry, records, 2);
    Catalogue c;
    std::string errors;
    TEST_CHECK(!BuildCatalogue(registry, c, &errors));
    TEST_CHECK(errors.find("unknown type 'quaternion'") != std::string::npos);
    TEST_CHECK(errors.find("unknown or missing op 'teleport'") != std::string::npos);
}

TEST_CASE(InterpreterMatchesHandComputedValues)
{
    Fixture f;
    BuildFull(f);
    TEST_REQUIRE(f.m_Ok);
    for (bool bake : { false, true })
    {
        for (bool optimize : { false, true })
        {
            Ir ir;
            std::vector<Diagnostic> diags;
            TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = bake }, ir, diags));
            if (optimize)
            {
                Optimize(ir);
                std::string error;
                TEST_CHECK_MESSAGE(ValidateIr(ir, &error), error.c_str());
            }
            std::vector<Vec4> values;
            MaterialSurface s;
            Interpret(ir, FullInputs(), {}, values, &s);
            CheckFullSurface(s);
        }
    }
}

TEST_CASE(OptimizerFoldsMergesAndRemoves)
{
    Fixture f;
    BuildFull(f);
    Ir ir;
    std::vector<Diagnostic> diags;
    TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = true }, ir, diags));
    const u32 before = ir.Count();
    const OptimizeStats stats = Optimize(ir);
    TEST_CHECK(stats.m_Folded > 0);    // power, add, clamp, divide, combine, normalize ... are constant
    TEST_CHECK(stats.m_Merged > 0);    // repeated attributes and equal constants
    TEST_CHECK(stats.m_Removed > 0);   // the unused Multiply
    TEST_CHECK(ir.Count() < before);
    TEST_CHECK(MatchesGolden("full_baked.opt.ir", DumpIr(ir)));

    // Editor mode: defaults stay parameters, so their arithmetic is not folded; unused parameter slots go.
    Ir live;
    TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, {}, live, diags));
    TEST_CHECK(MatchesGolden("full_params.ir", DumpIr(live)));
    const OptimizeStats liveStats = Optimize(live);
    TEST_CHECK(liveStats.m_ParamsRemoved > 0); // the unused Multiply's second input
    TEST_CHECK(MatchesGolden("full_params.opt.ir", DumpIr(live)));
    TEST_CHECK(MatchesGolden("full_params.hlsl", EmitHlsl(live)));
}

TEST_CASE(ParameterEditNeedsNoRecompile)
{
    Fixture f;
    BuildFull(f);
    Ir ir;
    std::vector<Diagnostic> diags;
    TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags));
    Optimize(ir);
    // Find the slot that edits the Rgb node's colour and change it to green.
    std::vector<Vec4> params = ir.m_Params;
    const graph::NodeHandle red{ 3, 1 }; // fourth node added in BuildFull (slot 3)
    bool found = false;
    for (u32 p = 0; p < params.size(); ++p)
    {
        if (ir.m_ParamSource[p].m_Node.m_Index == red.m_Index)
        {
            params[p] = { 0.0f, 1.0f, 0.0f, 0.0f };
            found = true;
        }
    }
    TEST_REQUIRE(found);
    std::vector<Vec4> values;
    MaterialSurface s;
    Interpret(ir, FullInputs(), params, values, &s);
    const f32 fresnel = 0.04f + 0.96f * std::pow(0.2f, 5.0f);
    TEST_CHECK(Near(s.m_BaseColor.m_X, 0.8f - 0.8f * fresnel));
    TEST_CHECK(Near(s.m_BaseColor.m_Y, 0.8f + 0.2f * fresnel));
}

TEST_CASE(SourceMappingPointsAtNodes)
{
    Fixture f;
    BuildFull(f);
    Ir ir;
    std::vector<Diagnostic> diags;
    TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags));
    for (u32 i = 0; i < ir.Count(); ++i)
    {
        TEST_CHECK(graph::IsValid(f.m_Graph, ir.m_Source[i].m_Node));
    }
}

TEST_CASE(MalformedGraphs)
{
    {
        Fixture f; // no output
        f.Node("Value");
        Ir ir;
        std::vector<Diagnostic> diags;
        TEST_CHECK(!Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags) && HasCode(diags, DiagCode::NO_OUTPUT));
    }
    {
        Fixture f; // two outputs, unlinked surface input
        const graph::NodeHandle surface = f.Node("OpenPbrSurface");
        const graph::NodeHandle a = f.Node("MaterialOutput");
        f.Link(surface, 0, a, 0);
        f.Node("MaterialOutput");
        Ir ir;
        std::vector<Diagnostic> diags;
        TEST_CHECK(!Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags));
        TEST_CHECK(HasCode(diags, DiagCode::UNLINKED_REQUIRED));
    }
    {
        Fixture f; // unknown kind and wrong sockets
        graph::NodeHandle n;
        graph::AddNode(f.m_Graph, { .m_Kind = 9999 }, &n);
        const graph::SocketTypeId one[] = { 0 };
        graph::AddNode(f.m_Graph, { .m_Kind = FindKind(Cat(), "Add"), .m_InputTypes = one, .m_OutputTypes = one }, &n);
        Ir ir;
        std::vector<Diagnostic> diags;
        TEST_CHECK(!Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags));
        TEST_CHECK(HasCode(diags, DiagCode::UNKNOWN_KIND) && HasCode(diags, DiagCode::SOCKET_MISMATCH));
        TEST_CHECK(diags[0].m_Message.size() > 10);
    }
    {
        Fixture f; // a vec3 into a float input (loader path without type checks)
        const graph::NodeHandle n = f.Node("GeometryNormal");
        const graph::NodeHandle add = f.Node("Add");
        graph::AddLinkUnchecked
        (
            f.m_Graph,
            graph::FindSocket(f.m_Graph, n, graph::Direction::OUTPUT, 0),
            graph::FindSocket(f.m_Graph, add, graph::Direction::INPUT, 0),
            nullptr
        );
        Ir ir;
        std::vector<Diagnostic> diags;
        TEST_CHECK(!Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags) && HasCode(diags, DiagCode::TYPE_MISMATCH));
        TEST_CHECK(diags[0].m_Node == add && diags[0].m_Slot == 0);
    }
    {
        Fixture f; // cycle
        const graph::NodeHandle a = f.Node("Add");
        const graph::NodeHandle b = f.Node("Add");
        f.Link(a, 0, b, 0);
        graph::AddLinkUnchecked
        (
            f.m_Graph,
            graph::FindSocket(f.m_Graph, b, graph::Direction::OUTPUT, 0),
            graph::FindSocket(f.m_Graph, a, graph::Direction::INPUT, 0),
            nullptr
        );
        Ir ir;
        std::vector<Diagnostic> diags;
        TEST_CHECK(!Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags) && HasCode(diags, DiagCode::CYCLE));
    }
}

namespace
{
// A 2 x 2 RGBA8 test texture: red, green / blue, yellow (top row first).
const u8 TEXELS[2 * 2 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 128 };

// uv -> ImageTexture (scale 2, slot 2) -> base colour; returns the output node of the texture for diagnostics.
graph::NodeHandle BuildTextured(Fixture& f)
{
    const graph::NodeHandle uv = f.Node("TextureCoordinate");
    const graph::NodeHandle tex = f.Node("ImageTexture");
    f.Link(uv, 0, tex, 0);
    f.Set(tex, 1, 2.0f);
    f.Set(tex, 2, 2.0f);
    const graph::NodeHandle surface = f.Node("OpenPbrSurface");
    f.Link(tex, 0, surface, 0);
    const graph::NodeHandle output = f.Node("MaterialOutput");
    f.Link(surface, 0, output, 0);
    return tex;
}
} // namespace

TEST_CASE(TextureOpSamplesItsSlot)
{
    // Sampler by hand: texel centres at 0.25 / 0.75; (0.5, 0.25) lies halfway between red and green on the top row;
    // (0.5, 0.5) is the average of all four; (1.25, -0.75) wraps to (0.25, 0.25) = red; empty texture = white.
    const Texture t{ TEXELS, 2, 2 };
    const Vec4 top = SampleTexture(t, 0.5f, 0.25f);
    TEST_CHECK(Near(top.m_X, 0.5f) && Near(top.m_Y, 0.5f) && top.m_Z == 0.0f && Near(top.m_W, 1.0f));
    const Vec4 mid = SampleTexture(t, 0.5f, 0.5f);
    TEST_CHECK(Near(mid.m_X, 0.5f) && Near(mid.m_Y, 0.5f) && Near(mid.m_Z, 0.25f));
    TEST_CHECK(Near(mid.m_W, (3.0f + 128.0f / 255.0f) / 4.0f));
    const Vec4 wrapped = SampleTexture(t, 1.25f, -0.75f);
    TEST_CHECK(Near(wrapped.m_X, 1.0f) && wrapped.m_Y == 0.0f && wrapped.m_Z == 0.0f);
    const Vec4 white = SampleTexture(Texture{}, 0.3f, 0.7f);
    TEST_CHECK(white.m_X == 1.0f && white.m_Y == 1.0f && white.m_Z == 1.0f && white.m_W == 1.0f);

    for (bool bake : { false, true })
    {
        Fixture f;
        BuildTextured(f);
        TEST_REQUIRE(f.m_Ok);
        Ir ir;
        std::vector<Diagnostic> diags;
        TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = bake }, ir, diags));
        Optimize(ir);
        std::string error;
        TEST_CHECK_MESSAGE(ValidateIr(ir, &error), error.c_str());
        u32 textures = 0;
        for (u32 i = 0; i < ir.Count(); ++i)
        {
            if (ir.m_Op[i] == Op::TEXTURE)
            {
                ++textures;
                TEST_CHECK(ir.m_Imm[i] == 2 && ir.m_Type[i] == ValueType::F3);
            }
        }
        TEST_CHECK(textures == 1);  // not folded, even with constant uv inputs
        if (bake)
        {
            TEST_CHECK(MatchesGolden("texture_baked.opt.ir", DumpIr(ir)));
            TEST_CHECK
            (
                MatchesGolden("texture_baked.hlsl", EmitHlsl(ir, { .m_SwatchEntry = false, .m_DeclareTextures = true }))
            );
        }

        // uv (0.25, 0.125) * scale 2 = (0.5, 0.25): halfway between red and green. The texture sits in slot 2 only.
        Texture slots[TEXTURE_SLOTS] = {};
        slots[2] = t;
        ShadingInputs in;
        in.m_Uv = { 0.25f, 0.125f, 0.0f, 0.0f };
        in.m_Normal = { 0.0f, 0.0f, 1.0f, 0.0f };
        in.m_Textures = slots;
        std::vector<Vec4> values;
        MaterialSurface s;
        Interpret(ir, in, {}, values, &s);
        TEST_CHECK(Near(s.m_BaseColor.m_X, 0.5f) && Near(s.m_BaseColor.m_Y, 0.5f) && s.m_BaseColor.m_Z == 0.0f);
        TEST_CHECK(s.m_BaseColor.m_W == 0.0f);  // colour = F3: alpha masked off

        in.m_Textures = nullptr;  // nothing bound: white, like the renderer's empty slots
        Interpret(ir, in, {}, values, &s);
        TEST_CHECK(s.m_BaseColor.m_X == 1.0f && s.m_BaseColor.m_Y == 1.0f && s.m_BaseColor.m_Z == 1.0f);
    }

    // HLSL: the call names the slot; declarations only on request, guarded for a host that declares them too.
    Fixture f;
    BuildTextured(f);
    Ir ir;
    std::vector<Diagnostic> diags;
    TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags));
    Optimize(ir);
    const std::string plain = EmitHlsl(ir);
    TEST_CHECK(plain.find("prism_texture(2, ") != std::string::npos);
    TEST_CHECK(plain.find("register(t0, space2)") == std::string::npos);
    const std::string declared = EmitHlsl(ir, { .m_DeclareTextures = true });
    TEST_CHECK(declared.find("Texture2D g_Texture2 : register(t2, space2)") != std::string::npos);
    TEST_CHECK(declared.find("SamplerState g_Sampler2 : register(s2, space2)") != std::string::npos);
    TEST_CHECK(declared.find("#ifndef PRISM_TEXTURE_SLOTS_DECLARED") != std::string::npos);
}

TEST_CASE(TextureSlotMustBeTyped)
{
    Fixture f;  // a link into the slot input: NOT_CONSTANT on that node and slot
    const graph::NodeHandle tex = BuildTextured(f);
    const graph::NodeHandle value = f.Node("Value");
    f.Link(value, 0, tex, 2);
    TEST_REQUIRE(f.m_Ok);
    Ir ir;
    std::vector<Diagnostic> diags;
    TEST_CHECK(!Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags) && HasCode(diags, DiagCode::NOT_CONSTANT));
    TEST_CHECK(!diags.empty() && diags[0].m_Node == tex && diags[0].m_Slot == 2);

    Fixture g;  // slot 9 clamps to the last slot; the slot never becomes a parameter
    const graph::NodeHandle t2 = BuildTextured(g);
    g.Set(t2, 2, 9.0f);
    Ir ir2;
    std::vector<Diagnostic> diags2;
    TEST_REQUIRE(Lower(g.m_Graph, Cat(), g.m_Defaults, {}, ir2, diags2));
    for (u32 i = 0; i < ir2.Count(); ++i)
    {
        TEST_CHECK(ir2.m_Op[i] != Op::TEXTURE || ir2.m_Imm[i] == TEXTURE_SLOTS - 1);
    }
    for (const SourceRef& p : ir2.m_ParamSource)
    {
        TEST_CHECK(!(p.m_Node == t2 && p.m_Slot == 2));
    }
}

TEST_CASE(DxcCompilesDxilAndSpirvWithCache)
{
    const std::string dxc = FindDxc();
    if (dxc.empty())
    {
        std::printf("  skipped: DXC not found (PRISMLAB_DXC, VULKAN_SDK, PATH)\n");
        return;
    }
    Fixture f;
    BuildFull(f);
    Ir ir;
    std::vector<Diagnostic> diags;
    TEST_REQUIRE(Lower(f.m_Graph, Cat(), f.m_Defaults, {}, ir, diags));
    Optimize(ir);
    const std::string hlsl = EmitHlsl(ir);
    // A folder per run: a fixed name made parallel runs (CTest jobs, several check.py trees) delete each other's cache.
    std::random_device entropy;
    const fs::path cache = fs::temp_directory_path() / ("prismlab_material_tests_cache_" + std::to_string(entropy()));
    std::error_code ec;
    fs::remove_all(cache, ec);
    ShaderService* service = ShaderServiceCreate({ .m_CacheDir = cache.string() });
    for (ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
    {
        Submit(*service, { .m_Key = 1, .m_Hlsl = hlsl, .m_Target = target });
    }
    WaitIdle(*service);
    for (ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
    {
        ShaderResult r;
        TEST_REQUIRE(Query(*service, 1, target, &r));
        TEST_CHECK_MESSAGE(r.m_State == ShaderState::READY, r.m_Error.c_str());
        TEST_CHECK(r.m_Blob.size() > 100);
        if (target == ShaderTarget::SPIRV && r.m_Blob.size() >= 4)
        {
            TEST_CHECK
            (
                r.m_Blob[0] == 0x03 && r.m_Blob[1] == 0x02 && r.m_Blob[2] == 0x23 && r.m_Blob[3] == 0x07
            );  // SPIR-V magic
        }
    }
    // Same text again (another key): served from the cache, no DXC run.
    Submit(*service, { .m_Key = 2, .m_Hlsl = hlsl, .m_Target = ShaderTarget::SPIRV });
    ShaderResult again;
    Query(*service, 2, ShaderTarget::SPIRV, &again);
    TEST_CHECK(again.m_State == ShaderState::READY && again.m_FromCache);

    // Broken HLSL: FAILED with DXC's message, the last good blob stays.
    Submit(*service, { .m_Key = 1, .m_Hlsl = hlsl + "\n#error broken on purpose\n", .m_Target = ShaderTarget::SPIRV });
    WaitIdle(*service);
    ShaderResult failed;
    Query(*service, 1, ShaderTarget::SPIRV, &failed);
    TEST_CHECK(failed.m_State == ShaderState::FAILED);
    TEST_CHECK(failed.m_Error.find("broken on purpose") != std::string::npos);
    TEST_CHECK(!failed.m_Blob.empty());

    // Supersede: a burst of edits on one key; only the last result is kept, earlier ones are cancelled or dropped.
    for (int i = 0; i < 6; ++i)
    {
        Submit
        (
            *service,
            { .m_Key = 3, .m_Hlsl = hlsl + "\n// edit " + std::to_string(i) + "\n", .m_Target = ShaderTarget::DXIL }
        );
    }
    WaitIdle(*service);
    ShaderResult last;
    Query(*service, 3, ShaderTarget::DXIL, &last);
    TEST_CHECK(last.m_State == ShaderState::READY);
    TEST_CHECK
    (
        last.m_Hash ==
        ShaderHash(*service, { .m_Key = 3, .m_Hlsl = hlsl + "\n// edit 5\n", .m_Target = ShaderTarget::DXIL })
    );
    const ShaderServiceStats stats = Stats(*service);
    TEST_CHECK(stats.m_Cancelled >= 1);

    // A textured material with its own texture declarations (set 2) compiles to both targets.
    {
        Fixture t;
        BuildTextured(t);
        Ir tir;
        std::vector<Diagnostic> tdiags;
        TEST_REQUIRE(Lower(t.m_Graph, Cat(), t.m_Defaults, {}, tir, tdiags));
        Optimize(tir);
        const std::string textured = EmitHlsl(tir, { .m_DeclareTextures = true });
        for (ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
        {
            Submit(*service, { .m_Key = 4, .m_Hlsl = textured, .m_Target = target });
        }
        WaitIdle(*service);
        for (ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
        {
            ShaderResult r;
            TEST_REQUIRE(Query(*service, 4, target, &r));
            TEST_CHECK_MESSAGE(r.m_State == ShaderState::READY, r.m_Error.c_str());
        }
    }
    ShaderServiceDestroy(service);

    // A new service finds the blobs on disk.
    service = ShaderServiceCreate({ .m_CacheDir = cache.string() });
    Submit(*service, { .m_Key = 9, .m_Hlsl = hlsl, .m_Target = ShaderTarget::DXIL });
    ShaderResult disk;
    Query(*service, 9, ShaderTarget::DXIL, &disk);
    TEST_CHECK(disk.m_State == ShaderState::READY && disk.m_FromCache);
    ShaderServiceDestroy(service);
    fs::remove_all(cache, ec);
}
