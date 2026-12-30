// Tools/Metagen/Src/ParseTable.cpp
// Parses .meta table files: data that is not a C++ type (node catalogues, enums with metadata, shader snippets).
//
//   @node Mix { category: Color, inputs: [factor: float = 0.5, a: color, b: color], outputs: [result: color],
//               hlsl: "lerp(a, b, factor)", cpu: mix_color }
//
// Grammar: record := '@' kind Name '{' entries '}' ; entries := (key ':' value ','?)* ;
//          value := word | "string" | '[' items ']' | '{' entries '}' ; item := name ':' word ('=' word)? | value.
// A word is any run of identifier, number and . - + tokens ("0.5", "-1", "a.b"). Comments: // and /* */.
#include "Lexer.h"
#include "Metagen.h"
#include "ProfileZone.h"

namespace metagen
{
	namespace
	{
		struct TableParser
		{
			const std::vector<Token>& m_Tokens;
			FileModel& m_Model;
			size_t m_Position = 0;
			bool m_Failed = false;

			const Token& Peek(size_t ahead = 0) const
			{
				const size_t at = m_Position + ahead;

				return at < m_Tokens.size() ? m_Tokens[at] : m_Tokens.back();
			}

			void Error(const Token& at, std::string message)
			{
				if (m_Failed)
				{
					return; // one error per record: the rest would be noise
				}

				m_Failed = true;
				Diagnostic d;
				d.m_Line = at.m_Line;
				d.m_Column = at.m_Column;
				d.m_Message = std::move(message);
				m_Model.m_Diagnostics.push_back(std::move(d));
			}

			static bool IsWordPart(const Token& token)
			{
				const bool isIdentifier = token.m_Type == TokenType::IDENTIFIER;
				const bool isNumber = token.m_Type == TokenType::NUMBER;
				const bool isDot = token.Is('.');
				const bool isMinus = token.Is('-');
				const bool isPlus = token.Is('+');
				const bool isScope = token.Is("::");

				return isIdentifier || isNumber || isDot || isMinus || isPlus || isScope;
			}

			bool ParseWord(std::string& out)
			{
				if (!IsWordPart(Peek()))
				{
					Error(Peek(), "expected a value, found '" + std::string(Peek().m_Text) + "'");

					return false;
				}

				while (IsWordPart(Peek()))
				{
					out.append(Peek().m_Text);
					++m_Position;
				}

				return true;
			}

			bool ParseFloatList(TableValue& value, int depth)
			{
				if (depth > 32)
				{
					Error(Peek(), "values nested deeper than 32 levels");

					return false;
				}

				const Token& token = Peek();

				if (token.m_Type == TokenType::STRING)
				{
					const bool isTooShort = token.m_Text.size() < 2;
					const char firstCharacter = isTooShort ? '\0' : token.m_Text.front();

					if (isTooShort || firstCharacter != '"')
					{
						Error(token, "only plain \"...\" strings are allowed in .meta files");

						return false;
					}

					value.m_Type = MetaValueType::STRING;
					value.m_Text = std::string(token.m_Text.substr(1, token.m_Text.size() - 2));
					++m_Position;

					return true;
				}

				if (token.Is('['))
				{
					value.m_Type = MetaValueType::LIST;
					++m_Position;

					return ParseItems(value.m_Items, ']', depth + 1);
				}

				if (token.Is('{'))
				{
					value.m_Type = MetaValueType::OBJECT;
					++m_Position;

					return ParseEntries(value.m_Items, depth + 1);
				}

				value.m_Type = MetaValueType::WORD;

				return ParseWord(value.m_Text);
			}

			// key: value pairs up to '}'.
			bool ParseEntries(std::vector<TableValue>& out, int depth)
			{
				while (!Peek().Is('}'))
				{
					if (Peek().m_Type == TokenType::END_OF_TEXT)
					{
						Error(Peek(), "missing '}'");

						return false;
					}

					const bool isKeyStart = Peek().m_Type == TokenType::IDENTIFIER;
					const bool isColonNext = Peek(1).Is(':');

					if (!isKeyStart || !isColonNext)
					{
						Error(Peek(), "expected `key: value`, found '" + std::string(Peek().m_Text) + "'");

						return false;
					}

					TableValue value;
					value.m_Key = std::string(Peek().m_Text);
					m_Position += 2;

					if (!ParseFloatList(value, depth))
					{
						return false;
					}

					out.push_back(std::move(value));

					if (Peek().Is(','))
					{
						++m_Position;
					}
				}

				++m_Position;

				return true;
			}

			// Optional `= default` after a keyed item: a string literal or a word.
			bool ParseItemDefault(TableValue& value)
			{
				if (!Peek().Is('='))
				{
					return true;
				}

				++m_Position;

				if (Peek().m_Type != TokenType::STRING)
				{
					return ParseWord(value.m_Default);
				}

				value.m_Default = std::string(Peek().m_Text);
				++m_Position;

				return true;
			}

			// One list item: `name: type = default` or plain values.
			bool ParseItem(TableValue& value, int depth)
			{
				const bool isKeyStart = Peek().m_Type == TokenType::IDENTIFIER;
				const bool isColonNext = Peek(1).Is(':');

				if (!isKeyStart || !isColonNext)
				{
					return ParseFloatList(value, depth);
				}

				value.m_Key = std::string(Peek().m_Text);
				m_Position += 2;

				const bool isValueParsed = ParseFloatList(value, depth);

				if (!isValueParsed)
				{
					return false;
				}

				return ParseItemDefault(value);
			}

			// List items up to `closer`.
			bool ParseItems(std::vector<TableValue>& out, char closer, int depth)
			{
				while (!Peek().Is(closer))
				{
					if (Peek().m_Type == TokenType::END_OF_TEXT)
					{
						Error(Peek(), std::string("missing '") + closer + "'");

						return false;
					}

					TableValue value;

					if (!ParseItem(value, depth))
					{
						return false;
					}

					out.push_back(std::move(value));

					if (Peek().Is(','))
					{
						++m_Position;
					}
					else if (!Peek().Is(closer))
					{
						Error
						(
							Peek(),
							std::string("expected ',' or '") + closer + "', found '" + std::string(Peek().m_Text) + "'"
						);

						return false;
					}
				}

				++m_Position;

				return true;
			}

			void Run()
			{
				while (Peek().m_Type != TokenType::END_OF_TEXT)
				{
					m_Failed = false;
					const Token& at = Peek();

					if (!at.Is('@'))
					{
						Error(at, "expected '@kind Name { ... }', found '" + std::string(at.m_Text) + "'");

						SkipToNextRecord();
						continue;
					}

					RecordDeclaration record;
					record.m_Line = at.m_Line;
					++m_Position;

					const bool isRecordTypeName = Peek().m_Type == TokenType::IDENTIFIER;
					const bool isNameIdentifier = Peek(1).m_Type == TokenType::IDENTIFIER;
					const bool isBraceNext = Peek(2).Is('{');

					if (!isRecordTypeName || !isNameIdentifier || !isBraceNext)
					{
						Error(Peek(), "expected '@kind Name {' after '@'");
						SkipToNextRecord();
						continue;
					}

					record.m_Type = std::string(Peek().m_Text);
					record.m_Name = std::string(Peek(1).m_Text);
					m_Position += 3;

					if (ParseEntries(record.m_Entries, 0))
					{
						m_Model.m_Records.push_back(std::move(record));
					}
					else
					{
						SkipToNextRecord();
					}
				}
			}

			void SkipToNextRecord()
			{
				++m_Position;

				while (true)
				{
					const bool isEndOfText = Peek().m_Type == TokenType::END_OF_TEXT;
					const bool isRecordStart = Peek().Is('@');

					if (isEndOfText || isRecordStart)
					{
						break;
					}

					++m_Position;
				}
			}
		};
	} // namespace

	FileModel ParseTable(std::string_view text)
	{
		FileModel model;
		METAGEN_ZONE("parse");
		LexResult lex;
		{
			METAGEN_ZONE("lex");
			lex = Tokenize(text, true);
		}
		if (lex.m_ErrorMessage)
		{
			Diagnostic d;
			d.m_Line = lex.m_ErrorLine;
			d.m_Message = lex.m_ErrorMessage;
			model.m_Diagnostics.push_back(d);

			return model;
		}

		TableParser parser{ .m_Tokens = lex.m_Tokens, .m_Model = model };
		parser.Run();
		ValidateRecordSchemas(model);

		return model;
	}
} // namespace metagen
