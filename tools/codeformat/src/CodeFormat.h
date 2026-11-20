// CodeFormat.h - codeformat core: tokens in SoA arrays, one annotate pass, pass functions that emit edits, one emit pass.
//
// Data flow (all arrays, no per-token objects):
//   source text -> Lex -> TokenArray -> Annotate -> Annotation -> passes append to EditTable -> Emit -> new text
// A pass reads SourceText/TokenTable/StructureTable and appends edits; passes never modify text, so they cannot disturb each other.
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace codeformat
{
using u8 = std::uint8_t;
using u32 = std::uint32_t;

constexpr u32 INVALID_INDEX = 0xFFFFFFFFu;

enum class TokenType : u8
{
    IDENTIFIER,  // identifiers and keywords (also bytes >= 0x80)
    NUMBER,  // 1, 0x1F, 1'000, 1.5e+3f
    STRING,  // "..." and R"x(...)x" with any prefix
    CHARACTER,  // 'a'
    LINE_COMMENT,  // // ... up to the newline
    BLOCK_COMMENT,  // /* ... */, may span lines
    PREPROCESSOR,  // a whole directive including \-continuations
    PUNCTUATION,  // one punctuation byte per token
};

// A growable column of trivially-copyable values that is never zero-filled: the lexer writes each entry once.
template <class T>
struct Column
{
    std::unique_ptr<T[]> m_Data;
    std::size_t m_Capacity = 0;

    T& operator[](std::size_t i)
    {
        return m_Data[i];
    }
    const T& operator[](std::size_t i) const
    {
        return m_Data[i];
    }
    const T* begin() const
    {
        return m_Data.get();
    }
    // Grows to at least `wanted` entries, keeping the first `keep` entries.
    void Grow(std::size_t minimumCapacity, std::size_t keepCount = 0)
    {
        if (minimumCapacity > m_Capacity)
        {
            std::unique_ptr<T[]> bigger(new T[minimumCapacity]);
            std::copy_n(m_Data.get(), keepCount, bigger.get());
            m_Data = std::move(bigger);
            m_Capacity = minimumCapacity;
        }
    }
};

// Token arrays, one entry per token. Index i of every column describes token i.
struct TokenTable
{
    Column<TokenType> m_Types;
    Column<u32> m_Offsets;  // byte offset in the source
    Column<u32> m_Lengths;  // bytes
    Column<u32> m_Lines;  // 1-based line of the first byte
    Column<u32>
        m_EndLines;  // 1-based line of the last byte (differs from line for block comments, raw strings, directives)
    u32 m_Count = 0;

    u32 Count() const
    {
        return m_Count;
    }
    void Clear()
    {
        m_Count = 0;
    }
    // Makes room for `maxTokens` entries, keeping the first `count`. Capacity only grows, so a reused array allocates
    // once per size class.
    void Reserve(std::size_t maxTokens)
    {
        m_Types.Grow(maxTokens, m_Count);
        m_Offsets.Grow(maxTokens, m_Count);
        m_Lengths.Grow(maxTokens, m_Count);
        m_Lines.Grow(maxTokens, m_Count);
        m_EndLines.Grow(maxTokens, m_Count);
    }
};

// What the annotate pass learned. Index i describes token i.
struct StructureTable
{
    enum BraceType : u8
    {
        BRACE_NONE = 0,
        BRACE_BLOCK,  // function/namespace/class/control body
        BRACE_LIST,  // braced initializer list
        BRACE_ENUM,  // enum body (wants a trailing comma like a list)
    };

    std::vector<u32> m_PartnerTokens;  // partner token of ( ) [ ] { }, or NONE
    std::vector<u8> m_BraceTypes;  // BraceType for '{' tokens

    void Clear();
};

struct SourceText
{
    std::string_view m_Text;
    std::string_view m_LineEnding;  // "\n" or "\r\n", detected from the first line break
};

// Edits: replace [offset, offset + remove) with the text pool slice. Sorted by offset on emit.
struct EditTable
{
    std::vector<u32> offset;
    std::vector<u32> m_RemoveLengths;
    std::vector<u32> line;  // line the edit belongs to, used by --lines
    std::vector<u32> m_TextOffsets;  // slice of textPool
    std::vector<u32> m_TextLengths;
    std::string m_TextPool;

    u32 Count() const
    {
        return static_cast<u32>(offset.size());
    }
    void Add(u32 at, u32 removeBytes, u32 atLine, std::string_view text);
    void Clear();
};

// Reusable scratch so repeated formatting (editor on-type) allocates nothing after the first call.
struct LocalQueryMemo
{
    std::vector<u32> m_OpenBraces;  // '{' token indexes already classified in this run
    std::vector<u8> m_BraceTypes;
};

struct Workspace
{
    TokenTable tokens;
    StructureTable m_Structure;
    EditTable m_Edits;
    std::vector<u32> m_BracketStack;  // scratch: open brackets while matching
    std::vector<u32> m_BraceFrames;  // scratch: saved statement state per open brace
    std::vector<u32> m_EditOrder;  // scratch: edit order
    LocalQueryMemo m_LocalMemo;  // scratch: local query memo
};

struct LineRange
{
    u32 first = 1;
    u32 last = INVALID_INDEX;  // inclusive
};

struct FormatOptions
{
    bool m_ParenOwnLine = true;
    bool m_TrailingComma = true;
    // Passes of the coding standard that clang-format cannot express; off until a .codeformat file or --passes enables them.
    bool m_BraceOwnLine = false;
    bool m_ExpandInitializer = false;
    bool m_BlankBetweenBlocks = false;
    bool m_MoveAnonymousNamespace = false;
    u32 m_ExpandMinFieldCount =
        3;  // a designated initializer with this many fields (or a nested list) becomes multi-line
    u32 matrixSize = 4;  // N x N lists of plain values are written one row per line
    bool forceFullAnnotate =
        false;  // tests: range runs normally use the local query instead of annotating the whole file
    // Edits are applied only when their line is inside one of the ranges; empty means the whole file.
    std::vector<LineRange> ranges;
};

// Tokens a pass has to visit: [first, last). Whole file unless --lines narrows it.
struct TokenRange
{
    u32 first = 0;
    u32 last = INVALID_INDEX;  // exclusive; NONE means Count()
};

// How a pass asks about structure: partner bracket of a token and the kind of a '{'. Two implementations: the full
// annotation arrays (whole-file runs) and a local one that scans only around the asked token (range runs, no annotate).
struct StructureQuery
{
    u32 (*match)(const StructureQuery&, u32 token);
    u8 (*braceType)(const StructureQuery&, u32 open);
    const SourceText* source = nullptr;
    const TokenTable* tokens = nullptr;
    const StructureTable* annotation = nullptr;  // full implementation
    void* scratch = nullptr;  // local implementation

    u32 FindPartnerBracket(u32 token) const
    {
        return match(*this, token);
    }
    u8 GetBraceType(u32 open) const
    {
        return braceType(*this, open);
    }
};

StructureQuery MakeFullQuery(const SourceText& source, const TokenTable& tokens, const StructureTable& annotation);
StructureQuery MakeLocalQuery(const SourceText& source, const TokenTable& tokens, LocalQueryMemo& scratch);

struct PassInfo
{
    const char* m_Name;
    const char* m_Summary;
    bool FormatOptions::* m_EnabledFlag;
    void (*run)(const SourceText&, const TokenTable&, const StructureQuery&, TokenRange, EditTable&, const FormatOptions&);
};

std::size_t PassCount();
const PassInfo& PassAt(std::size_t index);

void Tokenize(std::string_view text, TokenTable& out);
// Lexes from `startOffset` (a token boundary) appending to `out`; after each token `stop` may end the run (returns true).
bool TokenizeFrom
(
    std::string_view text,
    u32 startOffset,
    u32 startLine,
    bool atLineStart,
    TokenTable& out,
    bool (*stop)(void* context, const TokenTable& tokens, u32 index),
    void* context
);
void AnalyzeStructure(const SourceText& source, const TokenTable& tokens, StructureTable& out, Workspace& workspace);
void ApplyEdits
(
    const SourceText& source,
    const EditTable& edits,
    const FormatOptions& options,
    Workspace& work,
    std::string& out
);

// Passes (pass.cpp-style free functions, registered in the table in CodeFormat.cpp).
void ParenOwnLinePass
(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
);
void TrailingCommaPass
(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
);
void BraceOwnLinePass
(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
);
void ExpandInitializerPass
(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
);
void BlankBetweenBlocksPass
(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
);

void MoveAnonymousNamespacePass
(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
);

// A document kept between requests (editor server): tokens survive edits, so a small edit re-lexes only the damaged
// tokens, and range formatting scans only around the requested lines. Text offsets are bytes.
struct Document
{
    std::string text;
    TokenTable tokens;
    TokenTable scratch;  // tokens lexed for the damaged region of an edit
    u32 m_Version = 0;

    void SetText(std::string newText);
    // Replaces [offset, offset + removeLength) with `insert` and repairs the tokens.
    void ApplyEdit(u32 offset, u32 removeLength, std::string_view insert);
    // Edits (against the current text) that formatting lines [options.ranges] would make; uses the local query.
    void FormatRange(const FormatOptions& options, Workspace& work, EditTable& edits) const;
};

TokenRange TokenRangeForLines(const TokenTable& tokens, const FormatOptions& options);

// Formats text; returns true when the output differs from the input. `out` is overwritten.
bool Format(std::string_view text, const FormatOptions& options, Workspace& work, std::string& out);

}  // namespace codeformat
