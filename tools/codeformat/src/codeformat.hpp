// codeformat.hpp - codeformat core: tokens in SoA arrays, one annotate pass, pass functions that emit edits, one emit pass.
//
// Data flow (all arrays, no per-token objects):
//   source text -> Lex -> TokenArray -> Annotate -> Annotation -> passes append to EditArray -> Emit -> new text
// A pass reads Source/TokenArray/Annotation and appends edits; passes never modify text, so they cannot disturb each other.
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

constexpr u32 NONE = 0xFFFFFFFFu;

enum class Kind : u8
{
    Identifier,  // identifiers and keywords (also bytes >= 0x80)
    Number,  // 1, 0x1F, 1'000, 1.5e+3f
    String,  // "..." and R"x(...)x" with any prefix
    Char,  // 'a'
    LineComment,  // // ... up to the newline
    BlockComment,  // /* ... */, may span lines
    Preproc,  // a whole directive including \-continuations
    Punct,  // one punctuation byte per token
};

// A growable column of trivially-copyable values that is never zero-filled: the lexer writes each entry once.
template <class T>
struct Column
{
    std::unique_ptr<T[]> data;
    std::size_t capacity = 0;

    T& operator[](std::size_t i)
    {
        return data[i];
    }
    const T& operator[](std::size_t i) const
    {
        return data[i];
    }
    const T* begin() const
    {
        return data.get();
    }
    // Grows to at least `wanted` entries, keeping the first `keep` entries.
    void Grow(std::size_t wanted, std::size_t keep = 0)
    {
        if (wanted > capacity)
        {
            std::unique_ptr<T[]> bigger(new T[wanted]);
            std::copy_n(data.get(), keep, bigger.get());
            data = std::move(bigger);
            capacity = wanted;
        }
    }
};

// Token arrays, one entry per token. Index i of every column describes token i.
struct TokenArray
{
    Column<Kind> kind;
    Column<u32> offset;  // byte offset in the source
    Column<u32> length;  // bytes
    Column<u32> line;  // 1-based line of the first byte
    Column<u32>
        endLine;  // 1-based line of the last byte (differs from line for block comments, raw strings, directives)
    u32 count = 0;

    u32 Count() const
    {
        return count;
    }
    void Clear()
    {
        count = 0;
    }
    // Makes room for `maxTokens` entries, keeping the first `count`. Capacity only grows, so a reused array allocates
    // once per size class.
    void Reserve(std::size_t maxTokens)
    {
        kind.Grow(maxTokens, count);
        offset.Grow(maxTokens, count);
        length.Grow(maxTokens, count);
        line.Grow(maxTokens, count);
        endLine.Grow(maxTokens, count);
    }
};

// What the annotate pass learned. Index i describes token i.
struct Annotation
{
    enum BraceKind : u8
    {
        BRACE_NONE = 0,
        BRACE_BLOCK,  // function/namespace/class/control body
        BRACE_LIST,  // braced initializer list
        BRACE_ENUM,  // enum body (wants a trailing comma like a list)
    };

    std::vector<u32> match;  // partner token of ( ) [ ] { }, or NONE
    std::vector<u8> braceKind;  // BraceKind for '{' tokens

    void Clear();
};

struct Source
{
    std::string_view text;
    std::string_view eol;  // "\n" or "\r\n", detected from the first line break
};

// Edits: replace [offset, offset + remove) with the text pool slice. Sorted by offset on emit.
struct EditArray
{
    std::vector<u32> offset;
    std::vector<u32> remove;
    std::vector<u32> line;  // line the edit belongs to, used by --lines
    std::vector<u32> textBegin;  // slice of textPool
    std::vector<u32> textLength;
    std::string textPool;

    u32 Count() const
    {
        return static_cast<u32>(offset.size());
    }
    void Add(u32 at, u32 removeBytes, u32 atLine, std::string_view text);
    void Clear();
};

// Reusable scratch so repeated formatting (editor on-type) allocates nothing after the first call.
struct LocalScratch
{
    std::vector<u32> memoOpen;  // '{' token indexes already classified in this run
    std::vector<u8> memoKind;
};

struct Workspace
{
    TokenArray tokens;
    Annotation annotation;
    EditArray edits;
    std::vector<u32> stack;  // scratch: open brackets while matching
    std::vector<u32> frames;  // scratch: saved statement state per open brace
    std::vector<u32> order;  // scratch: edit order
    LocalScratch local;  // scratch: local query memo
};

struct LineRange
{
    u32 first = 1;
    u32 last = NONE;  // inclusive
};

struct Options
{
    bool parenOwnLine = true;
    bool trailingComma = true;
    // Passes of the coding standard that clang-format cannot express; off until a .codeformat file or --passes enables them.
    bool braceOwnLine = false;
    bool expandInitializer = false;
    bool blankBetweenBlocks = false;
    u32 expandMinFields = 3;  // a designated initializer with this many fields (or a nested list) becomes multi-line
    u32 matrixSize = 4;  // N x N lists of plain values are written one row per line
    bool forceFullAnnotate =
        false;  // tests: range runs normally use the local query instead of annotating the whole file
    // Edits are applied only when their line is inside one of the ranges; empty means the whole file.
    std::vector<LineRange> ranges;
};

// Tokens a pass has to visit: [first, last). Whole file unless --lines narrows it.
struct TokenScope
{
    u32 first = 0;
    u32 last = NONE;  // exclusive; NONE means Count()
};

// How a pass asks about structure: partner bracket of a token and the kind of a '{'. Two implementations: the full
// annotation arrays (whole-file runs) and a local one that scans only around the asked token (range runs, no annotate).
struct Query
{
    u32 (*match)(const Query&, u32 token);
    u8 (*braceKind)(const Query&, u32 open);
    const Source* source = nullptr;
    const TokenArray* tokens = nullptr;
    const Annotation* annotation = nullptr;  // full implementation
    void* scratch = nullptr;  // local implementation

    u32 Match(u32 token) const
    {
        return match(*this, token);
    }
    u8 BraceKind(u32 open) const
    {
        return braceKind(*this, open);
    }
};

Query MakeFullQuery(const Source& source, const TokenArray& tokens, const Annotation& annotation);
Query MakeLocalQuery(const Source& source, const TokenArray& tokens, LocalScratch& scratch);

struct PassInfo
{
    const char* name;
    const char* summary;
    bool Options::* enabled;
    void (*run)(const Source&, const TokenArray&, const Query&, TokenScope, EditArray&, const Options&);
};

std::size_t PassCount();
const PassInfo& PassAt(std::size_t index);

void Lex(std::string_view text, TokenArray& out);
// Lexes from `startOffset` (a token boundary) appending to `out`; after each token `stop` may end the run (returns true).
bool LexFrom
(
    std::string_view text,
    u32 startOffset,
    u32 startLine,
    bool atLineStart,
    TokenArray& out,
    bool (*stop)(void* context, const TokenArray& tokens, u32 index),
    void* context
);
void Annotate(const Source& source, const TokenArray& tokens, Annotation& out, Workspace& work);
void Emit(const Source& source, const EditArray& edits, const Options& options, Workspace& work, std::string& out);

// Passes (pass.cpp-style free functions, registered in the table in codeformat.cpp).
void PassParenOwnLine
(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options& options
);
void PassTrailingComma
(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options& options
);
void PassBraceOwnLine
(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options& options
);
void PassExpandInitializer
(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options& options
);
void PassBlankBetweenBlocks
(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options& options
);

// A document kept between requests (editor server): tokens survive edits, so a small edit re-lexes only the damaged
// tokens, and range formatting scans only around the requested lines. Text offsets are bytes.
struct Document
{
    std::string text;
    TokenArray tokens;
    TokenArray scratch;  // tokens lexed for the damaged region of an edit
    u32 version = 0;

    void Set(std::string newText);
    // Replaces [offset, offset + removeLength) with `insert` and repairs the tokens.
    void Apply(u32 offset, u32 removeLength, std::string_view insert);
    // Edits (against the current text) that formatting lines [options.ranges] would make; uses the local query.
    void FormatRange(const Options& options, Workspace& work, EditArray& edits) const;
};

TokenScope ScopeForRanges(const TokenArray& tokens, const Options& options);

// Formats text; returns true when the output differs from the input. `out` is overwritten.
bool Format(std::string_view text, const Options& options, Workspace& work, std::string& out);

}  // namespace codeformat
