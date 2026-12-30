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
		IDENTIFIER, // identifiers and keywords (also bytes >= 0x80)
		NUMBER, // 1, 0x1F, 1'000, 1.5e+3f
		STRING, // "..." and R"x(...)x" with any prefix
		CHARACTER, // 'a'
		LINE_COMMENT, // // ... up to the newline
		BLOCK_COMMENT, // /* ... */, may span lines
		PREPROCESSOR, // a whole directive including \-continuations
		PUNCTUATION, // one punctuation byte per token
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

		// Grows to at least `minimumCapacity` entries, keeping the first `keepCount` entries.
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
		Column<u32> m_Offsets; // byte offset in the source
		Column<u32> m_Lengths; // bytes
		Column<u32> m_Lines; // 1-based line of the first byte
		// 1-based line of the last byte (differs from line for block comments, raw strings, directives)
		Column<u32> m_EndLines;
		u32 m_Count = 0;

		u32 Count() const
		{
			return m_Count;
		}

		void Clear()
		{
			m_Count = 0;
		}

		// Makes room for `maxTokens` entries, keeping the first m_Count. Capacity only grows, so a reused array allocates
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
			BRACE_BLOCK, // function/namespace/class/control body
			BRACE_LIST, // braced initializer list
			BRACE_ENUM, // enum body (wants a trailing comma like a list)
		};

		std::vector<u32> m_PartnerTokens; // partner token of ( ) [ ] { }, or INVALID_INDEX
		std::vector<u8> m_BraceTypes; // BraceType for '{' tokens

		void Clear();
	};

	struct SourceText
	{
		std::string_view m_Text;
		std::string_view m_LineEnding; // "\n" or "\r\n", detected from the first line break
	};

	// Edits: replace [offset, offset + remove) with the text pool slice. Sorted by offset on emit.
	struct EditTable
	{
		std::vector<u32> offset;
		std::vector<u32> m_RemoveLengths;
		std::vector<u32> line; // line the edit belongs to, used by --lines
		std::vector<u32> m_TextOffsets; // slice of m_TextPool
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
		// '{' token indexes already classified in this run, ascending
		std::vector<u32> m_OpenBraces;
		std::vector<u8> m_BraceTypes;
		// scratch: braces that wait for the type of an earlier one
		std::vector<u32> m_PendingBraces;
	};

	struct Workspace
	{
		TokenTable tokens;
		StructureTable m_Structure;
		EditTable m_Edits;
		std::vector<u32> m_BracketStack; // scratch: open brackets while matching
		std::vector<u32> m_BraceFrames; // scratch: saved statement state per open brace
		std::vector<u32> m_EditOrder; // scratch: edit order
		LocalQueryMemo m_LocalMemo; // scratch: local query memo
		EditTable m_RoundEdits; // scratch: edits of a further round, after edits overlapped
		std::string m_RoundText; // scratch: the input of that round
	};

	struct LineRange
	{
		u32 first = 1;
		u32 last = INVALID_INDEX; // inclusive
	};

	enum class ParenOwnLineMode : u8
	{
		OFF,
		CALLS,
		CALLS_AND_DECLARATIONS,
		ALL, // also functions with a body, and static_assert
	};

	constexpr u32 DEFAULT_MAX_PIPELINE_ROUNDS = 4;
	constexpr u32 DEFAULT_COLUMN_LIMIT = 120; // the default ColumnLimit
	constexpr u32 DEFAULT_TAB_WIDTH = 4; // columns a tab counts for when a line is measured

	struct FormatOptions
	{
		bool m_ParenOwnLine = true;
		// Which statements the paren pass splits: none, calls, calls and declarations, or also functions with a body.
		ParenOwnLineMode m_ParenOwnLineMode = ParenOwnLineMode::CALLS_AND_DECLARATIONS;
		bool m_TrailingComma = true;
		// paren-own-line: with a value above 0 the `(` goes on its own line only for a list of at least this many top-level
		// arguments or parameters that already spans lines; 0 means every wrapped list qualifies.
		u32 m_ParenOwnLineMinArguments = 0;
		// Passes of the coding standard that clang-format cannot express; off until a .codeformat file or --passes enables them.
		bool m_BraceOwnLine = false;
		bool m_WrappedList = false;
		bool m_ExpandInitializer = false;
		bool m_BlankBetweenBlocks = false;
		// a blank line between the file's header comment and `#pragma once`
		bool m_BlankAfterFileHeader = false;
		// a blank line between two META_PROPERTY(...) + member pairs
		bool m_BlankBetweenMetaProperties = false;
		// a blank line between adjacent function declarations (headers only)
		bool m_BlankBetweenDeclarations = false;
		// a blank line above the return that ends a multi-statement block
		bool m_BlankBeforeFinalReturn = false;
		// a blank line above an if/for/while/switch/try/do that follows a statement
		bool m_BlankBeforeBlocks = false;
		// the text is a header (.h, .hpp, .hlsli, ...): set by the caller from the file name
		bool m_IsHeaderFile = false;
		bool m_MoveAnonymousNamespace = false;
		// Turns on the pass that puts a requires-expression's opening brace on its own line. It also expands a body written on
		// one line to one statement per line, when the body ends in `;` and holds no comment or preprocessor line.
		bool m_RequiresBraceOwnLine = false;
		std::vector<std::string> m_OneOperandPerLine;
		// `Exclude:` in .codeformat: path segments (relative to the .codeformat folder) whose files are left untouched.
		std::vector<std::string> m_Exclude;
		// the folder of the .codeformat these options came from; empty without one
		std::string m_ConfigFolder;
		bool m_AssignmentRhsOwnLine = false;
		bool m_TemplateArgsOwnLine = false;
		bool m_BlankLineGroupsAroundMultiLineStatements = false;
		bool m_KeepAuthorBreaks = false;
		// after everything else: calls, lists, field values, conditions and ternaries that span lines get one fixed layout
		bool m_FinalLayout = false;
		// trailing-comment-above: a trailing `//` comment that makes its statement longer than m_ColumnLimit moves to its own line
		// above it.
		bool m_TrailingCommentAbove = false;
		u32 m_ColumnLimit = DEFAULT_COLUMN_LIMIT;
		u32 m_TabWidth = DEFAULT_TAB_WIDTH;
		// token-paste-spaces: exactly one space on each side of `##` in a preprocessor line
		bool m_TokenPasteSpaces = false;
		// constructor-empty-body: `{` and `}` on two lines after two or more initializers, ` {}` after one
		bool m_ConstructorEmptyBody = false;
		// expand-initializer: a braced list with at least one braced list as an element expands too (`{ { a, 1 }, { b, 2 } }`); the
		// inner lists stay on one line.
		bool m_ExpandNestedLists = false;
		// a designated initializer with this many fields (or a nested list) becomes multi-line
		u32 m_ExpandMinFieldCount = 3;
		u32 matrixSize = 4; // N x N lists of plain values are written one row per line
		u32 m_MaxRounds = DEFAULT_MAX_PIPELINE_ROUNDS;
		// tests: range runs normally use the local query instead of annotating the whole file
		bool forceFullAnnotate = false;
		// Edits are applied only when their line is inside one of the ranges; empty means the whole file.
		std::vector<LineRange> ranges;
	};

	// Tokens a pass has to visit: [first, last). Whole file unless --lines narrows it.
	struct TokenRange
	{
		u32 first = 0;
		u32 last = INVALID_INDEX; // exclusive; INVALID_INDEX means Count()
	};

	// How a pass asks about structure: partner bracket of a token and the kind of a '{'. Two implementations: the full
	// annotation arrays (whole-file runs) and a local one that scans only around the asked token (range runs, no annotate).
	struct StructureQuery
	{
		u32 (*match)(const StructureQuery&, u32 token);

		u8 (*braceType)(const StructureQuery&, u32 open);
		const SourceText* source = nullptr;
		const TokenTable* tokens = nullptr;
		const StructureTable* annotation = nullptr; // full implementation
		void* scratch = nullptr; // local implementation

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

	// Writes the source with the edits (those on the requested lines) applied; true when one overlapped another and was left.
	bool ApplyEdits
	(
		const SourceText& source,
		const EditTable& edits,
		const FormatOptions& options,
		Workspace& work,
		std::string& out
	);

	// What the file indents with: a tab when its first indented line starts with one, else four spaces.
	std::string DetectIndentUnit(const SourceText& source);

	// Line measuring (LayoutPasses.cpp), used by trailing-comment-above and paren-own-line:
	// the column after a text written from a given column (a tab, also inside a literal or comment, advances to the next
	// multiple of tabWidth; every other code point counts once), columns of an indent, and the gap that replaces a line break
	// when two tokens are joined onto one line ("" after `(` `[` `.` and before `)` `]` `,` `;` `.`).
	u32 AdvanceColumns(u32 column, std::string_view text, u32 tabWidth);

	u32 IndentColumns(std::string_view indent, u32 tabWidth);

	std::string_view JoinedGap(char before, char after);

	// Passes (free functions, registered in the table in CodeFormat.cpp).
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

	void RequiresBraceOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void AssignmentRhsOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void BlankLineGroupsPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void TemplateArgsOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void
	WrappedListPass(const SourceText&, const TokenTable&, const StructureQuery&, TokenRange, EditTable&, const FormatOptions&);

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

	// constructor-empty-body: the empty body of a constructor with an initializer list (see LayoutPasses.cpp).
	void ConstructorEmptyBodyPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	// token-paste-spaces: spaces around the token-pasting operator `##` (see LayoutPasses.cpp).
	void TokenPasteSpacesPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	// trailing-comment-above: an over-long trailing comment moves above its statement (see LayoutPasses.cpp).
	void TrailingCommentAbovePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	// Blank-line passes (see BlankLinePasses.cpp).
	void BlankAfterFileHeaderPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void BlankBetweenMetaPropertiesPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void BlankBetweenDeclarationsPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void BlankBeforeFinalReturnPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	);

	void BlankBeforeBlocksPass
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

	// KeepAuthorBreaks: the author's line breaks in operator chains, method chains, ternaries, one-line lambdas and braced
	// lists of plain values are recorded from the original text and put back into the formatted text. Constructs are matched
	// by their tokens, so formatting that moves them does not matter. See AuthorBreaks.cpp.
	enum class AuthorBreakKind : u8
	{
		OPERATOR_CHAIN, // `a &&` / `b &&` / `c`: one operand per line, operator at the end
		METHOD_CHAIN, // `.Call()` / `.Call()` one per line
		TERNARY, // `a ?` / `b :` / `c` one arm per line
		LAMBDA, // a lambda the author wrote on one line
		BRACED_LIST, // a braced list of plain values written over several lines: rows and the closing brace stay
	};

	struct AuthorBreakRecord
	{
		AuthorBreakKind m_Kind = AuthorBreakKind::OPERATOR_CHAIN;
		std::vector<std::string> m_Tokens; // token texts of the construct
		// chains: gap k (between token k and k + 1) holds a line break; empty: the author wrote none
		std::vector<u32> m_Gaps;
		std::vector<std::string> m_GapTexts; // lambda: the author's whitespace in every gap
		// chains: token (counted in the record) where the first operand starts, the indent base
		u32 m_FirstOperand = 0;
		bool m_IsConflict = false; // the same tokens were laid out two ways; ignored
		// Chains: the token before and the token after the construct in the original (empty at the start or end of the file).
		// The construct is restored only where both match again, so the same tokens inside another statement stay as they are.
		std::string m_Before;
		std::string m_After;
		// A lambda the author wrote over several lines: recorded only so that a one-line lambda with the same tokens
		// conflicts with it (neither is restored); never restored itself.
		bool m_IsMultiLine = false;
	};

	struct AuthorBreaks
	{
		std::vector<AuthorBreakRecord> m_Records;
	};

	// Notes the author's layout of `original` (options.m_OneOperandPerLine lists the chain operators besides `|`).
	void RecordAuthorBreaks(std::string_view original, const FormatOptions& options, AuthorBreaks& out);

	// Puts the recorded breaks into `formatted` wherever the same tokens appear; true when `out` differs from `formatted`.
	bool RestoreAuthorBreaks(std::string_view formatted, const AuthorBreaks& breaks, std::string& out);

	// FinalLayout: gives calls, braced lists, designated fields, conditions and ternaries that span lines one fixed layout, as the
	// last step of a whole-file run; true when `out` differs from `formatted`. See FinalLayout.cpp.
	bool ApplyFinalLayout(std::string_view formatted, const FormatOptions& options, std::string& out);

	// A document kept between requests (editor server): tokens survive edits, so a small edit re-lexes only the damaged
	// tokens, and range formatting scans only around the requested lines. Text offsets are bytes.
	struct Document
	{
		std::string text;
		TokenTable tokens;
		TokenTable scratch; // tokens lexed for the damaged region of an edit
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

} // namespace codeformat
