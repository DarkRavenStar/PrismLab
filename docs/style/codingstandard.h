// clang-format off
// ====================================================================================================================
// docs/style/codingstandard.h - PrismLab coding standard, part 1: declarations (headers)
//
// HOW TO READ
//   Organised like the Splash Damage C++/Unreal coding standard (https://github.com/splash-damage/coding-standards,
//   SplashDamageCodingStandard.h and .cpp, BSD-3-Clause): the standard is live source that compiles; every rule has a
//   bracketed dotted id such as [naming.member] in a // comment, a one-line statement, then the code it governs, with
//   BAD ->  / GOOD -> markers. Only that organisation is copied; every rule here is ours.
//   Split: this file holds what belongs in headers (names, types, enums, structs, templates, macros);
//   codingstandard.cpp holds what belongs in .cpp files (layout of statements, calls, initializers, control flow).
//   Cases that only differ in taste are marked [allowed variation]: both are legal, the author chooses.
//
// HOW TO ANSWER
//
// WHO ENFORCES WHAT   (tag after each rule)
//   [cf]  clang-format with the proposed .clang-format (tools/style/proposed/.clang-format)
//   [cfm] codeformat (tools/codeformat): what clang-format cannot express
//   [rev] review only (no tool yet)
// ====================================================================================================================

#pragma once

#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>
#include <type_traits>

// [basic.layout] 4 spaces, never tabs. Allman braces. 120 columns. LF line ends, UTF-8, one final newline. [cf]
//   Ruler (this line is exactly 120 wide):
// ------------------------------------------------------------------------------------------------------------------

// [basic.language] US English in names and comments. Names are full, widely known words: Token not Tok,
//   m_DrawList not m_Dl, UIElementColors not Role, Index not Idx, Count not Cnt. Accepted short forms are the ones
//   every C++ programmer reads aloud as a word: id, min, max, ptr in a type name, ui, gpu, cpu, rgb, rgba, uv, aabb. [rev]

// [basic.types] Fixed-width aliases are used for sized data; plain int/float/bool where the size does not matter. [rev]
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;

// --------------------------------------------------------------------------------------------------------------------
// FILES AND HEADERS
// --------------------------------------------------------------------------------------------------------------------

// [file.name] File names are PascalCase and name what they hold: HandlePool.h, TextureCache.cpp, ThemeColors.h.
//   One header and its .cpp share the stem. Folders are lowercase (render, editor, material). BAD -> handle_pool.h [rev]

// [file.layout] include/ and src/ are merged: a module is one folder holding its headers and sources side by side
//   (render/TextureCache.h, render/TextureCache.cpp). Tests and benchmarks live in tests/ and bench/ below it. [rev]

// [file.header] Every file starts with a short header: the path and a one-line summary. The long form lives in
//   the generated annotated copy (codeformat annotate, //> lines), never in the source. [cfm check, later]

// [header.guard] #pragma once, first line after the file header. No include guards. [rev]

// [header.incl.order] Include groups, a blank line between groups, each group sorted: 1. the file's own header (in a
//   .cpp), 2. standard library <lowercase>, 3. other <...> libraries, 4. project "..." headers. [cf]
//   GOOD ->  #include "TextureCache.h"        (in TextureCache.cpp only)
//            <blank>
//            #include <cstdint>
//            #include <vector>
//            <blank>
//            #include <SDL3/SDL.h>
//            <blank>
//            #include "core/HandlePool.h"
//            #include "render/Texture.h"

// [header.iwyu] A header includes what it uses and forward-declares what it only points to; never relies on another
//   header's includes. [rev]
namespace gfx
{
    struct Device;   // GOOD: only a reference is used below
    struct Texture;
}

// --------------------------------------------------------------------------------------------------------------------
// NAMES
// --------------------------------------------------------------------------------------------------------------------

// [naming.table]
//   what                          form                       example
//   types, aliases, concepts      PascalCase                 TextureDesc, HandlePool
//   namespaces                    lowercase                  render, editor
//   functions                     PascalCase                 AddNode, SocketColor
//   systems (a function that runs over a table once per tick)  PascalCase ending in System   AgeSystem, ClearSystem
//   parameters, locals            camelCase                  nodeCount, kindIndex
//   data members                  m_PascalCase               m_Base, m_Capacity       (descriptor fields too)
//   constants, enum values        UPPER_SNAKE                MAX_NODES, STAGE_STRUCTURE
//   macros                        UPPER_SNAKE with PRISMLAB_ prefix   PRISMLAB_ASSERT
//   template parameters           PascalCase, T for the single obvious one
//   bool                          reads as a question: isVisible, hasChildren, canMerge
//   Name length: as long as it takes to be understood without the declaration. [rev]

// [naming.member] Data members use the m_ prefix so a member, a local and a parameter can be told apart at a glance.
//   Tools must also work on code that does not use the prefix. [rev]
struct Cursor
{
    u32 m_Row = 0;
    u32 m_Column = 0;
};

// [naming.system] A function used as a system ends in System. BAD -> void Age(...) ; GOOD -> void AgeSystem(...) [rev]
struct ParticleTable;
void AgeSystem(ParticleTable& particles, float deltaSeconds);
void ClearSystem(ParticleTable& particles);

// [naming.full] BAD -> struct Tok { u32 m_Dl; };   GOOD -> struct Token { u32 m_DrawList; };
//   BAD -> enum class Role   GOOD -> enum class UIElementColors   (name the thing, not the role you gave it today) [rev]

// --------------------------------------------------------------------------------------------------------------------
// NAMESPACES
// --------------------------------------------------------------------------------------------------------------------

// [namespace.indent] Everything inside a namespace is indented one level, including nested namespaces. The closing
//   brace repeats the name in a comment. [cf NamespaceIndentation: All]
//   (C++17 nested form `namespace render::detail` is fine for a namespace that holds only one inner namespace.)
namespace render
{
    namespace detail
    {
        constexpr u32 MAX_BATCHES = 64;
    }  // namespace detail

    u32 BatchCount();
}  // namespace render

// [namespace.using] No using-directives in headers. A using-declaration or alias is fine inside a function or a .cpp. [rev]

// --------------------------------------------------------------------------------------------------------------------
// ENUMS
// --------------------------------------------------------------------------------------------------------------------

// [enum.layout] An enum is never on one line: one value per line, trailing comma, explicit underlying type,
//   enum class unless the values are meant to be used as plain integers. UPPER_SNAKE values. [cf]
//   BAD ->  enum class Filter : u8 { NEAREST, LINEAR };
enum class Filter : u8
{
    NEAREST,
    LINEAR,
    CUBIC,
};

// [enum.bits] A bit-flag enum spells the shift in each value and gets operators from one helper template. [cf]
enum class StageFlags : u8
{
    NONE = 0,
    STRUCTURE = 1 << 0,
    SIMULATION = 1 << 1,
    RENDER = 1 << 2,
};

// [enum.count] A count or sentinel value is named COUNT and is not a real value. [rev]
enum class Stage : u8
{
    STRUCTURE,
    SIMULATION,
    RENDER,
    COUNT,
};

// --------------------------------------------------------------------------------------------------------------------
// STRUCTS AND CLASSES  (data-oriented design first)
// --------------------------------------------------------------------------------------------------------------------

// [struct.dod] Data is a plain struct with public members and no constructor; behaviour is a free function that
//   takes the struct. A class with private state is used only when an invariant has to be protected. [rev]
struct TextureDesc
{
    const char* m_DebugName = "";
    u32 m_Width = 1;
    u32 m_Height = 1;
    u32 m_MipCount = 1;
    Filter m_Filter = Filter::LINEAR;
    bool m_RenderTarget = false;
};

// [struct.order] Members in this order: 1. identity (names, ids), 2. sizes and counts, 3. the data itself,
//   4. flags last. Largest alignment first inside each group to avoid padding. A designated initializer must follow
//   this declaration order, so changing it is a codemod, not a hand edit. [rev, codemod]

// [struct.align] Member names are not column-aligned in declarations. [allowed variation: aligned columns, if the author wants them] [cf]

// [struct.access] public: first, then private:; one access label per block, indented as the class body (AccessModifierOffset -4,
//   i.e. flush with the class keyword). A blank line before a label. [cf]
class HandlePool
{
public:
    u32 Create();
    void Destroy(u32 handle);

private:
    u32 m_Count = 0;
    u32 m_Capacity = 0;
};

// [struct.getter] Getters/setters only when they do logic worth containing in the class. BAD -> u32 Count() const { return m_Count; }
//   on a plain data struct. One-line and multi-line bodies are both allowed. [rev]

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

private:
    const u32* m_Begin;
    const u32* m_End;
};

// [class.virtual] Virtual functions only at real extension points; override is written, virtual is not repeated. [rev]

// [class.copy] Rule of zero. If a type owns a resource it deletes copy and defaults move explicitly. [rev]

// --------------------------------------------------------------------------------------------------------------------
// COLOURS AND NUMBERS
// --------------------------------------------------------------------------------------------------------------------

// [color.float] Colours are float RGBA in 0..1, written as four floats with the f suffix, never hex.
//   Hex only where the number is not a colour but an unavoidable constant (a hash, a magic number of a file format).
//   BAD ->  constexpr u32 RED = 0xFF0000FF;     GOOD ->  see ThemeColors below [rev]
struct Color
{
    float m_R = 0.0f;
    float m_G = 0.0f;
    float m_B = 0.0f;
    float m_A = 1.0f;
};
namespace theme
{
    inline constexpr Color RED = { 1.0f, 0.0f, 0.0f, 1.0f };
    inline constexpr Color PANEL_BACKGROUND = { 0.12f, 0.12f, 0.14f, 1.0f };
    inline constexpr u64 FNV_OFFSET_BASIS = 0xcbf29ce484222325ull; // hex is fine: a hash constant
}  // namespace theme

// [number.literal] Literals say their type: 1.0f, 2u, 0.5, 8ull. Named constants for anything that is not 0, 1, -1,
//   2 in an obvious formula. [rev]

// [matrix.rows] A matrix is written as rows, one row per line: a 4x4 is four lines of four values. [cfm: trailing-comma rows]
//   clang-format would bin-pack the values; the trailing comma and a // after each row keep the rows.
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

// --------------------------------------------------------------------------------------------------------------------
// FUNCTIONS (declarations)
// --------------------------------------------------------------------------------------------------------------------

// [func.free] Free function where it reads cleanly, namespace where it groups. Functions that change a table
//   take it by reference as the first argument; results come back as values or as explicit error values, no exceptions. [rev]
struct NodeTable;
u32 AddNode(NodeTable& nodes, u32 kindIndex);

// [func.params] Declaration of many parameters: bracket opens on the name line, one parameter per line, bracket on its own
//   line (BlockIndent). Default arguments only in the declaration. [cf]
Color BlendColors(
    const Color& from,
    const Color& to,
    float amount,
    bool premultiplied = false
);

// [func.unused] An unused parameter is marked with MARK_UNUSED(x) in the body, not (void)x and not a removed name. [rev]
#define MARK_UNUSED(x) static_cast<void>(x) // as engine/core/types.h; standalone tools define the same line locally

// [func.return] Return early to avoid nesting; one blank line between functions (see codingstandard.cpp). [cf SeparateDefinitionBlocks]

// --------------------------------------------------------------------------------------------------------------------
// TEMPLATES, CONCEPTS, MACROS
// --------------------------------------------------------------------------------------------------------------------

// [template.layout] template<...> on its own line above the declaration; requires-clause on its own line. [cf]
template <class T>
    requires std::is_trivially_copyable_v<T>
struct Column
{
    T* m_Data = nullptr;
    u32 m_Size = 0;
};

// [macro.rule] Prefer constexpr, inline and templates. A macro is UPPER_SNAKE, prefixed PRISMLAB_, wraps its arguments
//   in parentheses, and is #undef'ed when local to one file. Exceptions: MARK_UNUSED, assertions, logging. [rev]

// [attr.meta] Reflection tags are comment lines directly above the declaration; one property per line unless the
//   line stays short. The tag is a //-comment so tools may ignore it. [rev]
struct Light
{
    //[[meta::property[.EditorOnly = true]]]
    //[[meta::property[.Slider(0.0f, 1.0f, 0.1f)]]]
    float m_Intensity = 1.0f;
};

// --------------------------------------------------------------------------------------------------------------------
// COMMENTS
// --------------------------------------------------------------------------------------------------------------------

// [comment.type] // comments only; /* */ only to disable code temporarily (and then not committed). A comment explains
//   why, or what is not obvious; it never repeats the code. Keep comment lines within 120 columns. [rev]

// [comment.todo] TODO(name): ... with an owner, or a row in the task list. No bare TODO. [rev]
