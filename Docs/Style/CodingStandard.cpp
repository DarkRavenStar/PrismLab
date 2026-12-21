// clang-format off
// ====================================================================================================================
// Docs/Style/CodingStandard.cpp - PrismLab coding standard, part 2: definitions and statements (.cpp files)
//
// Organisation as in CodingStandard.h (and the Splash Damage standard it follows).
// Every rule has a bracketed id and a short statement.
// Then comes real C++ for the rule, compiled by the target prismlab_style_examples.
// The wrong form is commented-out code marked BAD ->.
// The last line of each rule is "Checked by: clang-format | codeformat | review".
// ====================================================================================================================

// [header.incl.order] A .cpp has the six include groups of CodingStandard.h, with a blank line between groups.
//   Group 1: its own header.
//   Group 2: standard library.
//   Group 3: other angled headers (C library, operating system, SDK): none here.
//   Group 4: third-party headers: none here.
//   Group 5: same-folder headers.
//   Group 6: project headers: none here.
//   Each group is sorted.
// Checked by: Tools/IncludeOrder.py --check and clang-format (IncludeBlocks: Regroup, IncludeCategories).
#include "CodingStandard.h"

#include <cstdio>
#include <string>
#include <vector>

#include "StyleExampleTypes.h"

// [cpp.order] A .cpp has this order.
//   1. File header.
//   2. Includes.
//   3. The anonymous namespace with file-private helpers and constants, OUTSIDE the named namespace.
//   4. The named namespace block holding every definition.
// Checked by: review.

namespace
{
    // [cpp.anon] File-private helpers sit here, at the top, so the reader meets them before their use.
    // Anonymous namespace instead of static.
    // Contents are indented like any namespace.
    // Checked by: clang-format.
    constexpr u32 MAX_TOKENS_PER_LINE = 64;

    u32 ClampToCapacity(u32 value, u32 capacity)
    {
        return value < capacity ? value : capacity;
    }
    // BAD ->  static u32 ClampToCapacity(u32 value, u32 capacity) { ... }     (static at file scope, helper below its users)
}  // namespace

// Types and functions the examples below use (a stand-in for the engine API).
struct Device
{
    u32 m_Flags = 0;
};
namespace gfx
{
    struct Texture
    {
        u32 m_Id = 0;
        u32 m_Width = 0;
    };

    u32 TextureWidth(const Texture& texture)
    {
        return texture.m_Width;
    }
}  // namespace gfx
struct NodeTable
{
    std::vector<u32> m_Types;
};
struct ParticleTable
{
    std::vector<float> m_Ages;
};
struct Schedule
{
    u32 m_StageCount = 0;
};
struct StageDesc
{
    u32 m_Stage = 0;
    bool m_IsParallel = false;
    const char* m_Name = "";
    u32 m_Order = 0;
};
struct Camera
{
    Cursor m_Cursor;
    Color m_ClearColor;
    float m_FovDegrees = 60.0f;
};
gfx::Texture CreateTexture(Device& device, const TextureDesc& desc)
{
    MARK_UNUSED(device);

    return { .m_Id = 1, .m_Width = desc.m_Width };
}
void SetStages(Schedule& schedule, std::initializer_list<StageDesc> stages)
{
    schedule.m_StageCount = static_cast<u32>(stages.size());
}
bool IsReady(const Device& device, u32 flags)
{
    return (device.m_Flags & flags) == flags;
}
bool IsVisible(u32 id)
{
    return id != 0;
}
bool HasChildren(u32 id)
{
    return id > 1;
}
bool CanMerge(u32 first, u32 second)
{
    return first != second;
}

// Definitions of the declarations in CodingStandard.h.
u32 HandlePool::Create()
{
    if (m_Count == m_Capacity)
    {
        return 0;
    }

    return ++m_Count;
}

void HandlePool::Destroy(u32 handle)
{
    MARK_UNUSED(handle);
    --m_Count;
}

u32 HandlePool::Count() const
{
    return m_Count;
}

Color GradientSource::Sample(float position) const
{
    return { position, position, position, 1.0f };
}

u32 AddNode(NodeTable& nodes, u32 kindIndex)
{
    nodes.m_Types.push_back(kindIndex);

    return static_cast<u32>(nodes.m_Types.size() - 1);
}

Color BlendColors(const Color& from, const Color& to, float amount)
{
    return
    {
        from.r + (to.r - from.r) * amount,
        from.g + (to.g - from.g) * amount,
        from.b + (to.b - from.b) * amount,
        from.a + (to.a - from.a) * amount,
    };
}

Color BlendColorsInLinearSpace
(
    const Color& sourceColor,
    const Color& destinationColor,
    float blendAmount,
    bool premultipliedAlpha,
    float gammaExponent,
    bool clampToUnitRange
)
{
    MARK_UNUSED(premultipliedAlpha);
    MARK_UNUSED(gammaExponent);
    MARK_UNUSED(clampToUnitRange);

    return BlendColors(sourceColor, destinationColor, blendAmount);
}

namespace ui
{
    // [cpp.define.inside] Definitions go INSIDE the namespace block, never qualified at file scope.
    // Checked by: review.
    u32 SocketColorIndex(u32 socketType)
    {
        return ClampToCapacity(socketType, MAX_TOKENS_PER_LINE);
    }
    // BAD ->  u32 ui::SocketColorIndex(u32 socketType) { ... }     at file scope, outside the namespace block
}  // namespace ui

namespace render
{
    // [func.blank] One blank line between functions.
    // Exactly one (MaxEmptyLinesToKeep 1).
    // Checked by: clang-format (SeparateDefinitionBlocks: Always).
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

    // [func.short] A non-empty body is never joined to the signature: it always has its own lines.
    // Only an empty body shares the line: {}.
    // Hand-written one-liners are tolerated in code that is not reformatted.
    // The formatter expands them.
    // Checked by: clang-format (AllowShortFunctionsOnASingleLine: Empty, SplitEmptyFunction: false).
    u32 Zero()
    {
        return 0;
    }
    // BAD ->  u32 Zero() { return 0; }
}  // namespace render

namespace layout
{
    // ----------------------------------------------------------------------------------------------------------------
    // CALLS
    // ----------------------------------------------------------------------------------------------------------------

    // [call.short] A call that fits in 128 columns stays on one line.
    // Its initializer argument must be short: 2 fields at most, no nested list.
    // Checked by: clang-format, codeformat.
    u32 CallsThatFit(Device& device)
    {
        gfx::Texture icon = CreateTexture(device, { .m_DebugName = "Icon", .m_Width = 32 });

        return icon.m_Width;
    }

    // [call.long] A call that does not fit, or whose initializer has 3 or more fields, has this form.
    // The name, then "(" on its own line.
    // One argument per line.
    // ")" on its own line, then the semicolon.
    // This is the preferred form: the editor colours the call name, and hover shows the type.
    // clang-format alone puts "(" at the end of the name line.
    // Checked by: codeformat (paren-own-line, expand-initializer).
    u32 CallsThatDoNotFit(Device& device)
    {
        gfx::Texture shadowMap = CreateTexture
        (
            device,
            {
                .m_DebugName = "ShadowMap",
                .m_Width = 2048,
                .m_Height = 2048,
                .m_Filter = Filter::NEAREST,
                .m_IsRenderTarget = true,
            }
        );


        return shadowMap.m_Width;
    }

    // [call.interim] [allowed variation, not kept by the pipeline]
    // "(" at the end of the name line, same block otherwise.
    // This is what clang-format alone produces.
    // codeformat rewrites it into the form above.
    // So it only survives in code that has not been through the pipeline.
    // Checked by: clang-format.
    u32 CallsInterim(Device& device)
    {
        gfx::Texture shadowMap = CreateTexture
        (
            device,
            {
                .m_DebugName = "ShadowMap",
                .m_Width = 2048,
                .m_Height = 2048,
            }
        );


        return shadowMap.m_Width;
    }

    // [call.several] Several values, nested structures, or more than the line limit: multi-line and designated.
    // One field per line.
    // A trailing comma after the last one: the comma is what keeps the block.
    // The values are never packed.
    // Checked by: clang-format, codeformat.
    u32 SchedulesAreMultiLine(Schedule& schedule)
    {
        SetStages
        (
            schedule,
            {
                {
                    .m_Stage = 0,
                    .m_IsParallel = true,
                    .m_Name = "Structure",
                },
                {
                    .m_Stage = 1,
                    .m_IsParallel = false,
                    .m_Name = "Simulation",
                },
            }
        );


        return schedule.m_StageCount;
    }
    // BAD ->  SetStages(schedule, { { 0, true, "Structure" }, { 1, false, "Simulation" } });      (positional, packed)

    // [call.nested] A nested aggregate is a block inside the block.
    // A short nested one (under 3 fields) stays on its field's line.
    // Checked by: codeformat (expand-initializer).
    Camera MakeCamera()
    {
        return
        {
            .m_Cursor = { .m_Row = 1, .m_Column = 2 },
            .m_ClearColor = { 0.0f, 0.0f, 0.0f, 1.0f },
            .m_FovDegrees = 45.0f,
        };
    }

    // [init.short] A designated initializer stays on one line when it has fewer than 3 fields and no nested list.
    // It also needs room on the line.
    // It has no trailing comma.
    // 3 or more fields is a block (ExpandInitializer: MinFields: 3).
    // The formatter expands a one-line initializer with 3 or more fields.
    // Spaces inside the braces: { .a = 1 } not {.a = 1}.
    // Checked by: codeformat (expand-initializer), clang-format (Cpp11BracedListStyle: false).
    u32 ShortInitializers()
    {
        Cursor origin = { .m_Row = 0, .m_Column = 0 };

        return origin.m_Row;
    }
    // BAD ->  Cursor origin = {.m_Row = 0, .m_Column = 0};

    // [init.named] [allowed variation] The descriptor is a named const variable first, with the brace on its own line.
    // That keeps the call short.
    // Equal signs aligned in a column are also allowed when the author wants it.
    // Checked by: codeformat (brace-own-line).
    u32 NamedDescriptor(Device& device)
    {
        const TextureDesc shadowDesc =
        {
            .m_DebugName = "ShadowMap",
            .m_Width = 2048,
            .m_Height = 2048,
            .m_Filter = Filter::NEAREST,
            .m_IsRenderTarget = true,
        };

        gfx::Texture shadowMap = CreateTexture(device, shadowDesc);

        return shadowMap.m_Width;
    }

    // [init.order] Fields appear in declaration order (C++ requires it).
    // The editor offers only the fields after the last one written.
    // The editor sorts on request (Code Formatter extension, field order).
    // Checked by: codeformat (via the extension and a codemod).
    TextureDesc OrderedFields()
    {
        return { .m_DebugName = "Ordered", .m_Width = 4 };
    }
    // BAD ->  return { .m_Width = 4, .m_DebugName = "Ordered" };     (does not compile in C++: out of declaration order)

    // [matrix.rows] A matrix initializer: four rows of four.
    // The braces of each row and the trailing comma keep the rows.
    // clang-format keeps the rows because of the trailing commas.
    // Checked by: codeformat (expand-initializer).
    float Matrices()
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


        return rotateZ.m_Rows[0][1];
    }

    // [color.float] Colours: { 1.0f, 0.0f, 0.0f, 1.0f }.
    // Checked by: review.
    Color Red()
    {
        return { 1.0f, 0.0f, 0.0f, 1.0f };
    }
    // BAD ->  return Color::FromHex(0xFF0000FF);

    // ----------------------------------------------------------------------------------------------------------------
    // CONTROL FLOW
    // ----------------------------------------------------------------------------------------------------------------

    // [flow.braces] Braces always, even for one statement.
    // Each brace on its own line (Allman).
    // else on its own line.
    // Checked by: clang-format (InsertBraces).
    u32 Braces(u32 value)
    {
        if (value == 0)
        {
            return 0;
        }
        else
        {
            return value;
        }
    }
    // BAD ->  if (value == 0) return 0; else return value;

    // [flow.blank] A blank line between if blocks.
    // A blank line after a block's closing brace when something else follows, except for else/else if.
    // A blank line above an if, for, while, switch, try or do that follows a statement.
    // The formatter adds the blank line after every such block, related or not.
    // Checked by: codeformat (BlankBetweenBlocks: true, BlankBeforeBlocks: true).
    u32 UnrelatedBlocks(const NodeTable& nodes, u32 id)
    {
        if (nodes.m_Types.empty())
        {
            return 0;
        }

        if (id >= nodes.m_Types.size())
        {
            return 0;
        }

        return nodes.m_Types[id];
    }
    // BAD ->  the same two ifs with no blank line between them

    // [flow.early] Return early.
    // The main path is not nested.
    // Checked by: review.
    u32 EarlyReturn(const NodeTable& nodes, u32 id)
    {
        if (id >= nodes.m_Types.size())
        {
            return 0;
        }

        return nodes.m_Types[id] + 1;
    }
    // BAD ->  if (id < nodes.m_Types.size()) { return nodes.m_Types[id] + 1; } else { return 0; }

    // [flow.condition] A long condition breaks AFTER the logical operator: the operator ends the line.
    // The continuation is indented one level.
    // Lines are filled up to 128 columns.
    // One operand per line is kept when the author wrote it so (OneOperandPerLine with KeepAuthorBreaks).
    // clang-format alone fills the lines.
    // Checked by: clang-format (BreakBeforeBinaryOperators: None), codeformat (OneOperandPerLine, KeepAuthorBreaks).
    bool LongCondition(const Device& device, u32 id, u32 other, u32 flags)
    {
        if (IsReady(device, flags) && IsVisible(id) && (HasChildren(id) || CanMerge(id, other)) && flags != 0 &&
            other != id && CanMerge(other, id) && HasChildren(other) && IsVisible(other) && IsReady(device, 0))
        {
            return true;
        }

        return false;
    }

    // [flow.named-condition] A condition with two or more && or || is not written inline.
    // Each part is a named local first, so a debugger shows every part.
    // That evaluates every part, so a part that must run only when an earlier one held (a null check, a bounds check)
    // stays in a nested if instead.
    // The same holds for a return that joins operands with && or || around a call: name the call results first, then return.
    // Checked by: prismlab_lint, regex rules compound_condition (if, while) and compound_return (return)
    // (Tools/lint_rules.toml; the cap shrinks, a new violation fails).
    bool NamedCondition(const Device& device, u32 id, u32 flags)
    {
        const bool isReady = IsReady(device, flags);
        const bool isVisible = IsVisible(id);
        const bool isUsable = isReady && isVisible;

        if (isUsable)
        {
            return true;
        }

        return false;
    }

    // [flow.ternary] A ternary on one line when short.
    // Otherwise ? and : lead their lines.
    // Checked by: clang-format.
    u32 Ternary(bool isVisible, u32 shown, u32 hidden)
    {
        const u32 shortForm = isVisible ? shown : hidden;
        const u32 longForm = isVisible && shown > MAX_TOKENS_PER_LINE && hidden > MAX_TOKENS_PER_LINE
            ? shown + hidden
            : shown - hidden;

        return shortForm + longForm;
    }

    // [flow.switch] case labels are indented one level inside the switch.
    // A case whose body is one short statement stays on the label's line: case X: return y;
    // Otherwise the statements sit one level in under the label.
    // A body in braces has the braces on their own lines, as below.
    // Fallthrough is marked.
    // default is last.
    // Checked by: clang-format (IndentCaseLabels: true, AfterCaseLabel: true, AllowShortCaseLabelsOnASingleLine: true).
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

    // [flow.loop] Range-for with a named element.
    // Index loops use u32 and a name that says what is counted.
    // Checked by: review.
    u32 SumTypes(const NodeTable& nodes)
    {
        u32 total = 0;

        for (u32 kind : nodes.m_Types)
        {
            total += kind;
        }

        for (u32 nodeIndex = 0; nodeIndex < nodes.m_Types.size(); ++nodeIndex)
        {
            total += nodeIndex;
        }

        return total;
    }
    // BAD ->  for (int i = 0; i < (int)nodes.m_Types.size(); i++) total += nodes.m_Types[i];

    // ----------------------------------------------------------------------------------------------------------------
    // LAMBDAS, TEMPLATES, CONSTRUCTORS
    // ----------------------------------------------------------------------------------------------------------------

    // [lambda.layout] Lambda: the capture list is spelled out (no [=] or [&] default).
    // The body brace is on its own line like any block.
    // Checked by: clang-format (BeforeLambdaBody, AllowShortLambdasOnASingleLine: None).
    u32 Lambdas(NodeTable& nodes)
    {
        const auto isEven = [](u32 value)
        {
            return value % 2 == 0;
        };

        u32 count = 0;
        const auto addIfEven = [&count, &isEven](u32 kind)
        {
            count += isEven(kind) ? 1 : 0;
        };

        for (u32 kind : nodes.m_Types)
        {
            addIfEven(kind);
        }

        return count;
    }
    // BAD ->  auto addIfEven = [&](u32 kind) { count += isEven(kind); };      (default capture, body joined)

    // [ctor.init] See [class.ctor.init] in CodingStandard.h (class Span).
    // Leading commas, one initializer per line.
    // Checked by: clang-format.
    u32 SpanExample()
    {
        const u32 values[3] = { 1, 2, 3 };
        const Span span(values, values + 3);

        return span.Size();
    }

    // [template.call] Explicit template arguments only when deduction fails.
    // The closing > is attached.
    // Checked by: review.
    u32 TemplateCall()
    {
        naming::NodeList<u32> list;

        return list.m_Count + naming::NodeList<u32>().m_Count;
    }
    // BAD ->  naming::NodeList< u32 > list;

    // ----------------------------------------------------------------------------------------------------------------
    // STRINGS, EMITTED TEXT, COMMENTS
    // ----------------------------------------------------------------------------------------------------------------

    // [string.emit] Code generators lay out generated text so that each emitted source line is one line of source.
    // One call per emitted line.
    // Literal text is left-aligned, with the output indentation visible.
    // Checked by: review.
    void EmitStruct(std::string& out, const std::string& name)
    {
        out += "struct " + name + "\n";
        out += "{\n";
        out += "    u32 m_Command = 0;\n";
        out += "};\n";
    }
    // BAD ->  out += "struct " + name + "\n{\n    u32 m_Command = 0;\n};\n";

    // [string.long] A string literal that does not fit is split by the author into adjacent literals.
    // One literal per line, the continuation one level in.
    // clang-format neither splits nor joins literals (BreakStringLiterals: false).
    // Checked by: review.
    const char* LongMessage()
    {
        return "A string literal that is longer than the column limit is split into adjacent literals, "
            "one per line, one level in, so the compiler joins them.";
    }

    // [comment.align] Trailing comments are not aligned by the formatter.
    // They stay where written, with at least one space after the code (the tree uses one).
    // Checked by: clang-format (AlignTrailingComments: Leave, SpacesBeforeTrailingComments: 1).
    u32 TrailingComments()
    {
        const u32 first = 1; // one space before a trailing comment
        const u32 second = 22; // the formatter does not align this one with the line above

        return first + second;
    }
}  // namespace layout

// Runs the examples that have a result; the target prismlab_style_examples fails when one of them is wrong.
int RunStyleExamples()
{
    int failures = 0;
    auto expect = [&failures](bool condition, const char* what)
    {
        if (!condition)
        {
            std::fprintf(stderr, "style example failed: %s\n", what);
            ++failures;
        }
    };

    Device device;
    Schedule schedule;
    NodeTable nodes;
    AddNode(nodes, 7);
    AddNode(nodes, 8);
    ParticleTable particles;
    particles.m_Ages.push_back(1.0f);
    render::AgeSystem(particles, 0.5f);
    expect(particles.m_Ages[0] == 1.5f, "AgeSystem");
    render::ClearSystem(particles);
    expect(particles.m_Ages.empty(), "ClearSystem");
    expect(layout::CallsThatFit(device) == 32, "CallsThatFit");
    expect(layout::CallsThatDoNotFit(device) == 2048, "CallsThatDoNotFit");
    expect(layout::CallsInterim(device) == 2048, "CallsInterim");
    expect(layout::SchedulesAreMultiLine(schedule) == 2, "SchedulesAreMultiLine");
    expect(layout::MakeCamera().m_Cursor.m_Column == 2, "MakeCamera");
    expect(layout::NamedDescriptor(device) == 2048, "NamedDescriptor");
    expect(layout::OrderedFields().m_Width == 4, "OrderedFields");
    expect(layout::Matrices() == -1.0f, "Matrices");
    expect(IDENTITY_MATRIX.m_Rows[3][3] == 1.0f, "IDENTITY_MATRIX");
    expect(layout::UnrelatedBlocks(nodes, 1) == 8, "UnrelatedBlocks");
    expect(layout::UnrelatedBlocks(nodes, 5) == 0, "UnrelatedBlocks out of range");
    expect(layout::LongCondition(device, 2, 3, 0) == false, "LongCondition");
    expect(layout::SumTypes(nodes) == 16, "SumTypes");
    expect(layout::Lambdas(nodes) == 1, "Lambdas");
    expect(layout::SpanExample() == 3, "SpanExample");
    HandlePool pool;
    expect(pool.Create() == 1 && pool.Count() == 1, "HandlePool");
    expect(OwnedBuffer().IsEmpty(), "OwnedBuffer");
    expect(RingIndex().Next() == 1, "RingIndex");
    expect(GradientSource().Sample(0.5f).r == 0.5f, "GradientSource");
    expect(std::string(layout::FilterName(Filter::LINEAR)) == "linear", "FilterName");
    expect(ui::SocketColorIndex(1000) == MAX_TOKENS_PER_LINE, "SocketColorIndex");
    expect(ClampedIndex(9, 3) == 2, "ClampedIndex");
    expect(HasFlag(StageFlags::STRUCTURE | StageFlags::RENDER, StageFlags::RENDER), "StageFlags");
    expect(render::SquaredBatchCount() == 4096, "SquaredBatchCount");
    expect(SquareExample(2) == 9, "SquareExample");
    expect(naming::CanMerge(3, true), "naming::CanMerge");
    expect(CursorOffset({ .m_Row = 2, .m_Column = 3 }, 10) == 23, "CursorOffset");
    std::string emitted;
    layout::EmitStruct(emitted, "Light");
    expect(emitted == "struct Light\n{\n    u32 m_Command = 0;\n};\n", "EmitStruct");

    return failures;
}
