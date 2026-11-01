// source/render/tests/material_gpu_test.cpp
// Golden comparison of the material compiler's two evaluators (plan 4.4): the CPU interpreter (material::Interpret) against
// the generated HLSL running on the GPU, per fixture, on both backends. For each fixture the material graph is lowered and
// optimised, compiled by DXC through the shader service, evaluated on a 32 x 32 grid by the dump pass, and every surface field
// of every pixel is compared with the interpreter at the same shading inputs. A value edit (parameter block rewrite, no
// recompile) and a final lit preview are checked as well.
//   prismlab_render_material_test [--backend direct3d12|vulkan] [--out DIR]     exit 0 = pass, 1 = fail, 77 = skipped
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <core/log.h>
#include <material/catalogue.h>
#include <material/compiler.h>
#include <material/hlsl.h>
#include <material/shader_service.h>
#include <reflect/reflect.h>
#include <render/device.h>
#include <render/editor_preview.h>
#include <render/framegraph/framegraph_gpu.h>
#include <render/ibl.h>
#include <render/material_pass.h>
#include <render/model.h>
#include <render/model_viewer.h>
#include <render/preview.h>
#include <render/renderer.h>
#include <render/ui/sdl_texture.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;
constexpr u32 GRID = 32;
// The interpreter and the GPU use the same formulas; the differences left are rounding of pow / normalize / interpolation.
constexpr f32 TOLERANCE_ABSOLUTE = 2e-4f;
constexpr f32 TOLERANCE_RELATIVE = 5e-4f;

const material::Catalogue& Cat()
{
    static material::Catalogue catalogue = []
    {
        reflect::Registry registry = reflect::MakeRegistry();
        material::RegisterNodeRecords(registry);
        material::Catalogue c;
        std::string errors;
        if (!material::BuildCatalogue(registry, c, &errors))
        {
            std::printf("catalogue errors:\n%s", errors.c_str());
        }
        return c;
    }();
    return catalogue;
}

// A material graph under construction (mirrors the helper of source/material/tests).
struct Fixture
{
    const char* m_Name = "";
    bool m_SamplesTexture = false;
    graph::Graph m_Graph = graph::GraphCreate({ .rules = material::MakeTypeRules() });
    material::SocketDefaults m_Defaults;
    bool m_Ok = true;

    ~Fixture()
    {
        graph::GraphDestroy(m_Graph);
    }

    graph::NodeHandle Node(const char* kind)
    {
        graph::NodeHandle n;
        m_Ok &= material::AddMaterialNode(m_Graph, Cat(), material::FindKind(Cat(), kind), &n) == graph::Error::NONE;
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
        material::SetDefault
        (
            m_Defaults,
            graph::FindSocket(m_Graph, node, graph::Direction::INPUT, in),
            { x, y, z, 0.0f }
        );
    }
    // OpenPbrSurface inputs: 0 base_color, 1 base_metalness, 2 specular_roughness, 3 ior, 4 emission, 5 normal, 6 opacity.
    graph::NodeHandle Surface(
        graph::NodeHandle base,
        graph::NodeHandle metal,
        graph::NodeHandle rough,
        graph::NodeHandle emission
    )
    {
        const graph::NodeHandle surface = Node("OpenPbrSurface");
        Link(base, 0, surface, 0);
        Link(metal, 0, surface, 1);
        Link(rough, 0, surface, 2);
        Link(emission, 0, surface, 4);
        const graph::NodeHandle output = Node("MaterialOutput");
        Link(surface, 0, output, 0);
        return surface;
    }
};

// Constants only: orange metal.
void BuildOrangeMetal(Fixture& f)
{
    f.m_Name = "orange_metal";
    const graph::NodeHandle base = f.Node("Rgb");
    f.Set(base, 0, 0.9f, 0.4f, 0.1f);
    const graph::NodeHandle metal = f.Node("Value");
    f.Set(metal, 0, 1.0f);
    const graph::NodeHandle rough = f.Node("Value");
    f.Set(rough, 0, 0.3f);
    const graph::NodeHandle emission = f.Node("Rgb");
    f.Set(emission, 0, 0.0f, 0.0f, 0.0f);
    f.Surface(base, metal, rough, emission);
}

// A real texture: ImageTexture samples slot 0 at uv * 2 (bilinear, repeat); the test binds a 4 x 4 image there. Roughness comes
// from the sampled colour's green channel through a Multiply.
void BuildImageTexture(Fixture& f)
{
    f.m_Name = "image_texture";
    f.m_SamplesTexture = true;
    const graph::NodeHandle uv = f.Node("TextureCoordinate");
    const graph::NodeHandle tex = f.Node("ImageTexture");
    f.Link(uv, 0, tex, 0);
    f.Set(tex, 1, 2.0f);
    f.Set(tex, 2, 0.0f);
    const graph::NodeHandle metal = f.Node("Value");
    f.Set(metal, 0, 0.0f);
    const graph::NodeHandle split = f.Node("SeparateXyz");
    f.Link(tex, 0, split, 0);
    const graph::NodeHandle rough = f.Node("Multiply");
    f.Link(split, 1, rough, 0);
    f.Set(rough, 1, 0.8f);
    const graph::NodeHandle emission = f.Node("Rgb");
    f.Set(emission, 0, 0.0f, 0.0f, 0.0f);
    f.Surface(tex, metal, rough, emission);
}

// Attributes and a builtin: checker texture (uv), Fresnel against the view, mixed colour; roughness from the normal.
void BuildCheckerFresnel(Fixture& f)
{
    f.m_Name = "checker_fresnel";
    const graph::NodeHandle uv = f.Node("TextureCoordinate");
    const graph::NodeHandle tex = f.Node("CheckerTexture");
    f.Link(uv, 0, tex, 0);
    f.Set(tex, 1, 8.0f);
    const graph::NodeHandle fresnel = f.Node("Fresnel");
    f.Set(fresnel, 0, 1.45f);
    const graph::NodeHandle tint = f.Node("Rgb");
    f.Set(tint, 0, 0.1f, 0.5f, 0.9f);
    const graph::NodeHandle mix = f.Node("MixColor");
    f.Link(fresnel, 0, mix, 0);
    f.Link(tex, 0, mix, 1);
    f.Link(tint, 0, mix, 2);
    const graph::NodeHandle metal = f.Node("Value");
    f.Set(metal, 0, 0.0f);
    const graph::NodeHandle normal = f.Node("GeometryNormal");
    const graph::NodeHandle split = f.Node("SeparateXyz");
    f.Link(normal, 0, split, 0);
    const graph::NodeHandle rough = f.Node("Multiply");  // roughness = n.z * 0.5
    f.Link(split, 2, rough, 0);
    f.Set(rough, 1, 0.5f);
    const graph::NodeHandle emission = f.Node("Rgb");
    f.Set(emission, 0, 0.0f, 0.0f, 0.0f);
    f.Surface(mix, metal, rough, emission);
}

// Every math node and the geometry inputs: division by zero, power, clamp, normalize, dot, combine (the "full" fixture of
// the material tests, with its parameters).
void BuildFull(Fixture& f)
{
    f.m_Name = "full";
    const graph::NodeHandle uv = f.Node("TextureCoordinate");
    const graph::NodeHandle tex = f.Node("CheckerTexture");
    f.Link(uv, 0, tex, 0);
    f.Set(tex, 1, 4.0f);
    const graph::NodeHandle fresnel = f.Node("Fresnel");
    const graph::NodeHandle red = f.Node("Rgb");
    f.Set(red, 0, 1.0f, 0.0f, 0.0f);
    const graph::NodeHandle mix = f.Node("MixColor");
    f.Link(fresnel, 0, mix, 0);
    f.Link(tex, 0, mix, 1);
    f.Link(red, 0, mix, 2);
    const graph::NodeHandle divide = f.Node("Divide");
    f.Set(divide, 1, 0.0f);
    const graph::NodeHandle power = f.Node("Power");
    f.Set(power, 0, 0.5f);
    f.Set(power, 1, 2.0f);
    const graph::NodeHandle add = f.Node("Add");
    f.Link(power, 0, add, 0);
    f.Set(add, 1, 1.0f);
    const graph::NodeHandle clamp = f.Node("Clamp");
    f.Link(add, 0, clamp, 0);
    const graph::NodeHandle combine = f.Node("CombineXyz");
    f.Set(combine, 0, 3.0f);
    f.Set(combine, 2, 4.0f);
    const graph::NodeHandle normalize = f.Node("Normalize");
    f.Link(combine, 0, normalize, 0);
    const graph::NodeHandle separate = f.Node("SeparateXyz");
    f.Link(normalize, 0, separate, 0);
    const graph::NodeHandle n = f.Node("GeometryNormal");
    const graph::NodeHandle v = f.Node("ViewDirection");
    const graph::NodeHandle dot = f.Node("DotProduct");
    f.Link(n, 0, dot, 0);
    f.Link(v, 0, dot, 1);
    const graph::NodeHandle emission = f.Node("CombineXyz");
    f.Link(separate, 0, emission, 0);
    f.Link(dot, 0, emission, 1);
    const graph::NodeHandle surface = f.Node("OpenPbrSurface");
    f.Link(mix, 0, surface, 0);
    f.Link(divide, 0, surface, 1);
    f.Link(clamp, 0, surface, 2);
    f.Link(emission, 0, surface, 4);
    const graph::NodeHandle output = f.Node("MaterialOutput");
    f.Link(surface, 0, output, 0);
}

// Fixtures that sample a texture get a looser bound: the GPU filters with fixed-point weights (about 1/256 of a texel step),
// the interpreter with floats.
f32 g_AbsoluteTolerance = TOLERANCE_ABSOLUTE;
constexpr f32 TOLERANCE_ABSOLUTE_TEXTURE = 6e-3f;

bool Close(f32 gpu, f32 cpu)
{
    return std::fabs(gpu - cpu) <= g_AbsoluteTolerance + TOLERANCE_RELATIVE * std::fabs(cpu);
}

struct Comparison
{
    u32 m_Mismatches = 0;
    f32 m_MaxError = 0.0f;
    u32 m_FirstPixel = 0;
    const char* m_FirstField = "";
};

void CompareField(Comparison& c, const char* field, f32 gpu, f32 cpu, u32 pixel, bool report)
{
    const f32 error = std::fabs(gpu - cpu);
    c.m_MaxError = std::fmax(c.m_MaxError, error);
    if (!Close(gpu, cpu))
    {
        if (c.m_Mismatches == 0 && report)
        {
            c.m_FirstPixel = pixel;
            c.m_FirstField = field;
            std::printf("    first mismatch: pixel %u field %s gpu %.6f cpu %.6f\n", pixel, field, gpu, cpu);
        }
        ++c.m_Mismatches;
    }
}

// Interprets every grid pixel on the CPU and compares with the GPU samples.
Comparison CompareWithInterpreter(
    const material::Ir& ir,
    const std::vector<f32>& gpuParams,
    const std::vector<SurfaceSample>& gpu,
    const material::Texture* textures,
    bool report = true
)
{
    std::vector<material::Vec4> params(ir.m_Params.size());
    for (size_t i = 0; i < params.size(); ++i)
    {
        params[i] = { gpuParams[i * 4], gpuParams[i * 4 + 1], gpuParams[i * 4 + 2], gpuParams[i * 4 + 3] };
    }
    Comparison c;
    std::vector<material::Vec4> values;
    for (u32 y = 0; y < GRID; ++y)
    {
        for (u32 x = 0; x < GRID; ++x)
        {
            const DumpInputs in = MakeDumpInputs(x, y, GRID);
            material::ShadingInputs shading;
            shading.m_Uv = { in.m_Uv[0], in.m_Uv[1], 0.0f, 0.0f };
            shading.m_Normal = { in.m_Normal[0], in.m_Normal[1], in.m_Normal[2], 0.0f };
            shading.m_Position = { in.m_Position[0], in.m_Position[1], in.m_Position[2], 0.0f };
            shading.m_View = { in.m_View[0], in.m_View[1], in.m_View[2], 0.0f };
            shading.m_Textures = textures;
            material::MaterialSurface cpu;
            material::Interpret(ir, shading, params, values, &cpu);
            const SurfaceSample& g = gpu[y * GRID + x];
            const u32 pixel = y * GRID + x;
            CompareField(c, "base_color.r", g.m_BaseColor[0], cpu.m_BaseColor.m_X, pixel, report);
            CompareField(c, "base_color.g", g.m_BaseColor[1], cpu.m_BaseColor.m_Y, pixel, report);
            CompareField(c, "base_color.b", g.m_BaseColor[2], cpu.m_BaseColor.m_Z, pixel, report);
            CompareField(c, "metalness", g.m_Metalness, cpu.m_BaseMetalness, pixel, report);
            CompareField(c, "roughness", g.m_Roughness, cpu.m_SpecularRoughness, pixel, report);
            CompareField(c, "ior", g.m_Ior, cpu.m_SpecularIor, pixel, report);
            CompareField(c, "opacity", g.m_Opacity, cpu.m_GeometryOpacity, pixel, report);
            CompareField(c, "emission.r", g.m_Emission[0], cpu.m_EmissionColor.m_X, pixel, report);
            CompareField(c, "emission.g", g.m_Emission[1], cpu.m_EmissionColor.m_Y, pixel, report);
            CompareField(c, "emission.b", g.m_Emission[2], cpu.m_EmissionColor.m_Z, pixel, report);
            CompareField(c, "normal.x", g.m_Normal[0], cpu.m_GeometryNormal.m_X, pixel, report);
            CompareField(c, "normal.y", g.m_Normal[1], cpu.m_GeometryNormal.m_Y, pixel, report);
            CompareField(c, "normal.z", g.m_Normal[2], cpu.m_GeometryNormal.m_Z, pixel, report);
        }
    }
    return c;
}

bool SavePng(const std::string& path, const std::vector<u8>& rgba, u32 size)
{
    SDL_Surface* surface = SDL_CreateSurfaceFrom
    (
        static_cast<int>(size),
        static_cast<int>(size),
        SDL_PIXELFORMAT_RGBA32,
        const_cast<u8*>(rgba.data()),
        static_cast<int>(size * 4)
    );
    const bool ok = surface != nullptr && SDL_SavePNG(surface, path.c_str());
    SDL_DestroySurface(surface);
    return ok;
}

struct Context
{
    Device* m_Device = nullptr;
    material::ShaderService* m_Service = nullptr;
    ShaderBlobs m_Blobs;
    std::string m_OutDir;
    u64 m_NextKey = 1;
    TextureHandle m_Texture;  // bound to slot 0 of every program
    std::vector<u8> m_TexturePixels;  // its 4 x 4 RGBA8 contents
    material::Texture m_CpuTextures[material::TEXTURE_SLOTS] = {};  // the same image for the interpreter
    u32 m_Failures = 0;
};

void Check(Context& ctx, bool ok, const char* what)
{
    std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    ctx.m_Failures += ok ? 0u : 1u;
}

void RunFixture(Context& ctx, void (*build)(Fixture&), bool bake)
{
    Fixture f;
    build(f);
    std::printf("%s (%s)\n", f.m_Name, bake ? "defaults baked into constants" : "defaults as parameter slots");
    g_AbsoluteTolerance = f.m_SamplesTexture ? TOLERANCE_ABSOLUTE_TEXTURE : TOLERANCE_ABSOLUTE;
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    const bool lowered =
        f.m_Ok && material::Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = bake }, ir, diagnostics);
    Check(ctx, lowered, "lowered");
    if (!lowered)
    {
        for (const material::Diagnostic& d : diagnostics)
        {
            std::printf("    diagnostic: %s\n", d.m_Message.c_str());
        }
        return;
    }
    material::Optimize(ir);

    MaterialProgram program;
    SubmitMaterial(program, *ctx.m_Device, *ctx.m_Service, ctx.m_NextKey++, ir, true);
    SetMaterialTexture(program, 0, ctx.m_Texture);
    const ProgramState state = WaitMaterial(program);
    Check(ctx, state == ProgramState::READY, "compiled by DXC and pipelines created");
    if (state != ProgramState::READY)
    {
        std::printf("    %s\n", program.m_Error.c_str());
        DestroyMaterial(program);
        return;
    }

    std::vector<SurfaceSample> gpu;
    const bool dumped = DumpSurface(program, GRID, gpu);
    Check(ctx, dumped, "surface dump on the GPU");
    if (dumped)
    {
        const Comparison c = CompareWithInterpreter(ir, program.m_Params, gpu, ctx.m_CpuTextures);
        std::printf
        (
            "    %u values compared per field set, max error %.2e\n",
            GRID * GRID,
            static_cast<double>(c.m_MaxError)
        );
        Check(ctx, c.m_Mismatches == 0, "GPU equals the CPU interpreter");
    }

    // A value edit rewrites the parameter block only: no recompile, and the GPU follows the interpreter.
    if (!bake && !ir.m_Params.empty())
    {
        material::Vec4 edited = ir.m_Params[0];
        edited.m_X += 0.25f;
        SetMaterialParam(program, 0, edited);
        std::vector<SurfaceSample> after;
        const bool again = DumpSurface(program, GRID, after);
        const Comparison c = CompareWithInterpreter(ir, program.m_Params, after, ctx.m_CpuTextures);
        Check(ctx, again && c.m_Mismatches == 0, "parameter edit without recompile matches the interpreter");
        // Negative control: against the unedited parameters the same GPU samples must differ, or the comparison proves nothing.
        std::vector<f32> original(program.m_Params);
        original[0] = ir.m_Params[0].m_X;
        const Comparison control = CompareWithInterpreter(ir, original, after, ctx.m_CpuTextures, false);
        Check(ctx, control.m_Mismatches > 0, "negative control: the edit is visible against the old parameters");
    }

    // The lit preview draws something other than the background.
    MaterialPreview preview;
    if (CreateMaterialPreview(preview, *ctx.m_Device, ctx.m_Blobs, 128))
    {
        SetPreviewProgram(preview, &program);
        std::vector<u8> rgba;
        const bool drew = RenderPreview(preview, rgba);
        u32 covered = 0;
        for (size_t p = 0; p + 3 < rgba.size(); p += 4)
        {
            covered +=
                (std::abs(static_cast<int>(rgba[p]) - 18) > 8 || std::abs(static_cast<int>(rgba[p + 1]) - 19) > 8) ? 1u
                                                                                                                   : 0u;
        }
        Check(ctx, drew && covered > 128u * 128u / 8u, "lit preview with the compiled material covers the sphere");
        if (!ctx.m_OutDir.empty())
        {
            SavePng
            (
                ctx.m_OutDir + "/material_" + f.m_Name + (bake ? "_baked" : "") + "_" + ctx.m_Device->m_Caps.m_Driver +
                    ".png",
                rgba,
                128
            );
        }
        DestroyMaterialPreview(preview);
    }
    else
    {
        Check(ctx, false, "preview created");
    }
    DestroyMaterial(program);
}

// Texture slots: the generated text of the orange fixture, with EvaluateMaterial renamed and wrapped so that the base
// colour comes from prism_texture(0, uv). A 2 x 2 texture (red, green, blue, yellow) with the material's linear / repeat
// sampler is bound to slot 0; the dump pass must return the bilinear sample the CPU computes. This is the binding contract
// check for set 2 on both backends (the IR has no texture op yet).
void RunTextureSlot(Context& ctx)
{
    std::printf("texture slot 0 (hand-written wrapper around the orange fixture)\n");
    Fixture f;
    BuildOrangeMetal(f);
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    if (!f.m_Ok || !material::Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
    {
        Check(ctx, false, "lowered");
        return;
    }
    material::Optimize(ir);
    std::string text = material::EmitHlsl(ir, { .m_SwatchEntry = false });
    const std::string marker = "MaterialSurface EvaluateMaterial(MaterialInputs input)";
    const size_t at = text.find(marker);
    Check(ctx, at != std::string::npos, "found EvaluateMaterial in the generated text");
    if (at == std::string::npos)
    {
        return;
    }
    text.replace(at, marker.size(), "MaterialSurface EvaluateMaterialConstants(MaterialInputs input)");
    text += "\nMaterialSurface EvaluateMaterial(MaterialInputs input)\n{\n"
            "    MaterialSurface s = EvaluateMaterialConstants(input);\n"
            "    s.base_color = prism_texture(0, input.uv).rgb;\n"
            "    return s;\n}\n";
    MaterialProgram program;
    SubmitMaterialHlsl(program, *ctx.m_Device, *ctx.m_Service, ctx.m_NextKey++, text, ir.m_Params, true);
    const ProgramState state = WaitMaterial(program);
    Check(ctx, state == ProgramState::READY, "compiled with the texture declarations");
    if (state != ProgramState::READY)
    {
        std::printf("    %s\n", program.m_Error.c_str());
        DestroyMaterial(program);
        return;
    }
    const u8 texels[2 * 2 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255 };
    const TextureHandle texture = CreateTexture
    (
        *ctx.m_Device,
        { .m_DebugName = "TestTexture", .m_Width = 2, .m_Height = 2, .m_Format = TextureFormat::RGBA8 }
    );
    bool uploaded = false;
    if (BeginFrame(*ctx.m_Device))
    {
        uploaded = UploadToTexture(*ctx.m_Device, texture, texels, 2, 2);
        EndFrame(*ctx.m_Device, {}, nullptr);
    }
    Check(ctx, uploaded, "texture uploaded through the ring");
    SetMaterialTexture(program, 0, texture);
    std::vector<SurfaceSample> gpu;
    Check(ctx, DumpSurface(program, GRID, gpu), "surface dump with the texture bound");
    f32 worst = 0.0f;
    for (u32 y = 0; y < GRID && gpu.size() == GRID * GRID; ++y)
    {
        for (u32 x = 0; x < GRID; ++x)
        {
            const DumpInputs in = MakeDumpInputs(x, y, GRID);
            // Bilinear, repeat: texel centres at 0.25 and 0.75 of the 2 x 2 texture.
            const f32 tu = in.m_Uv[0] * 2.0f - 0.5f;
            const f32 tv = in.m_Uv[1] * 2.0f - 0.5f;
            const f32 iu = std::floor(tu);
            const f32 iv = std::floor(tv);
            const f32 fu = tu - iu;
            const f32 fv = tv - iv;
            f32 expected[3] = {};
            for (u32 corner = 0; corner < 4; ++corner)
            {
                const u32 cx = static_cast<u32>(static_cast<int>(iu) + static_cast<int>(corner & 1) + 2) % 2;
                const u32 cy = static_cast<u32>(static_cast<int>(iv) + static_cast<int>(corner >> 1) + 2) % 2;
                const f32 weight = ((corner & 1) ? fu : 1.0f - fu) * ((corner >> 1) ? fv : 1.0f - fv);
                for (u32 c = 0; c < 3; ++c)
                {
                    expected[c] += weight * static_cast<f32>(texels[(cy * 2 + cx) * 4 + c]) / 255.0f;
                }
            }
            for (u32 c = 0; c < 3; ++c)
            {
                worst = std::fmax(worst, std::fabs(expected[c] - gpu[y * GRID + x].m_BaseColor[c]));
            }
        }
    }
    std::printf("    max difference to the CPU bilinear sample %.4f\n", static_cast<double>(worst));
    Check(ctx, gpu.size() == GRID * GRID && worst < 0.01f, "GPU texture sample equals the CPU bilinear sample");
    DestroyTexture(*ctx.m_Device, texture);
    DestroyMaterial(program);
}
// The editor feed (SyncMaterial): what editor::MaterialResult publishes - a version, the HLSL text with the swatch entry and the
// parameter block - drives the preview. A new version recompiles while the old pipeline keeps drawing, the same version with
// other values rewrites the parameter block only (no compile), a broken text fails and the last good result stays.
void RunEditorFeed(Context& ctx)
{
    std::printf("editor feed (SyncMaterial)\n");
    Fixture f;
    BuildOrangeMetal(f);
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    if (!f.m_Ok || !material::Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
    {
        Check(ctx, false, "lowered");
        return;
    }
    material::Optimize(ir);
    const std::string hlsl = material::EmitHlsl(ir);  // with the swatch entry, as the editor publishes it
    std::vector<f32> params;
    for (const material::Vec4& p : ir.m_Params)
    {
        params.insert(params.end(), { p.m_X, p.m_Y, p.m_Z, p.m_W });
    }
    MaterialPreview preview;
    if (!CreateMaterialPreview(preview, *ctx.m_Device, ctx.m_Blobs, 128))
    {
        Check(ctx, false, "preview created");
        return;
    }
    MaterialProgram program;
    MaterialFeed feed;
    const auto centre = [&]()
    {
        std::vector<u8> rgba;
        RenderPreview(preview, rgba);
        const size_t at = (64 * 128 + 64) * 4;
        return std::array<int, 3>{ rgba[at], rgba[at + 1], rgba[at + 2] };
    };
    constexpr u64 KEY = 900;
    SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 1, hlsl, params);
    material::WaitIdle(*ctx.m_Service);
    Check
    (
        ctx,
        SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 1, hlsl, params) == ProgramState::READY,
        "version 1 compiled and ready"
    );
    SetPreviewProgram(preview, &program);
    const std::array<int, 3> first = centre();
    const u32 compiledBefore = material::Stats(*ctx.m_Service).m_Compiled;

    std::vector<f32> edited = params;
    for (f32& v : edited)
    {
        v = 0.15f;
    }
    SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 1, hlsl, edited);
    const std::array<int, 3> second = centre();
    Check(ctx, second != first, "same version, other values: the picture changes");
    Check(ctx, material::Stats(*ctx.m_Service).m_Compiled == compiledBefore, "same version: no compile started");

    SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 2, "this is not hlsl", edited);
    material::WaitIdle(*ctx.m_Service);
    const ProgramState failed =
        SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 2, "this is not hlsl", edited);
    Check
    (
        ctx,
        failed == ProgramState::FAILED && !program.m_Error.empty(),
        "a broken text fails with the compiler's message"
    );
    Check(ctx, centre() == second, "the last good pipeline keeps drawing after the failure");

    SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 3, hlsl, params);
    material::WaitIdle(*ctx.m_Service);
    Check
    (
        ctx,
        SyncMaterial(program, feed, *ctx.m_Device, *ctx.m_Service, KEY, 3, hlsl, params) == ProgramState::READY,
        "version 3 recovers"
    );
    Check(ctx, centre() == first, "and draws the original picture again");
    DestroyMaterialPreview(preview);
    DestroyMaterial(program);
}
// The whole editor-side object: EditorPreview creates its own device, compiles the published material, renders when something
// changed and fills an SDL_Texture of a software renderer (a surface, no window). Same inputs twice render once; new values
// render again.
void RunEditorPreview(Context& ctx)
{
    std::printf("editor preview object (UpdateEditorPreview)\n");
    Fixture f;
    BuildOrangeMetal(f);
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    if (!f.m_Ok || !material::Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
    {
        Check(ctx, false, "lowered");
        return;
    }
    material::Optimize(ir);
    const std::string hlsl = material::EmitHlsl(ir);
    std::vector<f32> params;
    for (const material::Vec4& p : ir.m_Params)
    {
        params.insert(params.end(), { p.m_X, p.m_Y, p.m_Z, p.m_W });
    }
    SDL_Surface* surface = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer* renderer = surface ? SDL_CreateSoftwareRenderer(surface) : nullptr;
    Check(ctx, renderer != nullptr, "software renderer on a surface (no window)");
    if (renderer == nullptr)
    {
        return;
    }
    EditorPreview preview;
    EditorPreviewInput input = { .m_Version = 1, .m_Hlsl = &hlsl, .m_Params = &params };
    SDL_Texture* texture = nullptr;
    for (int attempt = 0; attempt < 400 && texture == nullptr; ++attempt)  // the compile runs in the background
    {
        texture = UpdateEditorPreview(preview, renderer, input);
        SDL_Delay(10);
    }
    Check(ctx, texture != nullptr, "a texture appears once the first compile is done");
    if (texture != nullptr)
    {
        float width = 0.0f;
        float height = 0.0f;
        SDL_GetTextureSize(texture, &width, &height);
        Check
        (
            ctx,
            width == static_cast<float>(EDITOR_PREVIEW_SIZE) && height == static_cast<float>(EDITOR_PREVIEW_SIZE),
            "texture has the preview size"
        );
        const u32 renders = preview.m_Renders;
        for (int i = 0; i < 5; ++i)
        {
            UpdateEditorPreview(preview, renderer, input);
        }
        Check(ctx, preview.m_Renders == renders, "unchanged inputs do not render again");
        std::vector<f32> edited = params;
        for (f32& v : edited)
        {
            v = 0.3f;
        }
        input.m_Params = &edited;
        UpdateEditorPreview(preview, renderer, input);
        Check(ctx, preview.m_Renders == renders + 1, "changed values render once");
        input.m_Yaw = 0.5f;
        UpdateEditorPreview(preview, renderer, input);
        Check(ctx, preview.m_Renders == renders + 2, "a rotated view renders once");
    }
    DestroyEditorPreview(preview);
    SDL_DestroyRenderer(renderer);
    SDL_DestroySurface(surface);
}
// A compiled material graph in the PBR model viewer: the same grid is drawn with its own glTF-style materials and with the
// graph material (orange metal), both lit by the procedural sky. The graph picture must differ from the own-materials one, be
// lit (not black), and a parameter edit must change it without a recompile. Saves the graph picture for the docs.
void RunViewerGraph(Context& ctx)
{
    std::printf("material graph in the PBR viewer\n");
    Fixture f;
    BuildOrangeMetal(f);
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    if (!f.m_Ok || !material::Lower(f.m_Graph, Cat(), f.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
    {
        Check(ctx, false, "lowered");
        return;
    }
    material::Optimize(ir);
    char shaderDir[512];
    DefaultShaderDirectory(shaderDir, sizeof shaderDir);
    constexpr u32 SIZE = 128;
    ModelViewer viewer;
    if (!CreateModelViewer(viewer, *ctx.m_Device, SIZE, SIZE, shaderDir))
    {
        Check(ctx, false, "viewer created (pbr shaders compiled?)");
        return;
    }
    EnvironmentCube cube;
    RenderSkyToCube({}, 64, cube);
    IblData ibl;
    BuildIbl
    (
        cube,
        { .m_SpecularSize = 32, .m_SpecularMips = 4, .m_Samples = 32, .m_LutSize = 32, .m_LutSamples = 32 },
        ibl
    );
    const ModelAsset grid = MakeMaterialGridModel(3, 3);
    Check(ctx, ViewerSetModel(viewer, grid) && ViewerSetEnvironment(viewer, ibl), "model and environment uploaded");
    ViewerView view;
    std::vector<u8> own;
    std::vector<u8> graph;
    std::vector<u8> edited;
    Check(ctx, ViewerRender(viewer, view, &own), "renders with the model's own materials");
    ViewerSetGraphMaterial
    (
        viewer,
        *ctx.m_Service,
        4242,
        material::EmitHlsl(ir, { .m_SwatchEntry = false }),
        ir.m_Params
    );
    const ProgramState state = ViewerWaitGraphMaterial(viewer);
    Check(ctx, state == ProgramState::READY, ("graph material compiled: " + viewer.m_GraphError).c_str());
    ViewerUseGraphMaterial(viewer, true);
    Check(ctx, ViewerRender(viewer, view, &graph), "renders with the graph material");
    u64 difference = 0;
    u64 brightness = 0;
    for (size_t i = 0; i < own.size() && i < graph.size(); ++i)
    {
        difference += static_cast<u64>(std::abs(static_cast<int>(own[i]) - static_cast<int>(graph[i])));
        brightness += graph[i];
    }
    Check(ctx, difference > static_cast<u64>(own.size()), "the graph picture differs from the model's own materials");
    Check(ctx, brightness > static_cast<u64>(graph.size()) * 20, "and is lit by the environment");
    // A value edit: every parameter slot to 0.3 changes the picture; the pipeline stays (no recompile).
    for (u32 slot = 0; slot < ir.m_Params.size(); ++slot)
    {
        ViewerSetGraphParam(viewer, slot, { 0.3f, 0.3f, 0.3f, 0.3f });
    }
    const u64 hashBefore = viewer.m_GraphBlobHash;
    Check(ctx, ViewerRender(viewer, view, &edited), "renders after a parameter edit");
    Check(ctx, viewer.m_GraphBlobHash == hashBefore, "the edit did not recompile");
    Check(ctx, edited != graph, "the edit changed the picture");
    DestroyModelViewer(viewer);
}
// The frame graph on the GPU (stage R2): a chain of four passes through three transient textures of equal format and size. The
// pool aliases the first and the third (two GPU textures serve three transients); the last pass clears the imported target to
// green and the readback must see exactly that. A second frame reuses the same GPU textures (no growth).
void RunFrameGraph(Context& ctx)
{
    std::printf("frame graph on the GPU\n");
    Device& device = *ctx.m_Device;
    constexpr u32 SIZE = 64;
    const TextureHandle target = CreateTexture
    (
        device,
        { .m_DebugName = "FgTarget", .m_Width = SIZE, .m_Height = SIZE, .m_Format = TextureFormat::RGBA8 }
    );
    FrameGraph graph;
    FgPool pool;
    FgGpuPool gpuPool;
    const FgTextureDesc desc = { .m_Name = "T", .m_Width = SIZE, .m_Height = SIZE, .m_Format = FgFormat::RGBA8 };
    std::vector<TextureHandle> firstFrameTextures;
    for (int frame = 0; frame < 2; ++frame)
    {
        FgReset(graph);
        const FgTexture out = FgImport
        (
            graph,
            { .m_Name = "Target", .m_Width = SIZE, .m_Height = SIZE, .m_Format = FgFormat::RGBA8 },
            false,
            FgPackTexture(target)
        );
        FgMarkOutput(graph, out);
        FgTexture a;
        FgTexture b;
        FgTexture c;
        u32 executed = 0;
        FgAddPass
        (
            graph,
            "P1",
            [&](FgPassBuilder& p)
            {
                a = FgCreate(p, desc);
                FgWriteColor(p, a, { .m_HasClear = true, .m_Clear = { { 1.0f, 0.0f, 0.0f, 1.0f } } });
            },
            [&](const FgPassContext&)
            {
                ++executed;
            }
        );
        FgAddPass
        (
            graph,
            "P2",
            [&](FgPassBuilder& p)
            {
                FgSample(p, a);
                b = FgCreate(p, desc);
                FgWriteColor(p, b, { .m_HasClear = true, .m_Clear = { { 0.0f, 0.0f, 1.0f, 1.0f } } });
            },
            [&](const FgPassContext&)
            {
                ++executed;
            }
        );
        FgAddPass
        (
            graph,
            "P3",
            [&](FgPassBuilder& p)
            {
                FgSample(p, b);
                c = FgCreate(p, desc);
                FgWriteColor(p, c, { .m_HasClear = true, .m_Clear = { { 1.0f, 1.0f, 0.0f, 1.0f } } });
            },
            [&](const FgPassContext&)
            {
                ++executed;
            }
        );
        FgAddPass
        (
            graph,
            "P4",
            [&](FgPassBuilder& p)
            {
                FgSample(p, c);
                FgWriteColor(p, out, { .m_HasClear = true, .m_Clear = { { 0.0f, 1.0f, 0.0f, 1.0f } } });
            },
            [&](const FgPassContext&)
            {
                ++executed;
            }
        );
        FgAddPass
        (
            graph,
            "Readback",
            [&](FgPassBuilder& p)
            {
                FgReadback(p, out);
            },
            [](const FgPassContext&)
            {
            }
        );
        const bool compiled = FgCompile(graph, pool);
        Check(ctx, compiled, "graph compiles");
        if (!compiled || !BeginFrame(device))
        {
            return;
        }
        const FgExecuteResult result = FgExecute(graph, pool, gpuPool, device);
        std::vector<u8> pixels;
        const bool submitted = EndFrame(device, result.m_ReadbackTexture, &pixels);
        Check(ctx, result.m_Ok && submitted && executed == 4, "four render passes recorded and submitted");
        Check
        (
            ctx,
            graph.m_Stats.m_RenderPasses == 4 && graph.m_Stats.m_PoolSlotsUsed == 2 &&
                graph.m_Stats.m_TransientTextures == 3,
            "four render passes, three transients in two pool slots"
        );
        // Each pass clears its target and nobody draws; only the last store (the output) matters, and it is green.
        const bool green = pixels.size() == SIZE * SIZE * 4 && pixels[0] == 0 && pixels[1] == 255 && pixels[2] == 0 &&
                           pixels[3] == 255;
        Check(ctx, green, "the readback of the target is the colour the last pass cleared");
        if (frame == 0)
        {
            firstFrameTextures = gpuPool.m_Textures;
        }
        else
        {
            Check(ctx, gpuPool.m_Textures == firstFrameTextures, "the second frame reuses the same GPU textures");
        }
    }
    FgDestroyGpuPool(gpuPool, device);
    DestroyTexture(device, target);
}
}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // a crash must not swallow the progress lines
    const char* backend = nullptr;
    Context ctx;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--backend") == 0 && i + 1 < argc)
        {
            backend = argv[++i];
        }
        else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc)
        {
            ctx.m_OutDir = argv[++i];
        }
    }
    if (material::FindDxc().empty())
    {
        std::printf("SKIP: DXC not found\n");
        return EXIT_SKIPPED;
    }
    Device device;
    if (!CreateDevice(device, { .m_PreferredDriver = backend, .m_Debug = false }))
    {
        std::printf("SKIP: no GPU device%s%s\n", backend ? " for backend " : "", backend ? backend : "");
        return EXIT_SKIPPED;
    }
    char shaderDir[512];
    DefaultShaderDirectory(shaderDir, sizeof shaderDir);
    if (!LoadShaderBlobs(shaderDir, ctx.m_Blobs) || !device.m_Caps.m_ColorRgba32F)
    {
        std::printf("SKIP: fixed shaders not compiled or no RGBA32F colour target\n");
        DestroyDevice(device);
        return EXIT_SKIPPED;
    }
    ctx.m_Device = &device;
    // A private work and cache folder per run: the service's default folder is shared by every process, and two test runs
    // compiling the same text at the same time would overwrite each other's temporary files.
    const std::filesystem::path privateDir =
        std::filesystem::temp_directory_path() / ("prismlab_material_test_" + std::to_string(SDL_GetTicksNS()));
    ctx.m_Service = material::ShaderServiceCreate({ .m_CacheDir = privateDir.string() });
    std::printf("material golden on %s, DXC %s\n", device.m_Caps.m_Driver, material::DxcPath(*ctx.m_Service).c_str());
    // A 4 x 4 image with distinct texels, bound to slot 0 of every program (the interpreter gets the same pixels).
    ctx.m_TexturePixels.resize(4 * 4 * 4);
    for (u32 i = 0; i < 16; ++i)
    {
        ctx.m_TexturePixels[i * 4 + 0] = static_cast<u8>((i * 37 + 20) % 256);
        ctx.m_TexturePixels[i * 4 + 1] = static_cast<u8>((i * 91 + 60) % 256);
        ctx.m_TexturePixels[i * 4 + 2] = static_cast<u8>((i * 53 + 140) % 256);
        ctx.m_TexturePixels[i * 4 + 3] = 255;
    }
    ctx.m_Texture = CreateTexture
    (
        device,
        { .m_DebugName = "FixtureImage", .m_Width = 4, .m_Height = 4, .m_Format = TextureFormat::RGBA8 }
    );
    if (BeginFrame(device))
    {
        UploadToTexture(device, ctx.m_Texture, ctx.m_TexturePixels.data(), 4, 4);
        EndFrame(device, {}, nullptr);
    }
    ctx.m_CpuTextures[0] = { .m_Rgba8 = ctx.m_TexturePixels.data(), .m_Width = 4, .m_Height = 4 };
    void (*const fixtures[])(Fixture&) = { BuildOrangeMetal, BuildCheckerFresnel, BuildFull, BuildImageTexture };
    for (void (*build)(Fixture&) : fixtures)
    {
        RunFixture(ctx, build, false);
        RunFixture(ctx, build, true);
    }
    RunTextureSlot(ctx);
    RunEditorFeed(ctx);
    RunEditorPreview(ctx);
    RunViewerGraph(ctx);
    RunFrameGraph(ctx);
    DestroyTexture(device, ctx.m_Texture);
    material::ShaderServiceDestroy(ctx.m_Service);
    std::error_code ignored;
    std::filesystem::remove_all(privateDir, ignored);
    DestroyDevice(device);
    std::printf("%s (%u failed checks)\n", ctx.m_Failures == 0 ? "PASS" : "FAIL", ctx.m_Failures);
    return ctx.m_Failures == 0 ? 0 : 1;
}
