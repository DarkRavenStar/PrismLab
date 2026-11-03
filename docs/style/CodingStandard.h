// clang-format off
// ====================================================================================================================
// docs/style/CodingStandard.h - PrismLab coding standard, part 1: declarations (headers)
//
// HOW TO READ
//   Organised like the Splash Damage C++/Unreal coding standard (https://github.com/splash-damage/coding-standards,
//   SplashDamageCodingStandard.h and .cpp, BSD-3-Clause): the standard is live source that compiles; every rule has a
//   bracketed dotted id such as [naming.member] in a // comment, a one-line statement, then REAL C++ that shows the
//   rule, and the wrong form as commented-out code marked  BAD ->  (the right form is marked GOOD ->). Only that
//   organisation is copied; every rule here is ours.
//   Split: this file holds what belongs in headers (names, types, enums, structs, templates, macros);
//   CodingStandard.cpp holds what belongs in .cpp files (layout of statements, calls, initializers, control flow).
//   Both are compiled by the target prismlab_style_examples (docs/style/CMakeLists.txt), so the examples stay valid.
//   Cases that only differ in taste are marked [allowed variation]: both are legal, the author chooses.
//
// HOW TO ANSWER
//
// WHO ENFORCES WHAT   (tag after each rule)
//   [cf]  clang-format with the proposed .clang-format (tools/style/proposed/.clang-format)
//   [cfm] codeformat (tools/codeformat): what clang-format cannot express (rules in tools/style/proposed/.codeformat)
//   [rev] review only (no tool yet)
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

// [basic.layout] 4 spaces, never tabs. Allman braces. 120 columns. LF line ends, UTF-8, one final newline. [cf]
//   The limit is a named constant here only to show the ruler; the next line is exactly 120 wide:
inline constexpr u32 COLUMN_LIMIT = 120;
// ------------------------------------------------------------------------------------------------------------------
inline u32 ClampToColumnLimit(u32 column)
{
    if (column > COLUMN_LIMIT)
    {
        return COLUMN_LIMIT;
    }
    return column;
}

// [basic.language] US English in names and comments. Names are full, widely known words; the accepted short forms are the
//   ones every C++ programmer reads aloud as a word: id, min, max, ui, gpu, cpu, rgb, rgba, uv, aabb. [rev]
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

// [file.name] File names are PascalCase and name what they hold; this folder's own example is StyleExampleTypes.h, included
//   below. One header and its .cpp share the stem (HandlePool.h / HandlePool.cpp). Folders are lowercase.
//   GOOD ->  #include "StyleExampleTypes.h"      (core/HandlePool.h, render/TextureCache.cpp, editor/ThemeColors.h)
//   BAD  ->  #include "style_example_types.h"    (HandlePool.h, types.h)

// [file.layout] include/ and src/ are merged: a module is one folder holding its headers and sources side by side
//   (render/TextureCache.h, render/TextureCache.cpp). Tests and benchmarks live in tests/ and bench/ below it. [rev]

// [file.header] The first line of a file is a comment with its path and a one-line summary ; see the first line of
//   StyleExampleTypes.h. The long form lives in the generated annotated copy (codeformat annotate, //> lines). [cfm check, later]

// [header.guard] #pragma once, directly after the file header. No include guards. [rev]
//   GOOD ->  #pragma once
//   BAD  ->  #ifndef PRISMLAB_CODING_STANDARD_H / #define PRISMLAB_CODING_STANDARD_H / #endif

// [header.incl.order] Include groups, a blank line between groups, each group sorted: 1. the file's own header (in a .cpp),
//   2. standard library <lowercase>, 3. other <...> libraries, 4. project "..." headers. The block at the top of this file
//   (std, then project) and the one in CodingStandard.cpp (own header, std, project) are the example. [cf]

// [header.iwyu] A header includes what it uses and forward-declares what it only points to; it never relies on another
//   header's includes. [rev]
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

// [naming.table] Every kind of name, once:
//   types, aliases, concepts   PascalCase       namespaces  lowercase        functions   PascalCase
//   systems                    PascalCase + System
//   parameters, locals         camelCase        data members  m_PascalCase   constants, enum values  UPPER_SNAKE
//   macros                     UPPER_SNAKE with a PRISMLAB_ prefix           template parameters  PascalCase (T for the one obvious type)
//   bools                      read as a question: isVisible, hasChildren, canMerge. Name length: long enough to be understood
//   without its declaration. [rev]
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

// [naming.member] Data members use the m_ prefix so a member, a local and a parameter can be told apart at a glance.
//   Descriptor structs use it too (.m_Width = 2048). Tools also work on code that does not use the prefix (member prefix). [rev]
struct Cursor
{
    u32 m_Row = 0;
    u32 m_Column = 0;
};
inline u32 CursorOffset(const Cursor& cursor, u32 columnsPerRow)
{
    return cursor.m_Row * columnsPerRow + cursor.m_Column;   // a member is recognisable inside a function body
}
// BAD ->  struct Cursor { u32 row; u32 col; };

// [naming.system] A function used as a system (runs over a table once per tick) ends in System. [rev]
struct ParticleTable;
namespace render
{
    void AgeSystem(ParticleTable& particles, float deltaSeconds);
    void ClearSystem(ParticleTable& particles);
}  // namespace render
// BAD ->  void Age(ParticleTable& particles, float deltaSeconds);      void ParticleClear(ParticleTable&);

// [naming.full] Name the thing, not the role you gave it today. [rev]
enum class UiColor : u8
{
    BACKGROUND,
    TEXT,
    BORDER,
};
// BAD ->  enum class Role : u8 { BG, TXT, BRD };

// --------------------------------------------------------------------------------------------------------------------
// NAMESPACES
// --------------------------------------------------------------------------------------------------------------------

// [namespace.indent] Everything inside a namespace is indented one level, including nested namespaces. The closing
//   brace repeats the name in a comment. [cf NamespaceIndentation: All]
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

// [namespace.using] No using-directive in a header. A using-declaration or alias is fine inside a function or in a .cpp. [rev]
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

// [enum.layout] An enum is never on one line: one value per line, trailing comma, explicit underlying type, enum class unless
//   the values are meant to be used as plain integers. UPPER_SNAKE values. [cf AllowShortEnumsOnASingleLine: false + cfm trailing-comma]
enum class Filter : u8
{
    NEAREST,
    LINEAR,
    CUBIC,
};
// BAD ->  enum class Filter : u8 { NEAREST, LINEAR };
// BAD ->  enum Filter { nearest, linear }

// [enum.bits] A bit-flag enum spells the shift in each value; one helper template gives it the bit operators. [rev]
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

// [enum.count] A count or sentinel value is named STRING_COUNT and is not a real value. [rev]
enum class Stage : u8
{
    STRUCTURE,
    SIMULATION,
    RENDER,
    STRING_COUNT,
};
inline constexpr u32 STAGE_COUNT = static_cast<u32>(Stage::STRING_COUNT);

// --------------------------------------------------------------------------------------------------------------------
// STRUCTS AND CLASSES  (data-oriented design first)
// --------------------------------------------------------------------------------------------------------------------

// [struct.dod] Data is a plain struct with public members and no constructor; behaviour is a free function that takes the
//   struct. A class with private state is used only when an invariant has to be protected. [rev]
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

// [struct.order] Members in this order: 1. identity (names, ids), 2. sizes and counts, 3. the data itself, 4. flags last.
//   Largest alignment first inside each group to avoid padding. A designated initializer must follow this declaration order
//   (field order), so changing it is a codemod, not a hand edit. TextureDesc above is the example: name, sizes, filter, flag. [rev, codemod]

// [struct.align] Member names are not column-aligned in declarations. [allowed variation: aligned columns, if the author wants them] [cf]
struct AlignedVariation
{
    u32       m_Width = 0;
    float     m_Scale = 1.0f;
    const char* m_Label = "";
};

// [struct.access] public: first, then private:; one access label per block, flush with the class keyword; a blank line before a label. [cf]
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

// [struct.getter] A getter exists only when it does logic worth containing in the class (short functions). One-line and multi-line bodies
//   are both allowed. [rev]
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

// [class.ctor.init] Constructor initializer lists: colon and commas lead, one initializer per line, in member declaration
//   order. Prefer no constructor (aggregate + designated initializers). [cf BreakConstructorInitializers: BeforeComma]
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

// [class.virtual] Virtual functions only at real extension points; the override is written with `override`, `virtual` is not
//   repeated; the base has a virtual destructor. [rev]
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

// [class.copy] Rule of zero. A type that owns a resource deletes copy and defaults move explicitly. [rev]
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

// [color.float] Colours are float RGBA in 0..1, written as four floats with the f suffix, never hex. Hex only where the number
//   is not a colour but an unavoidable constant (a hash, a file-format magic number). [rev]
namespace theme
{
    inline constexpr Color RED = { 1.0f, 0.0f, 0.0f, 1.0f };
    inline constexpr Color PANEL_BACKGROUND = { 0.12f, 0.12f, 0.14f, 1.0f };
    inline constexpr u64 FNV_OFFSET_BASIS = 0xcbf29ce484222325ull;  // hex is fine: a hash constant
}  // namespace theme
// BAD ->  constexpr u32 RED = 0xFF0000FF;

// [number.literal] Literals say their type: 1.0f, 2u, 0.5, 8ull. Named constants for anything that is not 0, 1, -1 or 2 in an
//   obvious formula. [rev]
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

// [matrix.rows] A matrix is written as rows, one row per line: a 4x4 is four lines of four values. [cfm expand-initializer; the
//   trailing commas keep the rows under clang-format]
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

// [func.free] Free function where it reads cleanly, namespace where it groups (function naming). Functions that change a table take it
//   by reference as the first argument; results come back as values or as explicit error values, no exceptions. [rev]
struct NodeTable;
u32 AddNode(NodeTable& nodes, u32 kindIndex);

// [func.params] A declaration that does not fit in 120 columns: "(" on its own line below the name, one parameter per line,
//   ")" on its own line (form); one that fits stays on one line. Default arguments only in the declaration. [cf + cfm paren-own-line]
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

// [func.unused] An unused parameter or variable is marked with MARK_UNUSED(x) in the body, not (void)x and not a removed name.
//   Same definition as engine/core/BasicTypes.h; standalone tools define the same line locally. [rev]
#define MARK_UNUSED(x) static_cast<void>(x)
inline u32 NoOpHandler(u32 eventId, void* userData)
{
    MARK_UNUSED(eventId);
    MARK_UNUSED(userData);
    return 0;
}
// BAD ->  (void)eventId;

// [func.return] Return early to avoid nesting; one blank line between functions (see CodingStandard.cpp). [cf SeparateDefinitionBlocks]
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

// [template.layout] template<...> on its own line above the declaration; the requires-clause on its own line. [cf]
template <class T>
    requires std::is_trivially_copyable_v<T>
struct Column
{
    T* m_Data = nullptr;
    u32 m_Size = 0;
};
// BAD ->  template <class T> requires std::is_trivially_copyable_v<T> struct Column { ... };

// [macro.rule] Prefer constexpr, inline and templates. A macro is UPPER_SNAKE, prefixed PRISMLAB_, wraps its arguments in
//   parentheses, and is #undef'ed when local to one file. Exceptions: MARK_UNUSED, assertions, logging. [rev]
#define PRISMLAB_SQUARE(value) ((value) * (value))
inline u32 SquareExample(u32 value)
{
    return PRISMLAB_SQUARE(value + 1u);   // GOOD: the argument is parenthesised
}
#undef PRISMLAB_SQUARE
// BAD ->  #define SQUARE(x) x * x            (no prefix, no parentheses: SQUARE(a + 1) is wrong)
// BAD ->  #define TILE_SIZE 16               (use constexpr)

// [attr.meta] Reflection tags are comment lines directly above the declaration; one property per line unless the line stays
//   short (see tools/metagen/DESIGN.md). The tag is a //-comment, so every tool may ignore it. [rev]
struct Light
{
    //[[meta::property[.EditorOnly = true]]]
    //[[meta::property[.Slider(0.0f, 1.0f, 0.1f)]]]
    float m_Intensity = 1.0f;
};
// BAD ->  [[meta::property(EditorOnly)]]   as a C++ attribute (MSVC C5030 and clang have no per-namespace switch)

// --------------------------------------------------------------------------------------------------------------------
// COMMENTS
// --------------------------------------------------------------------------------------------------------------------

// [comment.type] // comments only; /* */ only to disable code temporarily (and then not committed). A comment explains why, or
//   what is not obvious; it never repeats the code. Keep comment lines within 120 columns. [rev]
inline u32 WrapIndex(u32 index, u32 count)
{
    // GOOD: says why. count is never zero here: the caller checks it.
    return index % count;
}
// BAD ->  return index % count;   /* modulo */

// [comment.todo] TODO(name): ... with an owner, or a row in the task list. No bare TODO. [rev]
// TODO(owner): replace the linear search once the table is sorted

// Entry point of the target prismlab_style_examples: runs the examples of both files and returns the number of failures.
int RunStyleExamples();
