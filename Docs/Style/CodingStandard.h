// clang-format off
// ====================================================================================================================
// Docs/Style/CodingStandard.h - PrismLab coding standard, part 1: declarations (headers)
//
// HOW TO READ
//   This file is live source that compiles.
//   Every rule has a bracketed dotted id, such as [naming.member], in a // comment.
//   Under the id: a short statement, then real C++ that shows the rule.
//   The wrong form is commented-out code marked BAD ->.
//   The right form is marked GOOD ->.
//   The organisation follows the Splash Damage C++ coding standard.
//   Source: https://github.com/splash-damage/coding-standards (SplashDamageCodingStandard.h and .cpp, BSD-3-Clause).
//   Only that organisation is copied.
//   Every rule here is ours (summary: README.md).
//   This file holds what belongs in headers: names, types, enums, structs, templates, macros.
//   CodingStandard.cpp holds what belongs in .cpp files: layout of statements, calls, initializers, control flow.
//   Both files are compiled by the target PrismLabStyleExamples (Docs/Style/CMakeLists.txt), so the examples stay valid.
//   Cases that only differ in taste are marked [allowed variation].
//   Both forms of such a case are legal and the author chooses.
//
// WHO CHECKS WHAT   (the last line of each rule is "Checked by: ...")
//   clang-format: clang-format with the .clang-format at the repository root, the layout the repository is formatted with.
//   codeformat: Tools/CodeFormat, for what clang-format cannot express (settings in the .codeformat at the repository root).
//   review: review only, no tool yet.
//   These two files use the four-space layout of Tools/Style/Standard and are not formatted (clang-format off).
//   Where the layout of an example differs from the text of its rule, the text states what the formatter and the tree do.
//   The differences are listed in Docs/CodeFormat/README.md.
// ====================================================================================================================

#pragma once

#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>
#include <type_traits>

#include "StyleExampleTypes.h"

// --------------------------------------------------------------------------------------------------------------------
// LAYOUT AND LANGUAGE
// --------------------------------------------------------------------------------------------------------------------

// [basic.layout] Tabs for indentation and continuation, 4 columns wide.
//   Allman braces.
//   128 columns.
//   LF line ends, UTF-8, one final newline.
//   The limit is a named constant here only to show the ruler.
//   The next line is exactly 128 wide.
// Checked by: clang-format.
inline constexpr u32 COLUMN_LIMIT = 128;
// -----------------------------------------------------------------------------------------------------------------------------
inline u32 ClampToColumnLimit(u32 column)
{
    if (column > COLUMN_LIMIT)
    {
        return COLUMN_LIMIT;
    }

    return column;
}

// [basic.language] US English in names and comments.
//   Names are full, widely known words.
//   The accepted short forms are the ones every C++ programmer reads aloud as a word.
//   Accepted short forms: id, min, max, ui, gpu, cpu, rgb, rgba, uv, aabb.
// Checked by: review.
struct Token
{
    u32 m_DrawList = 0;
    u32 m_Index = 0;
    u32 m_Count = 0;
};
// BAD ->  struct Tok { u32 m_Dl; u32 m_Idx; u32 m_Cnt; };
// BAD ->  Colour, Behaviour, Initialise   (British spelling)

// --------------------------------------------------------------------------------------------------------------------
// FILES AND HEADERS
// --------------------------------------------------------------------------------------------------------------------

// [file.name] File names are PascalCase and name what they hold.
//   This folder's own example is StyleExampleTypes.h, included below.
//   One header and its .cpp share the stem (HandlePool.h / HandlePool.cpp).
//   Folders under Source/ are PascalCase.
//   So are the top-level Cmake/, Docs/, Platform/, Tests/, ThirdParty/ and Tools/.
//   GOOD ->  #include "StyleExampleTypes.h"      (Core/HandlePool.h, Render/TextureCache.cpp, Editor/ThemeColors.h)
//   BAD  ->  #include "style_example_types.h"    (HandlePool.h, types.h)

// [file.layout] include/ and src/ are merged.
//   A module is one folder holding its headers and sources side by side.
//   Example: Render/TextureCache.h and Render/TextureCache.cpp.
//   Tests and benchmarks live in Tests/ and Bench/ below it.
// Checked by: review.

// [file.header] The first line of a file is a comment with its repository path, the second a one-sentence summary.
//   Further lines only for what the file's reader needs.
//   GOOD ->
//   // Source/Core/Arena.h
//   // Arena: linear allocator over one block; free everything at once with ResetArena or rewind to a mark.
//   // Three backings: a heap block (CreateArena), memory you own (CreateArenaFromBuffer), or reserved address space.
//   #pragma once
// Checked by: Tools/Lint.py (the path line); review.

// [header.guard] #pragma once, directly after the file header.
//   No include guards.
//   GOOD ->  #pragma once
//   BAD  ->  #ifndef PRISMLAB_CODING_STANDARD_H / #define PRISMLAB_CODING_STANDARD_H / #endif
// Checked by: review.

// [header.incl.order] Six include groups, a blank line between groups, each group sorted by path (case-sensitive).
//   Group 1: the file's own header (in a .cpp), the first include of the file.
//   Group 2: standard library headers, <vector>, <cstring>.
//   Group 3: other angled headers: C library, operating system and SDK, <windows.h>, <sys/stat.h>, <android/log.h>.
//            <windows.h> sorts first in this group, the Windows SDK headers need it before them.
//   Group 4: third-party headers, quoted: "SDL3/SDL.h", "doctest/doctest.h", "imgui.h".
//   Group 5: same-folder headers, quoted by bare name ("Fiber.h"), and folder-relative ones ("../Fixture.h").
//   Group 6: project headers, quoted, relative to the include root of Source/: "Core/Assert.h".
//   Only standard, C library, operating system and SDK headers are angled; project and third-party headers are always quoted.
//   A #if block, a #define, a comment line or code ends a run of includes; every run is sorted on its own.
//   Includes of generated metagen output keep their place, because their position relative to the tagged code matters.
//   The block at the top of this file (std, then same-folder) is an example.
//   The block in CodingStandard.cpp (own header, std, same-folder) is another.
// Checked by: Tools/IncludeOrder.py --check (angle to quote and the groups) and clang-format (grouping, sort, own header first).
//   GOOD ->  #include "Render/TextureCache.h"      // own header, in Render/TextureCache.cpp
//
//            #include <vector>
//
//            #include <windows.h>
//
//            #include "SDL3/SDL.h"
//
//            #include "TextureFormat.h"
//
//            #include "Core/Assert.h"
//   BAD  ->  #include <Core/Assert.h>             // a project header in angle brackets

// [header.iwyu] A header includes what it uses.
//   A header forward-declares what it only points to.
//   A header never relies on another header's includes.
// Checked by: review.
namespace gfx
{
    struct Device;  // GOOD: only a reference is used below
    struct Texture;

    u32 TextureWidth(const Texture& texture);
}  // namespace gfx
// BAD ->  #include "gfx/Device.h"   just to name a reference parameter

// --------------------------------------------------------------------------------------------------------------------
// NAMES
// --------------------------------------------------------------------------------------------------------------------

// [naming.table] Every kind of name, once.
//   Types, aliases and concepts: PascalCase.
//   Namespaces: lowercase.
//   Functions: PascalCase.
//   Systems: PascalCase ending in System.
//   Parameters and locals: camelCase.
//   Data members: m_PascalCase.
//   Constants and enum values: UPPER_SNAKE.
//   Macros: UPPER_SNAKE with the prefix of the module (CORE_, PROFILE_, META_) or PRISMLAB_.
//   Template parameters: PascalCase (T for the one obvious type).
//   Bools read as a question: isVisible, hasChildren, canMerge.
//   A name is long enough to be understood without its declaration.
// Checked by: review.
// [naming.integer] Integer and float type names stay short: u32, i64, f32 (Source/Core/BasicTypes.h).
// Checked by: review.
namespace naming                                  // namespace: lowercase
{
    constexpr u32 MAX_NODES = 1024;               // constant: UPPER_SNAKE

    template <class ContainerTraits>                      // template parameter: PascalCase
    struct NodeList                               // type: PascalCase
    {
        ContainerTraits* m_Items = nullptr;               // data member: m_PascalCase
        u32 m_Count = 0;
    };

    inline bool CanMerge(u32 nodeCount, bool isVisible)   // function: PascalCase; parameters camelCase; bools read as questions
    {
        const bool hasRoom = nodeCount < MAX_NODES;       // local: camelCase

        return hasRoom && isVisible;
    }
}  // namespace naming

// [naming.member] Data members use the m_ prefix.
//   A member can then be told apart from a local or a parameter at a glance.
//   Descriptor structs use it too (.m_Width = 2048).
//   Tools also work on code that does not use the prefix (member prefix).
//   One exception: the tag structs of Source/Reflect/MetaTags.h keep bare field names (Inspect, HlslName, ...),
//   because a tag line names them by their field spelling (//[[meta::struct[HlslName = ...]]]) and the metagen tag parser
//   matches those keys as written.
// Checked by: review.
struct Cursor
{
    u32 m_Row = 0;
    u32 m_Column = 0;
};
inline u32 CursorOffset(const Cursor& cursor, u32 columnsPerRow)
{
    // a member is recognisable inside a function body
    return cursor.m_Row * columnsPerRow + cursor.m_Column;
}
// BAD ->  struct Cursor { u32 row; u32 col; };

// [naming.system] A function used as a system (runs over a table once per tick) ends in System.
// Checked by: review.
struct ParticleTable;
namespace render
{
    void AgeSystem(ParticleTable& particles, float deltaSeconds);

    void ClearSystem(ParticleTable& particles);
}  // namespace render
// BAD ->  void Age(ParticleTable& particles, float deltaSeconds);      void ParticleClear(ParticleTable&);

// [naming.full] Name the thing, not the role you gave it today.
// Checked by: review.
enum class UIColor : u8
{
    BACKGROUND,
    TEXT,
    BORDER,
};
// BAD ->  enum class Role : u8 { BG, TXT, BRD };

// --------------------------------------------------------------------------------------------------------------------
// NAMESPACES
// --------------------------------------------------------------------------------------------------------------------

// [namespace.indent] Everything inside a namespace is indented one level, including nested namespaces.
//   The closing brace repeats the name in a comment, one space after the brace: } // namespace render.
//   Some closing comments in these files have two spaces; the check asks for one.
// Checked by: clang-format (NamespaceIndentation: All).
namespace render
{
    namespace detail
    {
        constexpr u32 MAX_BATCHES = 64;
    }  // namespace detail

    inline u32 BatchCount()
    {
        return detail::MAX_BATCHES;
    }
}  // namespace render
// BAD ->  namespace render { u32 BatchCount(); }   (contents flush left, no closing comment)

// [namespace.using] No using-directive in a header.
//   A using-declaration or alias is fine inside a function or in a .cpp.
// Checked by: review.
namespace render
{
    inline u32 SquaredBatchCount()
    {
        using detail::MAX_BATCHES;   // GOOD: function scope

        return MAX_BATCHES * MAX_BATCHES;
    }
}  // namespace render
// BAD ->  using namespace render;   at file scope in a header

// --------------------------------------------------------------------------------------------------------------------
// ENUMS
// --------------------------------------------------------------------------------------------------------------------

// [enum.layout] An enum is never on one line.
//   One value per line, with a trailing comma.
//   Explicit underlying type.
//   enum class, unless the values are meant to be used as plain integers.
//   Values are UPPER_SNAKE.
// Checked by: clang-format (AllowShortEnumsOnASingleLine: false), codeformat (trailing-comma).
enum class Filter : u8
{
    NEAREST,
    LINEAR,
    CUBIC,
};
// BAD ->  enum class Filter : u8 { NEAREST, LINEAR };
// BAD ->  enum Filter { nearest, linear }

// [enum.bits] A bit-flag enum spells the shift in each value.
//   One helper template gives it the bit operators.
// Checked by: review.
enum class StageFlags : u8
{
    NONE = 0,
    STRUCTURE = 1 << 0,
    SIMULATION = 1 << 1,
    RENDER = 1 << 2,
};
inline constexpr StageFlags operator|(StageFlags left, StageFlags right)
{
    return static_cast<StageFlags>(static_cast<u8>(left) | static_cast<u8>(right));
}
inline constexpr bool HasFlag(StageFlags flags, StageFlags wanted)
{
    return (static_cast<u8>(flags) & static_cast<u8>(wanted)) != 0;
}

// [enum.count] A count or sentinel value is named COUNT and is not a real value.
// Checked by: review.
enum class Stage : u8
{
    STRUCTURE,
    SIMULATION,
    RENDER,
    COUNT,
};
inline constexpr u32 STAGE_COUNT = static_cast<u32>(Stage::COUNT);

// --------------------------------------------------------------------------------------------------------------------
// STRUCTS AND CLASSES  (data-oriented design first)
// --------------------------------------------------------------------------------------------------------------------

// [struct.dod] Data is a plain struct with public members and no constructor.
//   Behaviour is a free function that takes the struct.
//   A class with private state is used only when an invariant has to be protected.
// Checked by: review.
struct TextureDesc
{
    const char* m_DebugName = "";
    u32 m_Width = 1;
    u32 m_Height = 1;
    u32 m_MipCount = 1;
    Filter m_Filter = Filter::LINEAR;
    bool m_IsRenderTarget = false;
};
inline u32 PixelCount(const TextureDesc& desc)   // behaviour: a free function over the data
{
    return desc.m_Width * desc.m_Height;
}
// BAD ->  class TextureDesc { public: TextureDesc(const char* name, u32 w, u32 h); u32 PixelCount() const; ... };

// [struct.order] Members come in this order.
//   1. Identity (names, ids).
//   2. Sizes and counts.
//   3. The data itself.
//   4. Flags last.
//   Largest alignment first inside each group, to avoid padding.
//   A designated initializer must follow this declaration order (field order).
//   Changing the order is a codemod, not a hand edit.
//   TextureDesc above is the example: name, sizes, filter, flag.
// Checked by: review (codemod).

// [struct.align] Member names are not column-aligned in declarations.
//   [allowed variation] Aligned columns, only where clang-format is off: it removes the alignment elsewhere.
// Checked by: clang-format.
struct AlignedVariation
{
    u32       m_Width = 0;
    float     m_Scale = 1.0f;
    const char* m_Label = "";
};

// [struct.access] public: first, then private:.
//   One access label per block, flush with the class keyword.
//   A blank line before a label.
// Checked by: clang-format.
class HandlePool
{
public:
    u32 Create();

    void Destroy(u32 handle);

    u32 Count() const;

private:
    u32 m_Count = 0;
    u32 m_Capacity = 8;
};

// [struct.getter] A getter exists only when it does logic worth containing in the class (short functions).
//   One-line and multi-line bodies are both allowed.
// Checked by: review.
class RingIndex
{
public:
    u32 Next()                       // GOOD: logic (wrap-around) worth containing
    {
        m_Value = (m_Value + 1) % m_Size;

        return m_Value;
    }

private:
    u32 m_Value = 0;
    u32 m_Size = 8;
};
// BAD ->  u32 Value() const { return m_Value; }     on a plain data struct: make the member public instead

// [class.ctor.init] Constructor initializer lists: the colon and the commas lead.
//   One initializer per line, in member declaration order.
//   Prefer no constructor (aggregate + designated initializers).
// Checked by: clang-format (BreakConstructorInitializers: BeforeComma).
class Span
{
public:
    Span(const u32* first, const u32* last)
        : m_Begin(first)
        , m_End(last)
    {
    }

    u32 Size() const
    {
        return static_cast<u32>(m_End - m_Begin);
    }

private:
    const u32* m_Begin;
    const u32* m_End;
};
// BAD ->  Span(const u32* first, const u32* last) : m_Begin(first), m_End(last) {}

// [class.virtual] Virtual functions only at real extension points.
//   The override is written with `override`; `virtual` is not repeated.
//   The base has a virtual destructor.
// Checked by: review.
class ColorSource
{
public:
    virtual ~ColorSource() = default;

    virtual Color Sample(float position) const = 0;
};
class GradientSource final : public ColorSource
{
public:
    Color Sample(float position) const override;   // GOOD: override, no `virtual`
};
// BAD ->  virtual Color Sample(float position) const;     in the derived class

// [class.copy] Rule of zero.
//   A type that owns a resource deletes copy and defaults move explicitly.
// Checked by: review.
class OwnedBuffer
{
public:
    OwnedBuffer() = default;

    OwnedBuffer(const OwnedBuffer&) = delete;

    OwnedBuffer& operator=(const OwnedBuffer&) = delete;

    OwnedBuffer(OwnedBuffer&&) noexcept = default;

    OwnedBuffer& operator=(OwnedBuffer&&) noexcept = default;

    bool IsEmpty() const
    {
        return m_Data == nullptr || m_Size == 0;
    }

private:
    u32* m_Data = nullptr;
    u32 m_Size = 0;
};

// --------------------------------------------------------------------------------------------------------------------
// COLOURS AND NUMBERS
// --------------------------------------------------------------------------------------------------------------------

// [color.float] Colours are float RGBA in 0..1, written as four floats with the f suffix, never hex.
//   Hex only where the number is not a colour but an unavoidable constant.
//   Examples of such constants: a hash, a file-format magic number.
// Checked by: review.
namespace theme
{
    inline constexpr Color RED = { 1.0f, 0.0f, 0.0f, 1.0f };
    inline constexpr Color PANEL_BACKGROUND = { 0.12f, 0.12f, 0.14f, 1.0f };
    inline constexpr u64 FNV_OFFSET_BASIS = 0xcbf29ce484222325ull;  // hex is fine: a hash constant
}  // namespace theme
// BAD ->  constexpr u32 RED = 0xFF0000FF;

// [number.literal] Literals say their type: 1.0f, 2u, 0.5, 8ull.
//   Anything that is not 0, 1, -1 or 2 in an obvious formula gets a named constant.
// Checked by: review.
inline constexpr float GAMMA_EXPONENT = 2.2f;
inline constexpr u32 TILE_SIZE = 16u;
inline float ToLinear(float encoded)
{
    float linear = 1.0f;

    for (u32 step = 0u; step < 2u; ++step)
    {
        linear *= encoded;   // GOOD: named constants, typed literals
    }

    return linear * GAMMA_EXPONENT / GAMMA_EXPONENT;
}
// BAD ->  return pow(encoded, 2.2) / 16;

// [matrix.rows] A matrix is written as rows, one row per line.
//   A 4x4 is four lines of four values.
//   The trailing commas keep the rows under clang-format.
// Checked by: codeformat (expand-initializer).
struct Matrix4
{
    float m_Rows[4][4];
};
inline constexpr Matrix4 IDENTITY_MATRIX =
{
    {
        { 1.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 1.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f, 0.0f },
        { 0.0f, 0.0f, 0.0f, 1.0f },
    },
};
// BAD ->  constexpr Matrix4 IDENTITY_MATRIX = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } } };

// --------------------------------------------------------------------------------------------------------------------
// FUNCTIONS (declarations)
// --------------------------------------------------------------------------------------------------------------------

// [func.free] Free function where it reads cleanly, namespace where it groups (function naming).
//   Functions that change a table take it by reference as the first argument.
//   Results come back as values or as explicit error values.
//   No exceptions.
// Checked by: review.
struct NodeTable;
u32 AddNode(NodeTable& nodes, u32 kindIndex);

// [func.params] A declaration or definition that does not fit in 128 columns has this form.
//   "(" on its own line below the name.
//   One parameter per line.
//   ")" on its own line.
//   One that fits stays on one line.
//   Default arguments only in the declaration.
// Checked by: clang-format, codeformat (paren-own-line).
Color BlendColorsInLinearSpace
(
    const Color& sourceColor,
    const Color& destinationColor,
    float blendAmount,
    bool isPremultipliedAlpha = false,
    float gammaExponent = 2.2f,
    bool shouldClampToUnitRange = true
);

Color BlendColors(const Color& from, const Color& to, float amount);   // fits: one line

// [func.unused] An unused parameter or variable is marked with MARK_UNUSED(x) in the body.
//   Not (void)x, and not a removed name.
//   The definition is the same as in Source/Core/BasicTypes.h.
//   Standalone tools define the same line locally.
// Checked by: review.
#define MARK_UNUSED(x) static_cast<void>(x)
inline u32 NoOpHandler(u32 eventId, void* userData)
{
    MARK_UNUSED(eventId);
    MARK_UNUSED(userData);

    return 0;
}
// BAD ->  (void)eventId;

// [func.return] Return early to avoid nesting.
//   One blank line between functions (see CodingStandard.cpp).
// Checked by: clang-format (SeparateDefinitionBlocks).
inline u32 ClampedIndex(u32 index, u32 count)
{
    if (count == 0)
    {
        return 0;
    }

    if (index >= count)
    {
        return count - 1;
    }

    return index;
}
// BAD ->  if (count != 0) { if (index < count) { return index; } else { return count - 1; } } return 0;

// --------------------------------------------------------------------------------------------------------------------
// TEMPLATES, CONCEPTS, MACROS
// --------------------------------------------------------------------------------------------------------------------

// [template.layout] template<...> on its own line above the declaration.
//   The requires-clause on its own line.
// Checked by: clang-format.
template <class T>
    requires std::is_trivially_copyable_v<T>
struct Column
{
    T* m_Data = nullptr;
    u32 m_Size = 0;
};
// BAD ->  template <class T> requires std::is_trivially_copyable_v<T> struct Column { ... };

// [macro.rule] Prefer constexpr, inline and templates.
//   A macro is UPPER_SNAKE, with the prefix of its module (CORE_, PROFILE_, META_) or PRISMLAB_.
//   A macro wraps its arguments in parentheses.
//   A macro that is local to one file is #undef'ed.
//   Exceptions: MARK_UNUSED, assertions, logging.
// Checked by: review.
#define PRISMLAB_SQUARE(value) ((value) * (value))
inline u32 SquareExample(u32 value)
{
    return PRISMLAB_SQUARE(value + 1u);   // GOOD: the argument is parenthesised
}
#undef PRISMLAB_SQUARE
// BAD ->  #define SQUARE(x) x * x            (no prefix, no parentheses: SQUARE(a + 1) is wrong)
// BAD ->  #define TILE_SIZE 16               (use constexpr)

// [attr.meta] Reflection tags are comment lines directly above the declaration.
//   The forms are //[[meta::struct[...]]], //[[meta::enum[...]]] and //[[meta::property[...]]].
//   One property per line unless the combined line stays short.
//   Several property lines above one member add up.
//   The designators (.Name = value) are fields of meta::Struct, meta::Enum and meta::Property (Source/Reflect/MetaTags.h).
//   metagen emits a compile-time check per tag.
//   A misspelled designator or a value of the wrong type is a compile error in the generated file.
//   The designators can be written in any order.
//   The tag is a // comment, so every tool may ignore it.
//   The Code Formatter extension colours the tag name, designators and values.
//   Details and errors: Docs/Metagen/README.md. Design: Docs/Metagen/HOW_IT_WORKS.md.
//   The macro form (META_STRUCT / META_PROPERTY) keeps working.
// Checked by: metagen (designators and value types, at compile time), review.
//[[meta::struct[.Inspect = true]]]
struct Light
{
    //[[meta::property[.EditorOnly = true]]]
    //[[meta::property[.Serialize = true]]]
    //[[meta::property[.DebugName = "Intensity"]]]
    float m_Intensity = 1.0f;
    //[[meta::property[.Serialize = true, .EditorOnly = true, .DebugName = "Radius"]]]
    float m_Radius = 2.0f;
};
// BAD ->  [[meta::property(EditorOnly)]]   as a C++ attribute (MSVC C5030 and clang have no per-namespace switch)

// --------------------------------------------------------------------------------------------------------------------
// COMMENTS
// --------------------------------------------------------------------------------------------------------------------

// [comment.type] // comments only.
//   /* */ only to disable code temporarily, and then it is not committed.
//   A comment explains why, or what is not obvious.
//   A comment never repeats the code.
//   Keep comment lines within 128 columns.
// Checked by: review.
inline u32 WrapIndex(u32 index, u32 count)
{
    // GOOD: says why. count is never zero here: the caller checks it.
    return index % count;
}
// BAD ->  return index % count;   /* modulo */

// [comment.layout] A comment is one point per line.
//   A sentence never wraps onto the next line: split it into two short sentences.
//   At most eight lines stand together: put an empty comment line between groups, and a short label above each group.
//   No column-aligned tables inside comments: one item per line, written Label: value.
//   A rule starts with its id and one statement, then one detail per line.
//   The last line of a rule is Checked by: clang-format, codeformat or review.
//   GOOD and BAD example markers each sit on their own line.
//   GOOD ->  // Types, aliases and concepts: PascalCase.
//   GOOD ->  // Namespaces: lowercase.
//   BAD  ->  // types, aliases, concepts   PascalCase       namespaces  lowercase
//   BAD  ->  // bools read as a question: isVisible. A name is long enough to be understood
//   BAD  ->  // without its declaration.   (a column table, and a sentence wrapped onto the next line)
// Checked by: review.

// [comment.todo] TODO(ABC-12): ... with a task id.
//   No bare TODO.
// Checked by: review.
// TODO(ABC-12): replace the linear search once the table is sorted

// Entry point of the target PrismLabStyleExamples: runs the examples of both files and returns the number of failures.
int RunStyleExamples();
