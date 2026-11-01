// clang-format off
// ====================================================================================================================
// docs/style/codingstandard.cpp - PrismLab coding standard, part 2: definitions and statements (.cpp files)
//
// Organisation as in codingstandard.h (and the Splash Damage standard it follows): bracketed rule ids, one-line statement,
// the code, BAD -> / GOOD -> markers. Tags: [cf] clang-format, [cfm] codeformat,
// [rev] review only. Both files compile on their own:
//   clang++ -std=c++20 -fsyntax-only -I docs/style docs/style/codingstandard.cpp
// ====================================================================================================================

#include "codingstandard.h"

#include <cstdio>
#include <string>
#include <vector>

// [cpp.order] A .cpp has this order: 1. file header, 2. includes, 3. the anonymous namespace with file-private helpers
//   and constants, OUTSIDE the named namespace, 4. the named namespace block holding every definition. [rev]

namespace
{
    // [cpp.anon] File-private helpers sit here, at the top, so the reader meets them before their use. Anonymous
    // namespace instead of static. Contents indented like any namespace. [cf]
    constexpr u32 MAX_TOKENS_PER_LINE = 64;

    u32 ClampToCapacity(u32 value, u32 capacity)
    {
        return value < capacity ? value : capacity;
    }
}  // namespace

// Mini types so the examples below compile.
struct Device
{
};
struct Texture
{
    u32 m_Id = 0;
};
struct NodeTable
{
    std::vector<u32> m_Kinds;
};
struct ParticleTable
{
    std::vector<float> m_Ages;
};
struct Schedule
{
};
struct Stage2
{
    u32 m_Stage = 0;
    bool m_Parallel = false;
    const char* m_Name = "";
    u32 m_Order = 0;
};
Texture CreateTexture(Device& device, const TextureDesc& desc);
void SetStages(Schedule& schedule, std::initializer_list<Stage2> stages);
void Log(const char* format, ...);
bool IsReady(const Device& device, u32 flags);
bool IsVisible(u32 id);
bool HasChildren(u32 id);
bool CanMerge(u32 a, u32 b);

namespace ui
{
    // [cpp.define.inside] Definitions go INSIDE the namespace block. BAD -> `u32 ui::SocketColor(...)` qualified at file
    // scope. Declarations in the header, the same block structure here. [rev]
    u32 SocketColorIndex(u32 socketKind)
    {
        return ClampToCapacity(socketKind, MAX_TOKENS_PER_LINE);
    }
}  // namespace ui

namespace render
{
    // [func.blank] One blank line between functions. Exactly one (MaxEmptyLinesToKeep 1). [cf SeparateDefinitionBlocks: Always]
    u32 BatchCount()
    {
        return 1;
    }

    void AgeSystem(ParticleTable& particles, float deltaSeconds)
    {
        for (float& age : particles.m_Ages)
        {
            age += deltaSeconds;
        }
    }

    void ClearSystem(ParticleTable& particles)
    {
        particles.m_Ages.clear();
    }

    // [func.unused] MARK_UNUSED(x) instead of (void)x. [rev]
    void Stub(Device& device, u32 flags)
    {
        MARK_UNUSED(device);
        MARK_UNUSED(flags);
    }

    // [func.short] A body is never joined to the signature: always its own lines (fallback; hand-written one-liners are
    // tolerated in code that is not reformatted, but the formatter expands them). [cf AllowShortFunctionsOnASingleLine: None]
    //   BAD -> u32 Zero() { return 0; }
    u32 Zero()
    {
        return 0;
    }
}  // namespace render

namespace layout
{
    // ----------------------------------------------------------------------------------------------------------------
    // CALLS
    // ----------------------------------------------------------------------------------------------------------------

    // [call.short] A call that fits in 120 columns stays on one line. [cf]
    void CallsThatFit(Device& device)
    {
        Texture icon = CreateTexture(device, { .m_DebugName = "Icon", .m_Width = 32, .m_Height = 32 });
        MARK_UNUSED(icon);
    }

    // [call.long] A call that does not fit: the name, then "(" on its own line, one argument per line, ")" on its own
    // line, then the semicolon (preferred form; the editor colours the call name, hover shows the type).
    // [cfm paren-own-line; clang-format alone produces the interim form with "(" at the end of the name line]
    void CallsThatDoNotFit(Device& device)
    {
        Texture shadowMap = CreateTexture
        (
            device,
            {
                .m_DebugName = "ShadowMap",
                .m_Width = 2048,
                .m_Height = 2048,
                .m_Filter = Filter::NEAREST,
                .m_RenderTarget = true,
            }
        );
        MARK_UNUSED(shadowMap);
    }

    // [call.interim] [allowed variation] "(" at the end of the name line, same block otherwise. This is what clang-format
    // alone produces and what stays in code that has not gone through codeformat. [cf]
    void CallsInterim(Device& device)
    {
        Texture shadowMap = CreateTexture(
            device,
            {
                .m_DebugName = "ShadowMap",
                .m_Width = 2048,
                .m_Height = 2048,
            }
        );
        MARK_UNUSED(shadowMap);
    }

    // [call.several] Several values, nested structures, or more than the line limit: multi-line, designated, one field per
    // line, trailing comma after the last one (the comma is what keeps the block). The values are never packed. [cf + cfm]
    void SchedulesAreMultiLine(Schedule& schedule)
    {
        SetStages
        (
            schedule,
            {
                {
                    .m_Stage = 0,
                    .m_Parallel = true,
                    .m_Name = "Structure",
                },
                {
                    .m_Stage = 1,
                    .m_Parallel = false,
                    .m_Name = "Simulation",
                },
            }
        );
    }

    // [call.nested] A nested aggregate is a block inside the block; a short nested one may stay on its line
    // when the whole outer initializer would otherwise need more than one nesting level. [cf]
    struct Camera
    {
        Cursor m_Cursor;
        Color m_Clear;
        float m_Fov = 60.0f;
    };
    Camera MakeCamera()
    {
        return
        {
            .m_Cursor = { .m_Row = 1, .m_Column = 2 },
            .m_Clear = { 0.0f, 0.0f, 0.0f, 1.0f },
            .m_Fov = 45.0f,
        };
    }

    // [init.short] A designated initializer that fits on one line may stay on one line (no trailing comma) [allowed variation:
    // always a block when it has 3 or more fields]. Spaces inside the braces: { .a = 1 } not {.a = 1}. [cf Cpp11BracedListStyle: false]
    void ShortInitializers(Device& device)
    {
        Texture icon = CreateTexture(device, { .m_DebugName = "Icon", .m_Width = 32, .m_Height = 32 });
        Cursor origin = { .m_Row = 0, .m_Column = 0 };
        MARK_UNUSED(icon);
        MARK_UNUSED(origin);
    }

    // [init.named] [allowed variation] The descriptor is a named const variable first, brace on its own line, so the call stays
    // short. Equal signs aligned in a column are also allowed when the author wants it. [cf]
    void NamedDescriptor(Device& device)
    {
        const TextureDesc shadowDesc =
        {
            .m_DebugName = "ShadowMap",
            .m_Width = 2048,
            .m_Height = 2048,
            .m_Filter = Filter::NEAREST,
            .m_RenderTarget = true,
        };
        Texture shadowMap = CreateTexture(device, shadowDesc);
        MARK_UNUSED(shadowMap);
    }

    // [init.order] Fields appear in declaration order (C++ requires it). The editor offers only the fields after the last
    // one written, and sorts on request (prismlab-cpp extension). [cfm via extension/codemod]

    // [matrix.rows] A matrix initializer: four rows of four. The braces of each row and the trailing comma keep the rows.
    // [cf keeps rows because of the trailing commas; codeformat verifies 4x4 shape]
    void Matrices()
    {
        const Matrix4 rotateZ =
        {
            {
                { 0.0f, -1.0f, 0.0f, 0.0f },
                { 1.0f, 0.0f, 0.0f, 0.0f },
                { 0.0f, 0.0f, 1.0f, 0.0f },
                { 0.0f, 0.0f, 0.0f, 1.0f },
            },
        };
        MARK_UNUSED(rotateZ);
    }

    // [color.float] Colours: { 1.0f, 0.0f, 0.0f, 1.0f }; BAD -> 0xFF0000FF. [rev]
    Color Red()
    {
        return { 1.0f, 0.0f, 0.0f, 1.0f };
    }

    // ----------------------------------------------------------------------------------------------------------------
    // CONTROL FLOW
    // ----------------------------------------------------------------------------------------------------------------

    // [flow.braces] Braces always, even for one statement; each on its own line (Allman). else on its own line. [cf InsertBraces]
    //   BAD -> if (a) return;
    u32 Braces(u32 a)
    {
        if (a == 0)
        {
            return 0;
        }
        else
        {
            return a;
        }
    }

    // [flow.blank] A blank line between unrelated if blocks; related checks of one value stay together. A blank line
    // after a block's closing brace when something else follows, except for else/else if. [cfm blank-between-blocks, planned]
    u32 UnrelatedBlocks(const NodeTable& nodes, u32 id)
    {
        if (nodes.m_Kinds.empty())
        {
            return 0;
        }

        if (id >= nodes.m_Kinds.size())
        {
            return 0;
        }

        return nodes.m_Kinds[id];
    }

    // [flow.early] Return early; the main path is not nested. [rev]

    // [flow.condition] A long condition breaks BEFORE the logical operator, continuation indented one level, lines filled up to
    // 120 columns. [cf BreakBeforeBinaryOperators: NonAssignment] One operand per line is not produced by clang-format
    // (open question: wanted? it would need a codeformat pass).
    bool LongCondition(const Device& device, u32 id, u32 other, u32 flags)
    {
        if (IsReady(device, flags) && IsVisible(id) && (HasChildren(id) || CanMerge(id, other)) && flags != 0
            && other != id && CanMerge(other, id) && HasChildren(other) && IsVisible(other) && IsReady(device, 0))
        {
            return true;
        }
        return false;
    }

    // [flow.ternary] A ternary on one line when short; otherwise ? and : lead their lines. [cf]

    // [flow.switch] case labels indented one level inside the switch; the body of a case with declarations in braces
    // on their own lines; fallthrough is marked. default is last. [cf IndentCaseLabels: true, AfterCaseLabel: true]
    const char* FilterName(Filter filter)
    {
        switch (filter)
        {
            case Filter::NEAREST:
            {
                return "nearest";
            }
            case Filter::LINEAR:
            {
                return "linear";
            }
            case Filter::CUBIC:
            default:
            {
                return "cubic";
            }
        }
    }

    // [flow.loop] Range-for with a named element; index loops use u32 and a name that says what is counted. [rev]
    u32 SumKinds(const NodeTable& nodes)
    {
        u32 total = 0;
        for (u32 kind : nodes.m_Kinds)
        {
            total += kind;
        }
        for (u32 nodeIndex = 0; nodeIndex < nodes.m_Kinds.size(); ++nodeIndex)
        {
            total += nodeIndex;
        }
        return total;
    }

    // ----------------------------------------------------------------------------------------------------------------
    // LAMBDAS, TEMPLATES, CONSTRUCTORS
    // ----------------------------------------------------------------------------------------------------------------

    // [lambda.layout] Lambda: capture list spelled out (no [=] or [&] default), the body brace on its own line like any block;
    // a lambda that fits on one line may be one line [allowed variation]. [cf BeforeLambdaBody + AllowShortLambdasOnASingleLine: None]
    u32 Lambdas(NodeTable& nodes)
    {
        const auto isEven = [](u32 value)
        {
            return value % 2 == 0;
        };
        u32 count = 0;
        for (u32 kind : nodes.m_Kinds)
        {
            count += isEven(kind) ? 1 : 0;
        }
        return count;
    }

    // [ctor.init] See [class.ctor.init] in codingstandard.h: leading commas. A constructor body that is empty is
    // written as { } on two lines. [cf]

    // [template.call] Explicit template arguments only when deduction fails; the closing > is attached. [rev]

    // ----------------------------------------------------------------------------------------------------------------
    // STRINGS, EMITTED TEXT, COMMENTS
    // ----------------------------------------------------------------------------------------------------------------

    // [string.emit] Code generators lay out generated text so that each emitted source line is one line of source: a call per
    // emitted line, literal text left-aligned with the output indentation visible. [rev]
    //   BAD ->  out += "struct " + name + "\n{\n    u32 m_Id;\n};\n";
    void EmitStruct(std::string& out, const std::string& name)
    {
        out += "struct " + name + "\n";
        out += "{\n";
        out += "    u32 m_Id = 0;\n";
        out += "};\n";
    }

    // [string.long] A string literal that does not fit is split into adjacent literals, one per line, aligned. [cf BreakStringLiterals]

    // [comment.align] Trailing comments are not aligned by the formatter (they stay where written, two spaces after the code). [cf]
}  // namespace layout
