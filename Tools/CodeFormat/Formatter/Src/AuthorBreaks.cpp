// AuthorBreaks.cpp - KeepAuthorBreaks: keep the line breaks the author chose where the layout carries
// meaning, even though clang-format would join or move them.
//
// Two steps around the formatting pipeline:
//   RecordAuthorBreaks  reads the ORIGINAL text and notes, per construct, its token sequence and where the author broke lines:
//                         - an operator chain written one operand per line (`&&`, `||`, `+`, ... and the `|` of a ranges pipeline),
//                         - a method chain written one call per line,
//                         - a ternary written one arm per line,
//                         - a lambda written on one line.
//   RestoreAuthorBreaks reads the FINAL text and, wherever the same token sequence is found again, puts the author's breaks back.
// Constructs are matched by their tokens, never by line number, so edits above them and formatting that moves them do not matter.
// Anything that was not recorded is never touched. A token sequence the author laid out two different ways is ignored.
#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "CodeFormat.h"

namespace codeformat
{
	namespace
	{
		// Characters of the operators a chain is made of; adjacent ones form one operator (`&&`, `->`, `<<`).
		constexpr std::string_view OPERATOR_CHARACTERS = "&|+-*/%<>=!^~?:.";
		// A ranges pipeline is always a chain; the other operators come from OneOperandPerLine.
		constexpr std::string_view PIPELINE_OPERATOR = "|";
		// A lambda's tokens between `]` and `{` (parameters, specifiers, trailing return type) are bounded to keep the scan cheap.
		constexpr u32 LAMBDA_HEAD_TOKEN_LIMIT = 24;
		// A multi-line lambda is recorded only to detect a conflict with a one-line lambda of the same tokens, and a one-line
		// lambda never holds more than a line of tokens; longer bodies are not worth the memory.
		constexpr u32 MULTI_LINE_LAMBDA_TOKEN_LIMIT = 256;
		// How many tokens in front of a braced list belong to its record (the name, `[ ]` and `=`).
		constexpr u32 BRACED_LIST_CONTEXT_TOKENS = 4;

		bool IsCommentType(TokenType kind)
		{
			return kind == TokenType::LINE_COMMENT || kind == TokenType::BLOCK_COMMENT;
		}

		char PunctuationAt(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return tokens.m_Types[i] == TokenType::PUNCTUATION
				? source.m_Text[tokens.m_Offsets[i]]
				: '\0';
		}

		std::string_view TextOf(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);
		}

		u32 EndOf(const TokenTable& tokens, u32 i)
		{
			return tokens.m_Offsets[i] + tokens.m_Lengths[i];
		}

		std::string_view LineIndent(const SourceText& source, u32 at)
		{
			std::size_t begin = at;

			while (begin > 0 && source.m_Text[begin - 1] != '\n')
			{
				--begin;
			}

			std::size_t end = begin;
			const std::size_t textSize = source.m_Text.size();

			while (end < textSize && (source.m_Text[end] == ' ' || source.m_Text[end] == '\t'))
			{
				++end;
			}

			return source.m_Text.substr(begin, end - begin);
		}

		SourceText MakeSource(std::string_view text)
		{
			SourceText source{ text, "\n" };
			const std::size_t firstBreak = text.find('\n');

			if (firstBreak != std::string_view::npos && firstBreak > 0 && text[firstBreak - 1] == '\r')
			{
				source.m_LineEnding = "\r\n";
			}

			return source;
		}

		// Is any token of [begin, end) a comment or a preprocessor line? Such a construct is left alone: where a comment sits
		// is part of the author's layout and the tokens would not match again.
		bool HasCommentOrDirective(const TokenTable& tokens, u32 begin, u32 end)
		{
			for (u32 i = begin; i < end; ++i)
			{
				const bool isComment = IsCommentType(tokens.m_Types[i]);

				if (isComment || tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					return true;
				}
			}

			return false;
		}

		bool IsControlKeyword(std::string_view word)
		{
			return word == "if" || word == "for" || word == "while" || word == "switch" || word == "catch" || word == "return";
		}

		// One operator of a segment: adjacent operator characters joined (`&`, `&` -> `&&`).
		struct OperatorToken
		{
			u32 m_First;
			u32 m_Last;
			std::string m_Text;
		};

		class Recorder
		{
		public:
			Recorder
			(
				const SourceText& source,
				const TokenTable& tokens,
				const StructureQuery& query,
				const FormatOptions& options,
				AuthorBreaks& out
			)
				: m_Source(source)
				, m_Tokens(tokens)
				, m_Query(query)
				, m_Options(options)
				, m_Out(out)
			{
			}

			void Run()
			{
				std::vector<std::pair<u32, u32>> levels;
				levels.push_back({ 0, m_Tokens.Count() });

				while (!levels.empty())
				{
					const std::pair<u32, u32> level = levels.back();
					levels.pop_back();
					ScanLevel(level.first, level.second, levels);
				}

				ScanLambdas();
				ScanBracedLists();
				DropConflicts();
			}

		private:
			const SourceText& m_Source;
			const TokenTable& m_Tokens;
			const StructureQuery& m_Query;
			const FormatOptions& m_Options;
			AuthorBreaks& m_Out;

			char Punct(u32 i) const
			{
				return PunctuationAt(m_Source, m_Tokens, i);
			}

			bool StartsLine(u32 i) const
			{
				return i == 0 || m_Tokens.m_Lines[i] > m_Tokens.m_EndLines[i - 1];
			}

			bool EndsLine(u32 i) const
			{
				if (i + 1 >= m_Tokens.Count())
				{
					return true;
				}

				return m_Tokens.m_Lines[i + 1] > m_Tokens.m_EndLines[i];
			}

			// Splits the tokens [begin, end) of one bracket level into segments at `;`, `,` and `{`...`}`; nested bracket
			// interiors are queued as levels of their own.
			void ScanLevel(u32 begin, u32 end, std::vector<std::pair<u32, u32>>& levels)
			{
				u32 segmentBegin = begin;

				for (u32 i = begin; i < end; ++i)
				{
					const char c = Punct(i);

					if (c == '(' || c == '[')
					{
						const u32 close = m_Query.FindPartnerBracket(i);

						if (close != INVALID_INDEX && close < end)
						{
							levels.push_back({ i + 1, close });
							i = close;
						}
					}
					else if (c == '{')
					{
						const u32 close = m_Query.FindPartnerBracket(i);
						ProcessSegment(segmentBegin, i);

						if (close == INVALID_INDEX || close >= end)
						{
							return;
						}

						levels.push_back({ i + 1, close });
						i = close;
						segmentBegin = close + 1;
					}
					else if (c == ';' || c == ',' || c == '}' || m_Tokens.m_Types[i] == TokenType::PREPROCESSOR)
					{
						ProcessSegment(segmentBegin, i);
						segmentBegin = i + 1;
					}
				}

				ProcessSegment(segmentBegin, end);
			}

			// The operators of the segment's top level (outside every nested bracket), adjacent operator characters merged.
			void CollectOperators(u32 begin, u32 end, std::vector<OperatorToken>& operators) const
			{
				for (u32 i = begin; i < end; ++i)
				{
					const char c = Punct(i);

					if (c == '(' || c == '[')
					{
						const u32 close = m_Query.FindPartnerBracket(i);

						if (close != INVALID_INDEX && close < end)
						{
							i = close;
						}

						continue;
					}

					const bool isOperatorCharacter = OPERATOR_CHARACTERS.find(c) != std::string_view::npos;

					if (c == '\0' || !isOperatorCharacter)
					{
						continue;
					}

					OperatorToken token{ i, i, std::string(1, c) };

					for (;;)
					{
						const u32 next = token.m_Last + 1;

						if (next >= end)
						{
							break;
						}

						const char nextPunct = Punct(next);
						const bool isNextOperator = OPERATOR_CHARACTERS.find(nextPunct) != std::string_view::npos;

						if (nextPunct == '\0' || !isNextOperator)
						{
							break;
						}

						if (m_Tokens.m_Offsets[next] != EndOf(m_Tokens, token.m_Last))
						{
							break;
						}

						token.m_Last = next;
						token.m_Text += nextPunct;
					}

					i = token.m_Last;
					operators.push_back(std::move(token));
				}
			}

			bool IsChainOperator(const std::string& text) const
			{
				if (text == PIPELINE_OPERATOR)
				{
					return true;
				}

				for (const std::string& listed : m_Options.m_OneOperandPerLine)
				{
					if (listed == text)
					{
						return true;
					}
				}

				return false;
			}

			// The first token of the first operand: after the last top-level `=` before `before`, or after `return`; else the
			// segment start (then continuation lines are one indent in).
			u32 FindFirstOperand(u32 begin, u32 before, const std::vector<OperatorToken>& operators) const
			{
				u32 first = begin;

				const std::string_view firstWord = TextOf(m_Source, m_Tokens, begin);

				if (firstWord == "return" || firstWord == "co_return")
				{
					first = begin + 1;
				}

				for (const OperatorToken& op : operators)
				{
					if (op.m_Last < before && op.m_Text == "=")
					{
						first = op.m_Last + 1;
					}
				}

				return first;
			}

			void ProcessSegment(u32 begin, u32 end)
			{
				if (end <= begin + 2)
				{
					return;
				}

				const bool hasCommentOrDirective = HasCommentOrDirective(m_Tokens, begin, end);

				if (hasCommentOrDirective)
				{
					return;
				}

				std::vector<OperatorToken> operators;
				CollectOperators(begin, end, operators);

				if (operators.empty())
				{
					return;
				}

				RecordOperatorChains(begin, end, operators);
				RecordMethodChain(begin, end, operators);
				RecordTernary(begin, end, operators);
			}

			// Gaps are numbered by the token before them: gap k lies between token k and token k + 1 of the record.
			void Add(AuthorBreakKind kind, u32 begin, u32 end, u32 firstOperand, std::vector<u32> gaps)
			{
				AuthorBreakRecord record;
				record.m_Kind = kind;
				record.m_FirstOperand = firstOperand - begin;
				record.m_Gaps = std::move(gaps);

				for (u32 i = begin; i < end; ++i)
				{
					record.m_Tokens.emplace_back(TextOf(m_Source, m_Tokens, i));
				}

				if (begin > 0)
				{
					record.m_Before = TextOf(m_Source, m_Tokens, begin - 1);
				}

				if (end < m_Tokens.Count())
				{
					record.m_After = TextOf(m_Source, m_Tokens, end);
				}

				m_Out.m_Records.push_back(std::move(record));
			}

			// Every occurrence of one chain operator at the end of its line is a break the author chose, whether the lines hold one
			// operand or several (`a && b &&` / `c && d`): those gaps are kept and the operators inside a line stay joined.
			void RecordOperatorChains(u32 begin, u32 end, const std::vector<OperatorToken>& operators)
			{
				std::vector<std::string> done;

				for (const OperatorToken& op : operators)
				{
					if (!IsChainOperator(op.m_Text))
					{
						continue;
					}

					const bool isDone = std::find(done.begin(), done.end(), op.m_Text) != done.end();

					if (isDone)
					{
						continue;
					}

					done.push_back(op.m_Text);
					std::vector<u32> gaps;
					bool foundOperator = false;

					for (const OperatorToken& other : operators)
					{
						if (other.m_Text != op.m_Text)
						{
							continue;
						}

						foundOperator = true;
						const bool isBinary = other.m_First > begin && other.m_Last + 1 < end;
						const bool isAtLineEnd = EndsLine(other.m_Last);

						if (isBinary && isAtLineEnd)
						{
							gaps.push_back(other.m_Last - begin);
						}
					}

					// A chain the author wrote on one line is recorded too, with no breaks: if the same tokens appear elsewhere
					// with the author's breaks, the two disagree and neither is restored (see DropConflicts).
					if (foundOperator)
					{
						Add
						(
							AuthorBreakKind::OPERATOR_CHAIN,
							begin,
							end,
							FindFirstOperand(begin, op.m_First, operators),
							std::move(gaps)
						);
					}
				}
			}

			// `.Call()` / `->Call()` first on their line, two or more: one call per line.
			void RecordMethodChain(u32 begin, u32 end, const std::vector<OperatorToken>& operators)
			{
				std::vector<u32> gaps;
				u32 accessCount = 0;

				for (const OperatorToken& op : operators)
				{
					const bool isAccess = op.m_Text == "." || op.m_Text == "->";

					if (isAccess &&
						op.m_First > begin &&
						op.m_Last + 1 < end &&
						m_Tokens.m_Types[op.m_Last + 1] == TokenType::IDENTIFIER)
					{
						++accessCount;

						if (StartsLine(op.m_First))
						{
							gaps.push_back(op.m_First - 1 - begin);
						}
					}
				}

				if (accessCount >= 2)
				{
					// Fewer than two broken accesses: not written one call per line; recorded without breaks (see DropConflicts).
					if (gaps.size() < 2)
					{
						gaps.clear();
					}

					Add(AuthorBreakKind::METHOD_CHAIN, begin, end, begin, std::move(gaps));
				}
			}

			// A ternary written one arm per line: every `:` ends its line (`c0 ? a :` / `c1 ? b :` / `d`) or every `:` starts one.
			// A `?` that also ends or starts its line breaks there too (`a ?` / `b :` / `c`). Nested ternaries are one chain.
			void RecordTernary(u32 begin, u32 end, const std::vector<OperatorToken>& operators)
			{
				u32 questionCount = 0;
				u32 colonCount = 0;
				bool colonsAtEnd = true;
				bool colonsAtStart = true;
				std::vector<u32> gapsAfter;
				std::vector<u32> gapsBefore;

				for (const OperatorToken& op : operators)
				{
					if (op.m_Text != "?" && op.m_Text != ":")
					{
						continue;
					}

					const bool isColon = op.m_Text == ":";
					const bool endsLine = EndsLine(op.m_Last);
					const bool startsLine = StartsLine(op.m_First);
					const bool atEnd = op.m_Last + 1 < end && endsLine;
					const bool atStart = op.m_First > begin && startsLine;
					(isColon ? colonCount : questionCount) += 1;

					if (isColon)
					{
						colonsAtEnd = colonsAtEnd && atEnd;
						colonsAtStart = colonsAtStart && atStart;
					}

					if (atEnd)
					{
						gapsAfter.push_back(op.m_Last - begin);
					}

					if (atStart)
					{
						gapsBefore.push_back(op.m_First - 1 - begin);
					}
				}

				if (questionCount == 0 || questionCount != colonCount)
				{
					return;
				}

				// Not written one arm per line: recorded without breaks (see DropConflicts).
				Add
				(
					AuthorBreakKind::TERNARY,
					begin,
					end,
					FindFirstOperand(begin, end, operators),
					colonsAtEnd         ? gapsAfter
						: colonsAtStart ? gapsBefore
						: std::vector<u32>()
				);
			}

			// Can the `[` at token `open` start a lambda introducer? Not an attribute `[[`, and not a subscript (an operand in
			// front of it).
			bool IsLambdaIntroducerStart(u32 open) const
			{
				const char openPunct = Punct(open);
				const char nextPunct = open + 1 < m_Tokens.Count() ? Punct(open + 1) : '\0';
				const char previousPunct = open > 0 ? Punct(open - 1) : '\0';

				if (openPunct != '[' || nextPunct == '[' || previousPunct == '[')
				{
					return false;
				}

				if (open == 0)
				{
					return true;
				}

				const std::string_view before = TextOf(m_Source, m_Tokens, open - 1);
				const bool isNamedOperand =
					m_Tokens.m_Types[open - 1] == TokenType::IDENTIFIER && before != "return" && before != "co_return";
				const bool isOperand = isNamedOperand || previousPunct == ')' || previousPunct == ']';

				return !isOperand;
			}

			// Skips the specifiers and trailing return type that may sit between a lambda's parameters and its `{`, starting at
			// token `head`; returns where the scan stopped.
			u32 SkipLambdaSpecifiers(u32 head) const
			{
				for (u32 steps = 0; head < m_Tokens.Count() && steps < LAMBDA_HEAD_TOKEN_LIMIT && Punct(head) != '{'; ++steps)
				{
					const char c = Punct(head);
					const bool isHeadToken = m_Tokens.m_Types[head] == TokenType::IDENTIFIER ||
						c == '-' ||
						c == '>' ||
						c == '<' ||
						c == ':' ||
						c == '*' ||
						c == '&' ||
						c == ',';

					if (!isHeadToken)
					{
						break;
					}

					++head;
				}

				return head;
			}

			// The `{` of the lambda body whose introducer `[` is at token `open`, or INVALID_INDEX when no lambda body follows.
			u32 FindLambdaBodyOpen(u32 open) const
			{
				const u32 introducerClose = m_Query.FindPartnerBracket(open);

				if (introducerClose == INVALID_INDEX)
				{
					return INVALID_INDEX;
				}

				u32 head = introducerClose + 1;

				const char punctAtHead = head < m_Tokens.Count() ? Punct(head) : '\0';

				if (punctAtHead == '(')
				{
					const u32 parameterClose = m_Query.FindPartnerBracket(head);

					if (parameterClose == INVALID_INDEX)
					{
						return INVALID_INDEX;
					}

					head = parameterClose + 1;
				}

				head = SkipLambdaSpecifiers(head);

				const char punctAtBody = head < m_Tokens.Count() ? Punct(head) : '\0';

				return punctAtBody == '{' ? head : INVALID_INDEX;
			}

			// Is the lambda `open .. close` the only argument of a call (`name( [..]{..} )`) that is written on one line (or the
			// lambda spans lines)? Then the whole call is kept together.
			bool IsOnlyArgumentOfCall(u32 open, u32 close, bool isMultiLine) const
			{
				const u32 tokenCount = m_Tokens.Count();

				if (open < 2 || close + 1 >= tokenCount)
				{
					return false;
				}

				const char punctBefore = Punct(open - 1);
				const char punctAfter = Punct(close + 1);

				if (punctBefore != '(' || punctAfter != ')')
				{
					return false;
				}

				const u32 callClose = m_Query.FindPartnerBracket(open - 1);
				const bool isCallName = m_Tokens.m_Types[open - 2] == TokenType::IDENTIFIER;
				const bool isOnOneLine = isMultiLine || m_Tokens.m_Lines[open - 2] == m_Tokens.m_EndLines[close + 1];

				if (callClose != close + 1 || !isCallName || !isOnOneLine)
				{
					return false;
				}

				return !IsControlKeyword(TextOf(m_Source, m_Tokens, open - 2));
			}

			// Records the tokens first .. last as a lambda with the author's own spacing in every gap.
			void RecordLambda(u32 first, u32 last, bool isMultiLine)
			{
				AuthorBreakRecord record;
				record.m_Kind = AuthorBreakKind::LAMBDA;
				record.m_IsMultiLine = isMultiLine;

				for (u32 i = first; i <= last; ++i)
				{
					record.m_Tokens.emplace_back(TextOf(m_Source, m_Tokens, i));

					if (i < last)
					{
						record.m_GapTexts.emplace_back
						(
							m_Source.m_Text.substr(EndOf(m_Tokens, i), m_Tokens.m_Offsets[i + 1] - EndOf(m_Tokens, i))
						);
					}
				}

				m_Out.m_Records.push_back(std::move(record));
			}

			// Lambdas the author wrote on one line, with the author's own spacing in every gap.
			void ScanLambdas()
			{
				for (u32 open = 0; open < m_Tokens.Count(); ++open)
				{
					if (!IsLambdaIntroducerStart(open))
					{
						continue;
					}

					const u32 body = FindLambdaBodyOpen(open);

					if (body == INVALID_INDEX)
					{
						continue;
					}

					const u32 close = m_Query.FindPartnerBracket(body);

					if (close == INVALID_INDEX || close == body + 1)
					{
						continue;
					}

					const bool hasCommentOrDirective = HasCommentOrDirective(m_Tokens, open, close + 1);

					if (hasCommentOrDirective)
					{
						continue;
					}

					const bool isMultiLine = m_Tokens.m_Lines[open] != m_Tokens.m_EndLines[close];

					if (isMultiLine && close - open > MULTI_LINE_LAMBDA_TOKEN_LIMIT)
					{
						continue;
					}

					// A lambda that is the only argument of a call written on one line keeps the whole call on that line
					// (`std::views::filter([](int item) { ... })`); otherwise paren-own-line would split the call around it.
					if (IsOnlyArgumentOfCall(open, close, isMultiLine))
					{
						RecordLambda(open - 2, close + 1, isMultiLine);
						continue;
					}

					RecordLambda(open, close, isMultiLine);
				}
			}

			// A braced list of plain values (no nested braces, no brackets, no comments): where the author broke the lines is kept,
			// for `{ "a", "b",` / `"c" }` and for rows of numbers alike. A list written on one line is recorded without breaks,
			// so the same tokens written both ways conflict (see DropConflicts).
			void ScanBracedLists()
			{
				for (u32 open = 0; open < m_Tokens.Count(); ++open)
				{
					if (Punct(open) != '{')
					{
						continue;
					}

					if (m_Query.GetBraceType(open) != StructureTable::BRACE_LIST)
					{
						continue;
					}

					const u32 close = m_Query.FindPartnerBracket(open);

					if (close == INVALID_INDEX || close <= open + 1)
					{
						continue;
					}

					const bool hasCommentOrDirective = HasCommentOrDirective(m_Tokens, open, close + 1);

					if (hasCommentOrDirective)
					{
						continue;
					}

					bool isPlain = true;

					for (u32 i = open + 1; i < close && isPlain; ++i)
					{
						const char c = Punct(i);
						isPlain = c != '{' && c != '}' && c != '[' && c != ']' && c != ';';
					}

					if (!isPlain)
					{
						continue;
					}

					// The record also holds a few tokens in front of the `{` (`NAMES [ ] =`), so the same values in another
					// variable do not conflict with this list and are not restored with its breaks.
					u32 begin = open;

					while (begin > 0 && open - begin < BRACED_LIST_CONTEXT_TOKENS)
					{
						const char c = Punct(begin - 1);
						const bool isComment = IsCommentType(m_Tokens.m_Types[begin - 1]);

						const bool isDirective = m_Tokens.m_Types[begin - 1] == TokenType::PREPROCESSOR;

						if (c == ';' || c == '{' || c == '}' || isDirective || isComment)
						{
							break;
						}

						--begin;
					}

					std::vector<u32> gaps;

					for (u32 i = open; i < close; ++i)
					{
						if (m_Tokens.m_Lines[i + 1] > m_Tokens.m_EndLines[i])
						{
							gaps.push_back(i - begin);
						}
					}

					Add(AuthorBreakKind::BRACED_LIST, begin, close + 1, begin, std::move(gaps));
				}
			}

			// The same token sequence laid out two different ways: which one is "the author's" is unknown, so neither is kept.
			// A conflict taints every record with that key, not only the two that were compared.
			void DropConflicts()
			{
				std::unordered_map<std::string, u32> firstSeen;
				std::vector<std::string> keys(m_Out.m_Records.size());
				std::unordered_map<std::string, bool> conflictKeys;

				for (u32 r = 0; r < m_Out.m_Records.size(); ++r)
				{
					AuthorBreakRecord& record = m_Out.m_Records[r];
					std::string key(1, static_cast<char>('0' + static_cast<int>(record.m_Kind)));

					for (const std::string& token : record.m_Tokens)
					{
						key += token;
						key += '\x1f';
					}

					key += record.m_Before;
					key += '\x1f';
					key += record.m_After;
					const auto found = firstSeen.find(key);

					if (found == firstSeen.end())
					{
						firstSeen.emplace(key, r);
					}
					else
					{
						const AuthorBreakRecord& other = m_Out.m_Records[found->second];

						if (other.m_Gaps != record.m_Gaps ||
							other.m_GapTexts != record.m_GapTexts ||
							other.m_FirstOperand != record.m_FirstOperand)
						{
							conflictKeys[key] = true;
						}
					}

					keys[r] = std::move(key);
				}

				for (u32 r = 0; r < m_Out.m_Records.size(); ++r)
				{
					m_Out.m_Records[r].m_IsConflict = conflictKeys.count(keys[r]) != 0;
				}
			}
		};

		// One planned change of the formatted text: the whitespace between token k and token k + 1 becomes `m_Text`.
		struct GapChange
		{
			bool m_IsSet = false;
			std::string m_Text;
		};

		// A key for the first two tokens of a record. A collision only costs a comparison: the tokens are compared in full.
		std::size_t TokenPairKey(std::string_view first, std::string_view second)
		{
			const std::hash<std::string_view> hash;

			return hash(first) * 1000003u ^ hash(second);
		}

		// Does the token before and the token after the matched sequence equal the ones recorded? A `,` and a `}` after the
		// construct count as the same (the trailing-comma pass puts a `,` before a `}`).
		bool IsBoundaryMatch
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 start,
			u32 length,
			const AuthorBreakRecord& record
		)
		{
			const std::string_view before = start > 0 ? TextOf(source, tokens, start - 1) : std::string_view();

			if (before != record.m_Before)
			{
				return false;
			}

			const u32 afterIndex = start + length;
			const std::string_view after =
				afterIndex < tokens.Count()
					? TextOf(source, tokens, afterIndex)
					: std::string_view();

			const bool isListEnd = (after == "," || after == "}") && (record.m_After == "," || record.m_After == "}");

			return after == record.m_After || isListEnd;
		}

		// The whitespace between token `at` and token `at + 1`.
		std::string_view GapAfter(const SourceText& source, const TokenTable& tokens, u32 at)
		{
			return source.m_Text.substr(EndOf(tokens, at), tokens.m_Offsets[at + 1] - EndOf(tokens, at));
		}

		// Records are found by their first two tokens: every braced list starts with `{`, so one token would test them all.
		std::unordered_map<std::size_t, std::vector<u32>> IndexRecordsByFirstTokens(const AuthorBreaks& breaks)
		{
			std::unordered_map<std::size_t, std::vector<u32>> byFirstTokens;

			for (u32 r = 0; r < breaks.m_Records.size(); ++r)
			{
				const AuthorBreakRecord& record = breaks.m_Records[r];

				const bool hasNoTokens = record.m_Tokens.empty();

				if (record.m_IsConflict || record.m_IsMultiLine || hasNoTokens)
				{
					continue;
				}

				const std::string_view second =
					record.m_Tokens.size() > 1
						? std::string_view(record.m_Tokens[1])
						: std::string_view();

				byFirstTokens[TokenPairKey(record.m_Tokens[0], second)].push_back(r);
			}

			return byFirstTokens;
		}

		// Do the tokens at `start` repeat the record's tokens (no comment inside)? The first token was matched by the index.
		bool MatchesRecordTokens(const SourceText& source, const TokenTable& tokens, u32 start, const AuthorBreakRecord& record)
		{
			const u32 length = static_cast<u32>(record.m_Tokens.size());

			for (u32 k = 1; k < length; ++k)
			{
				const bool isSameText = TextOf(source, tokens, start + k) == record.m_Tokens[k];
				const bool isComment = IsCommentType(tokens.m_Types[start + k]);

				if (!isSameText || isComment)
				{
					return false;
				}
			}

			return true;
		}

		// Sets the gap after token `at` to `text` unless a change is planned there already.
		void PlanGapChange(std::vector<GapChange>& changes, u32 at, std::string_view text)
		{
			if (changes[at].m_IsSet)
			{
				return;
			}

			changes[at].m_IsSet = true;
			changes[at].m_Text.assign(text);
		}

		// A lambda gets the author's spacing back in every gap that differs.
		void PlanLambdaGaps
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 start,
			const AuthorBreakRecord& record,
			std::vector<GapChange>& changes
		)
		{
			const u32 length = static_cast<u32>(record.m_Tokens.size());

			for (u32 k = 0; k + 1 < length; ++k)
			{
				const u32 at = start + k;

				if (GapAfter(source, tokens, at) != record.m_GapTexts[k])
				{
					PlanGapChange(changes, at, record.m_GapTexts[k]);
				}
			}
		}

		// A braced list gets the author's line breaks back: continuation lines one indent in from the line holding the `{`; a
		// `}` that starts its line stands level with it.
		void PlanBracedListGaps
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 start,
			const AuthorBreakRecord& record,
			std::string_view unit,
			std::vector<GapChange>& changes
		)
		{
			const u32 length = static_cast<u32>(record.m_Tokens.size());
			const std::string base(LineIndent(source, tokens.m_Offsets[start]));
			const std::string deeper = base + std::string(unit);

			for (const u32 gap : record.m_Gaps)
			{
				const u32 at = start + gap;

				if (GapAfter(source, tokens, at).find('\n') != std::string_view::npos)
				{
					continue;
				}

				std::string lineBreak(source.m_LineEnding);
				lineBreak += gap + 2 == length ? base : deeper;
				PlanGapChange(changes, at, lineBreak);
			}
		}

		// A chain or ternary gets the author's line breaks back. Continuation lines: level with the first operand when it
		// starts its own line (after `=` or `return`), else one indent deeper than the line the operand is on. A method chain
		// is always one indent deeper.
		void PlanChainGaps
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 start,
			const AuthorBreakRecord& record,
			std::string_view unit,
			std::vector<GapChange>& changes
		)
		{
			const u32 operand = start + record.m_FirstOperand;
			const bool operandStartsLine = operand > 0 && tokens.m_Lines[operand] > tokens.m_EndLines[operand - 1];
			std::string indent(LineIndent(source, tokens.m_Offsets[operand]));

			if (!(record.m_FirstOperand > 0 && operandStartsLine && record.m_Kind != AuthorBreakKind::METHOD_CHAIN))
			{
				indent += unit;
			}

			std::string lineBreak(source.m_LineEnding);
			lineBreak += indent;

			for (const u32 gap : record.m_Gaps)
			{
				const u32 at = start + gap;

				if (GapAfter(source, tokens, at).find('\n') == std::string_view::npos)
				{
					PlanGapChange(changes, at, lineBreak);
				}
			}
		}

		// The record's token sequence was found at token `start` of the formatted text: plans its gap changes.
		void PlanRecordChanges
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 start,
			const AuthorBreakRecord& record,
			std::string_view unit,
			std::vector<GapChange>& changes
		)
		{
			if (record.m_Kind == AuthorBreakKind::LAMBDA)
			{
				PlanLambdaGaps(source, tokens, start, record, changes);

				return;
			}

			const u32 length = static_cast<u32>(record.m_Tokens.size());

			if (!IsBoundaryMatch(source, tokens, start, length, record))
			{
				return; // the same tokens inside another statement
			}

			if (record.m_Kind == AuthorBreakKind::BRACED_LIST)
			{
				PlanBracedListGaps(source, tokens, start, record, unit, changes);

				return;
			}

			PlanChainGaps(source, tokens, start, record, unit, changes);
		}

		// The formatted text with every planned gap replaced; true when anything changed.
		bool ApplyGapChanges
		(
			std::string_view formatted,
			const TokenTable& tokens,
			const std::vector<GapChange>& changes,
			std::string& out
		)
		{
			out.clear();
			out.reserve(formatted.size());
			std::size_t cursor = 0;
			bool isChanged = false;

			for (u32 at = 0; at + 1 < tokens.Count(); ++at)
			{
				if (!changes[at].m_IsSet)
				{
					continue;
				}

				const std::size_t gapBegin = EndOf(tokens, at);
				out.append(formatted.substr(cursor, gapBegin - cursor));
				out.append(changes[at].m_Text);
				cursor = tokens.m_Offsets[at + 1];
				isChanged = true;
			}

			out.append(formatted.substr(cursor));

			return isChanged;
		}
	} // namespace

	void RecordAuthorBreaks(std::string_view original, const FormatOptions& options, AuthorBreaks& out)
	{
		out.m_Records.clear();
		const SourceText source = MakeSource(original);
		Workspace work;
		Tokenize(original, work.tokens);
		AnalyzeStructure(source, work.tokens, work.m_Structure, work);
		const StructureQuery query = MakeFullQuery(source, work.tokens, work.m_Structure);
		Recorder recorder(source, work.tokens, query, options, out);
		recorder.Run();
	}

	bool RestoreAuthorBreaks(std::string_view formatted, const AuthorBreaks& breaks, std::string& out)
	{
		if (breaks.m_Records.empty())
		{
			return false;
		}

		const SourceText source = MakeSource(formatted);
		Workspace work;
		Tokenize(formatted, work.tokens);
		const TokenTable& tokens = work.tokens;

		if (tokens.Count() < 2)
		{
			return false;
		}

		const std::string unit = DetectIndentUnit(source);
		const std::unordered_map<std::size_t, std::vector<u32>> byFirstTokens = IndexRecordsByFirstTokens(breaks);

		std::vector<GapChange> changes(tokens.Count());

		for (u32 start = 0; start < tokens.Count(); ++start)
		{
			const auto candidates = byFirstTokens.find(TokenPairKey
			(
				TextOf(source, tokens, start),
				start + 1 < tokens.Count() ? TextOf(source, tokens, start + 1) : std::string_view()
			));

			if (candidates == byFirstTokens.end())
			{
				continue;
			}

			for (const u32 r : candidates->second)
			{
				const AuthorBreakRecord& record = breaks.m_Records[r];

				if (start + record.m_Tokens.size() > tokens.Count())
				{
					continue;
				}

				if (MatchesRecordTokens(source, tokens, start, record))
				{
					PlanRecordChanges(source, tokens, start, record, unit, changes);
				}
			}
		}

		return ApplyGapChanges(formatted, tokens, changes, out);
	}
} // namespace codeformat
